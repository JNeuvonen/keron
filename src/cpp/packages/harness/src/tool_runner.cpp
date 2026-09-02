#include <harness/tool_runner.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#include <map>
#include <vector>

#include <nlohmann/json.hpp>

namespace Harness {
namespace {

struct Pipe {
  int read_end = -1;
  int write_end = -1;

  bool open() {
    int fds[2];
    if (::pipe(fds) != 0) return false;
    read_end = fds[0];
    write_end = fds[1];
    return true;
  }
  void close_read() { if (read_end >= 0) { ::close(read_end); read_end = -1; } }
  void close_write() { if (write_end >= 0) { ::close(write_end); write_end = -1; } }
  ~Pipe() { close_read(); close_write(); }
};

std::vector<std::string> build_argv(const Config& config, const std::vector<std::string>& exec) {
  std::vector<std::string> argv = exec;
  // Validation guarantees this resolves; an alias that did not would have failed
  // the config long before a run started.
  argv.front() = config.resolve_program(argv.front());
  return argv;
}

// Only the variables the tool declared. Everything else, including credentials
// meant for a different tool, is absent from the child rather than merely
// unused by it.
std::vector<std::string> build_environment(const Config& config,
                                           const std::vector<std::string>& names) {
  // Run parameters reach every child; nothing declared them because nothing had
  // to. Secrets do not live here, so there is nothing to withhold.
  std::map<std::string, std::string> resolved = config.env;

  // Then whatever this child alone asked for, which is how a credential from the
  // harness's environment reaches one tool and not the others.
  for (const std::string& name : names) {
    if (const auto value = config.environment_value(name)) resolved[name] = *value;
  }

  std::vector<std::string> environment;
  environment.reserve(resolved.size());
  for (const auto& [name, value] : resolved) environment.push_back(name + "=" + value);
  return environment;
}

std::vector<char*> to_raw(std::vector<std::string>& values) {
  std::vector<char*> raw;
  raw.reserve(values.size() + 1);
  for (std::string& value : values) raw.push_back(value.data());
  raw.push_back(nullptr);
  return raw;
}

ToolInvocation failure(std::string message, int exit_code = 0) {
  ToolInvocation result;
  result.ok = false;
  result.output = std::move(message);
  result.exit_code = exit_code;
  return result;
}

}  // namespace

ToolInvocation ToolRunner::run(const ToolSpec& tool, std::string_view input_json) const {
  return execute(tool.exec, tool.env, tool.timeout_ms, tool.max_output_bytes, input_json);
}

ToolInvocation ToolRunner::run(const ContextProvider& provider) const {
  return execute(provider.exec, provider.env, provider.timeout_ms, provider.max_output_bytes, "{}");
}

ToolInvocation ToolRunner::execute(const std::vector<std::string>& exec,
                                   const std::vector<std::string>& env, int timeout_ms,
                                   std::size_t max_output_bytes,
                                   std::string_view input_json) const {
  const auto started = std::chrono::steady_clock::now();

  Pipe in;
  Pipe out;
  Pipe err;
  if (!in.open() || !out.open() || !err.open()) return failure("could not create pipes");

  const pid_t pid = ::fork();
  if (pid < 0) return failure("could not fork tool process");

  if (pid == 0) {
    // Its own process group, so a tool that shells out cannot leave orphans
    // holding connections when we time out.
    ::setpgid(0, 0);
    // Tools work inside the home, so anything one writes relatively lands in this
    // installation's directory rather than wherever the harness was started.
    if (::chdir(config_.home.c_str()) != 0) ::_exit(126);
    ::dup2(in.read_end, STDIN_FILENO);
    ::dup2(out.write_end, STDOUT_FILENO);
    ::dup2(err.write_end, STDERR_FILENO);
    in.close_read(); in.close_write();
    out.close_read(); out.close_write();
    err.close_read(); err.close_write();

    std::vector<std::string> argv_storage = build_argv(config_, exec);
    std::vector<std::string> env_storage = build_environment(config_, env);
    std::vector<char*> argv = to_raw(argv_storage);
    std::vector<char*> envp = to_raw(env_storage);
    ::execve(argv_storage.front().c_str(), argv.data(), envp.data());
    ::_exit(127);
  }

  in.close_read();
  out.close_write();
  err.close_write();

  // Ignored so that writing to a tool that exited early returns EPIPE instead of
  // killing the harness.
  struct sigaction ignore {};
  struct sigaction previous {};
  ignore.sa_handler = SIG_IGN;
  ::sigaction(SIGPIPE, &ignore, &previous);

  std::string stdout_text;
  std::string stderr_text;
  std::size_t written = 0;
  bool truncated = false;
  bool timed_out = false;

  while (in.write_end >= 0 || out.read_end >= 0 || err.read_end >= 0) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    const int remaining = timeout_ms - static_cast<int>(elapsed);
    if (remaining <= 0) {
      timed_out = true;
      break;
    }

    // One poll over all three, so a tool writing a lot of output while we are
    // still writing its input cannot deadlock against us.
    struct pollfd fds[3];
    int count = 0;
    int in_index = -1, out_index = -1, err_index = -1;
    if (in.write_end >= 0) { fds[count] = {in.write_end, POLLOUT, 0}; in_index = count++; }
    if (out.read_end >= 0) { fds[count] = {out.read_end, POLLIN, 0}; out_index = count++; }
    if (err.read_end >= 0) { fds[count] = {err.read_end, POLLIN, 0}; err_index = count++; }

    const int ready = ::poll(fds, static_cast<nfds_t>(count), remaining);
    if (ready < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (ready == 0) {
      timed_out = true;
      break;
    }

    if (in_index >= 0 && (fds[in_index].revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
      if ((fds[in_index].revents & POLLOUT) != 0 && written < input_json.size()) {
        const ssize_t n = ::write(in.write_end, input_json.data() + written,
                                  input_json.size() - written);
        if (n > 0) written += static_cast<std::size_t>(n);
        else if (n < 0 && errno != EAGAIN && errno != EINTR) in.close_write();
      }
      if (written >= input_json.size()) in.close_write();
      if ((fds[in_index].revents & (POLLERR | POLLHUP)) != 0) in.close_write();
    }

    const auto drain = [&](int index, Pipe& pipe, std::string& sink, bool cap) {
      if (index < 0 || (fds[index].revents & (POLLIN | POLLHUP | POLLERR)) == 0) return;
      char buffer[8192];
      const ssize_t n = ::read(pipe.read_end, buffer, sizeof(buffer));
      if (n > 0) {
        if (cap && sink.size() + static_cast<std::size_t>(n) > max_output_bytes) {
          const std::size_t room = max_output_bytes > sink.size()
                                       ? max_output_bytes - sink.size() : 0;
          sink.append(buffer, room);
          truncated = true;
        } else {
          sink.append(buffer, static_cast<std::size_t>(n));
        }
      } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
        pipe.close_read();
      }
    };
    drain(out_index, out, stdout_text, true);
    drain(err_index, err, stderr_text, false);
  }

  if (timed_out) ::killpg(pid, SIGKILL);
  in.close_write();

  int status = 0;
  ::waitpid(pid, &status, 0);
  ::sigaction(SIGPIPE, &previous, nullptr);

  ToolInvocation result;
  result.stderr_log = std::move(stderr_text);
  result.truncated = truncated;
  result.timed_out = timed_out;
  result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  result.duration_ms = static_cast<int>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - started).count());

  if (timed_out) {
    result.ok = false;
    result.output = "tool timed out after " + std::to_string(timeout_ms) + "ms";
    return result;
  }
  if (truncated) {
    result.ok = false;
    result.output = "tool output exceeded " + std::to_string(max_output_bytes) + " bytes";
    return result;
  }
  if (result.exit_code != 0) {
    result.ok = false;
    result.output = "tool exited " + std::to_string(result.exit_code);
    if (!result.stderr_log.empty()) result.output += ": " + result.stderr_log;
    return result;
  }

  if (!nlohmann::json::accept(stdout_text)) {
    result.ok = false;
    result.output = "tool stdout is not a single JSON value; got: " + stdout_text;
    return result;
  }

  result.ok = true;
  result.output = std::move(stdout_text);
  return result;
}

}  // namespace Harness
