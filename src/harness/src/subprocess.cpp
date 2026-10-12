#include <harness/subprocess.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

namespace Harness {
namespace {

void close_fd(int& fd) {
  if (fd < 0) return;
  ::close(fd);
  fd = -1;
}

bool set_cloexec(int fd) { return ::fcntl(fd, F_SETFD, FD_CLOEXEC) != -1; }

bool set_nonblock(int fd) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  return flags != -1 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != -1;
}

bool open_pipe(int fds[2]) {
  if (::pipe(fds) != 0) return false;
  if (!set_cloexec(fds[0]) || !set_cloexec(fds[1])) {
    ::close(fds[0]);
    ::close(fds[1]);
    return false;
  }
  return true;
}

void ignore_sigpipe() { ::signal(SIGPIPE, SIG_IGN); }

std::vector<char*> pointers_to(std::vector<std::string>& storage) {
  std::vector<char*> pointers;
  pointers.reserve(storage.size() + 1);
  for (std::string& value : storage) pointers.push_back(value.data());
  pointers.push_back(nullptr);
  return pointers;
}

void finish_result(SubprocessResult& result, int status, bool too_large, std::size_t max_output_bytes) {
  if (too_large) {
    result.error = "stdout exceeded max_output_bytes (" + std::to_string(max_output_bytes) + ")";
    return;
  }
  if (WIFSIGNALED(status)) {
    result.exit_code = 128 + WTERMSIG(status);
    result.error = "killed by signal " + std::to_string(WTERMSIG(status));
    return;
  }
  if (!WIFEXITED(status)) {
    result.error = "child did not exit";
    return;
  }
  result.exit_code = WEXITSTATUS(status);
  if (result.exit_code != 0) {
    result.error =
        result.stderr.empty() ? "exited " + std::to_string(result.exit_code) : result.stderr;
    return;
  }
  auto parsed = nlohmann::json::parse(result.stdout_raw, nullptr, false);
  if (parsed.is_discarded()) {
    result.error = result.stdout_raw.empty() ? "stdout is not JSON" : result.stdout_raw;
    return;
  }
  result.value = std::move(parsed);
}

}  // namespace

struct SubprocessHandle::Impl {
  pid_t pid = -1;
  int stdin_w = -1;
  int stdout_r = -1;
  int stderr_r = -1;
  std::string stdin_data;
  std::size_t stdin_off = 0;
  std::size_t cap = 0;
  bool too_large = false;
  bool reaped = false;
  int status = 0;
  SubprocessResult result;
  bool start_failed = false;

  ~Impl() {
    if (!start_failed && !reaped && pid > 0) {
      kill_and_reap();
    } else {
      close_pipes();
    }
  }

  void close_pipes() {
    close_fd(stdin_w);
    close_fd(stdout_r);
    close_fd(stderr_r);
  }

  void kill_and_reap() {
    if (pid > 0 && !reaped) {
      ::kill(pid, SIGKILL);
      while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
      reaped = true;
    }
    close_pipes();
    pid = -1;
  }

  void write_stdin() {
    if (stdin_w < 0) return;
    while (stdin_off < stdin_data.size()) {
      const ssize_t written =
          ::write(stdin_w, stdin_data.data() + stdin_off, stdin_data.size() - stdin_off);
      if (written > 0) {
        stdin_off += static_cast<std::size_t>(written);
        continue;
      }
      if (written < 0 && errno == EINTR) continue;
      if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
      close_fd(stdin_w);
      return;
    }
    close_fd(stdin_w);
  }

  void read_from(int& fd, std::string& into, bool is_stdout) {
    char buffer[4096];
    for (;;) {
      const ssize_t n = ::read(fd, buffer, sizeof(buffer));
      if (n > 0) {
        if (is_stdout) {
          if (too_large) continue;
          const auto incoming = static_cast<std::size_t>(n);
          if (into.size() + incoming > cap) {
            too_large = true;
            if (pid > 0) ::kill(pid, SIGKILL);
            close_fd(fd);
            return;
          }
          into.append(buffer, incoming);
        } else {
          const std::size_t room = into.size() < cap ? cap - into.size() : 0;
          if (room > 0) into.append(buffer, std::min(room, static_cast<std::size_t>(n)));
        }
        continue;
      }
      if (n == 0) {
        close_fd(fd);
        return;
      }
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return;
      close_fd(fd);
      return;
    }
  }
};

SubprocessHandle::SubprocessHandle() = default;

SubprocessHandle::~SubprocessHandle() = default;

SubprocessHandle::SubprocessHandle(SubprocessHandle&& other) noexcept = default;
SubprocessHandle& SubprocessHandle::operator=(SubprocessHandle&& other) noexcept = default;

pid_t SubprocessHandle::pid() const { return impl_ ? impl_->pid : -1; }

bool SubprocessHandle::still_running(int timeout_ms) {
  if (!impl_ || impl_->start_failed || impl_->reaped) return false;

  if (impl_->stdin_w >= 0 || impl_->stdout_r >= 0 || impl_->stderr_r >= 0) {
    pollfd fds[3];
    nfds_t n = 0;
    int stdin_idx = -1, stdout_idx = -1, stderr_idx = -1;
    if (impl_->stdin_w >= 0) {
      stdin_idx = static_cast<int>(n);
      fds[n++] = pollfd{impl_->stdin_w, POLLOUT, 0};
    }
    if (impl_->stdout_r >= 0) {
      stdout_idx = static_cast<int>(n);
      fds[n++] = pollfd{impl_->stdout_r, POLLIN, 0};
    }
    if (impl_->stderr_r >= 0) {
      stderr_idx = static_cast<int>(n);
      fds[n++] = pollfd{impl_->stderr_r, POLLIN, 0};
    }

    const int ready = ::poll(fds, n, timeout_ms);
    if (ready < 0 && errno != EINTR) {
      impl_->kill_and_reap();
      impl_->result.error = "poll failed";
      impl_->start_failed = true;
      return false;
    }
    if (ready > 0) {
      if (stdin_idx >= 0 && (fds[stdin_idx].revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
        if ((fds[stdin_idx].revents & (POLLERR | POLLHUP)) != 0 &&
            (fds[stdin_idx].revents & POLLOUT) == 0) {
          close_fd(impl_->stdin_w);
        } else {
          impl_->write_stdin();
        }
      }
      if (stdout_idx >= 0 && (fds[stdout_idx].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        impl_->read_from(impl_->stdout_r, impl_->result.stdout_raw, true);
      }
      if (stderr_idx >= 0 && (fds[stderr_idx].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        impl_->read_from(impl_->stderr_r, impl_->result.stderr, false);
      }
    }
  }

  const int wait_flags = timeout_ms < 0 && impl_->stdout_r < 0 && impl_->stderr_r < 0 ? 0 : WNOHANG;
  const pid_t waited = ::waitpid(impl_->pid, &impl_->status, wait_flags);
  if (waited < 0 && errno != EINTR && errno != ECHILD) {
    impl_->kill_and_reap();
    impl_->result.error = "waitpid failed";
    impl_->start_failed = true;
    return false;
  }
  if (waited == impl_->pid) {
    impl_->reaped = true;
    impl_->read_from(impl_->stdout_r, impl_->result.stdout_raw, true);
    impl_->read_from(impl_->stderr_r, impl_->result.stderr, false);
    impl_->close_pipes();
    finish_result(impl_->result, impl_->status, impl_->too_large, impl_->cap);
    impl_->pid = -1;
    return false;
  }
  return true;
}

SubprocessResult SubprocessHandle::take_result() {
  if (!impl_) {
    SubprocessResult result;
    result.error = "no subprocess";
    return result;
  }
  if (!impl_->reaped && !impl_->start_failed) {
    while (still_running(-1)) {
    }
  }
  return impl_->result;
}

SubprocessHandle start_subprocess(const SubprocessRequest& request) {
  ignore_sigpipe();

  SubprocessHandle handle;
  handle.impl_ = std::make_unique<SubprocessHandle::Impl>();
  auto& impl = *handle.impl_;
  impl.cap = request.max_output_bytes;
  impl.stdin_data = request.input.dump();

  auto fail = [&](std::string message) {
    impl.start_failed = true;
    impl.reaped = true;
    impl.result.error = std::move(message);
    return std::move(handle);
  };

  if (request.argv.empty() || request.argv[0].empty()) return fail("exec failed: empty argv");
  if (request.cwd.empty() || !std::filesystem::is_directory(request.cwd)) {
    return fail("chdir to " + request.cwd.string() + " failed");
  }

  std::vector<std::string> argv_storage = request.argv;
  std::vector<char*> argv = pointers_to(argv_storage);

  std::vector<std::string> env_storage;
  env_storage.reserve(request.env.size());
  for (const auto& [name, value] : request.env) env_storage.push_back(name + "=" + value);
  std::vector<char*> envp = pointers_to(env_storage);

  const std::string cwd = request.cwd.string();
  const std::string chdir_message = "chdir to " + cwd + " failed\n";
  const std::string exec_message = "exec of " + request.argv[0] + " failed\n";

  int in_pipe[2] = {-1, -1};
  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  if (!open_pipe(in_pipe) || !open_pipe(out_pipe) || !open_pipe(err_pipe)) {
    close_fd(in_pipe[0]);
    close_fd(in_pipe[1]);
    close_fd(out_pipe[0]);
    close_fd(out_pipe[1]);
    close_fd(err_pipe[0]);
    close_fd(err_pipe[1]);
    return fail("pipe failed");
  }

  const pid_t pid = ::fork();
  if (pid < 0) {
    close_fd(in_pipe[0]);
    close_fd(in_pipe[1]);
    close_fd(out_pipe[0]);
    close_fd(out_pipe[1]);
    close_fd(err_pipe[0]);
    close_fd(err_pipe[1]);
    return fail("fork failed");
  }

  if (pid == 0) {
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    if (::dup2(in_pipe[0], STDIN_FILENO) < 0 || ::dup2(out_pipe[1], STDOUT_FILENO) < 0 ||
        ::dup2(err_pipe[1], STDERR_FILENO) < 0) {
      ::_exit(127);
    }
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);

    if (::chdir(cwd.c_str()) != 0) {
      ::write(STDERR_FILENO, chdir_message.data(), chdir_message.size());
      ::_exit(127);
    }
    ::execve(argv[0], argv.data(), envp.data());
    ::write(STDERR_FILENO, exec_message.data(), exec_message.size());
    ::_exit(127);
  }

  close_fd(in_pipe[0]);
  close_fd(out_pipe[1]);
  close_fd(err_pipe[1]);
  impl.pid = pid;
  impl.stdin_w = in_pipe[1];
  impl.stdout_r = out_pipe[0];
  impl.stderr_r = err_pipe[0];
  if (!set_nonblock(impl.stdin_w) || !set_nonblock(impl.stdout_r) || !set_nonblock(impl.stderr_r)) {
    impl.kill_and_reap();
    return fail("fcntl failed");
  }
  impl.write_stdin();
  return handle;
}

std::map<std::string, std::string> child_environment(const Config& config,
                                                     const std::vector<std::string>& extra_names) {
  std::map<std::string, std::string> env = config.env;
  if (!config.agent_id.empty()) env["HARNESS_AGENT_DIR"] = config.agent_dir().string();
  for (const std::string& name : extra_names) {
    if (const auto value = config.environment_value(name)) env[name] = *value;
  }
  return env;
}

namespace {

SubprocessRequest tool_request(const Config& config, const ToolSpec& spec,
                               const nlohmann::json& arguments) {
  SubprocessRequest request;
  request.argv = spec.exec;
  if (!request.argv.empty()) request.argv[0] = config.resolve_program(spec.exec[0]);
  request.input = arguments;
  request.env = child_environment(config, spec.env);
  request.cwd = config.working_dir();
  request.max_output_bytes = spec.max_output_bytes;
  return request;
}

}  // namespace

SubprocessHandle start_tool(const Config& config, const ToolSpec& spec,
                            const nlohmann::json& arguments) {
  return start_subprocess(tool_request(config, spec, arguments));
}

SubprocessResult run_tool(const Config& config, const ToolSpec& spec, const nlohmann::json& arguments) {
  if (spec.exec.empty()) {
    SubprocessResult result;
    result.error = "tool has nothing to run";
    return result;
  }
  auto request = tool_request(config, spec, arguments);
  if (request.argv[0].empty()) {
    SubprocessResult result;
    result.error = "unresolvable program: " + spec.exec[0];
    return result;
  }
  return run_subprocess(request);
}

SubprocessResult run_context(const Config& config) {
  const ContextProvider& provider = config.context;
  SubprocessRequest request;
  request.argv = provider.exec;
  if (!request.argv.empty()) request.argv[0] = config.resolve_program(provider.exec[0]);
  request.input = nlohmann::json::object();
  if (provider.max_tokens > 0) request.input["max_tokens"] = provider.max_tokens;
  request.env = child_environment(config, provider.env);
  request.cwd = config.working_dir();
  request.max_output_bytes = provider.max_output_bytes;
  if (request.argv.empty() || request.argv[0].empty()) {
    SubprocessResult result;
    result.error = "unresolvable context provider";
    return result;
  }
  return run_subprocess(request);
}

SubprocessResult run_subprocess(const SubprocessRequest& request) {
  auto handle = start_subprocess(request);
  while (handle.still_running(-1)) {
  }
  return handle.take_result();
}

}  // namespace Harness
