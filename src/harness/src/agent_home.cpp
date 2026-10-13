#include <harness/agent_home.h>
#include <harness/inbox.h>
#include <harness/time.h>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace Harness {

nlohmann::json RunOutcome::to_json() const {
  nlohmann::json record;
  record["stop_reason"] = stop_reason;
  record["exit_code"] = exit_code;
  record["turns"] = turns;
  record["spent_usd"] = spent_usd;
  record["run_dir"] = run_dir.empty() ? nlohmann::json() : nlohmann::json(run_dir.string());
  // A signal tool's result is its arguments, which are JSON; anything else stays text.
  if (result.empty()) {
    record["result"] = nullptr;
  } else {
    const auto parsed = nlohmann::json::parse(result, nullptr, false);
    record["result"] = parsed.is_discarded() ? nlohmann::json(result) : parsed;
  }
  return record;
}

std::expected<AgentHome, AgentHome::Refusal> AgentHome::claim(const Config& config) {
  const std::filesystem::path dir = config.agent_dir();
  std::error_code code;
  std::filesystem::create_directories(dir / "runs", code);
  if (!code && !Inbox::create(dir / "inbox")) code = std::make_error_code(std::errc::io_error);
  if (code) {
    return std::unexpected(Refusal{false, "cannot create " + dir.string() + ": " + code.message()});
  }
  const int fd = ::open((dir / ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) {
    return std::unexpected(
        Refusal{false, "cannot open " + (dir / ".lock").string() + ": " + std::strerror(errno)});
  }
  if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
    const int error = errno;
    ::close(fd);
    if (error == EWOULDBLOCK) {
      return std::unexpected(Refusal{true, "another run of agent '" + config.agent_id +
                                               "' holds " + dir.string()});
    }
    return std::unexpected(Refusal{false, "cannot lock " + dir.string() + ": " +
                                              std::strerror(error)});
  }
  return AgentHome(dir, fd);
}

AgentHome::AgentHome(AgentHome&& other) noexcept
    : dir_(std::move(other.dir_)), lock_fd_(other.lock_fd_) {
  other.lock_fd_ = -1;
}

AgentHome::~AgentHome() {
  if (lock_fd_ >= 0) ::close(lock_fd_);
}

std::filesystem::path AgentHome::new_run_dir() const {
  return dir_ / "runs" / std::to_string(utc_timestamp_ms());
}

bool AgentHome::append(nlohmann::json record) {
  record["ts"] = utc_timestamp_ms();
  const std::string line =
      record.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + '\n';
  const int fd =
      ::open((dir_ / "journal.jsonl").c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
  if (fd < 0) return false;
  const bool written = ::write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size());
  const bool synced = ::fsync(fd) == 0;
  ::close(fd);
  return written && synced;
}

bool AgentHome::record_start(const std::filesystem::path& run_dir, const std::string& role,
                             const std::string& task) {
  return append({{"type", "start"}, {"run_dir", run_dir.string()}, {"role", role}, {"task", task}});
}

bool AgentHome::record_end(const RunOutcome& outcome) {
  nlohmann::json record = outcome.to_json();
  record["type"] = "end";
  return append(std::move(record));
}

}  // namespace Harness
