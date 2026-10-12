#include <harness/usage_ledger.h>
#include <harness/time.h>

#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Harness {

UsageLedger::UsageLedger(std::filesystem::path home, std::string agent_id,
                         std::filesystem::path run_dir)
    : home_(std::move(home)),
      agent_id_(std::move(agent_id)),
      run_dir_(std::move(run_dir)),
      pid_(static_cast<long>(::getpid())) {}

std::filesystem::path UsageLedger::file_for(const std::filesystem::path& home, std::int64_t ts_ms) {
  const std::time_t seconds = static_cast<std::time_t>(ts_ms / 1000);
  std::tm utc{};
  ::gmtime_r(&seconds, &utc);
  char day[16];
  std::strftime(day, sizeof(day), "%Y-%m-%d", &utc);
  return home / "usage" / (std::string(day) + ".jsonl");
}

static bool write_all(int fd, const std::string& data) {
  std::size_t done = 0;
  while (done < data.size()) {
    const ssize_t n = ::write(fd, data.data() + done, data.size() - done);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    done += static_cast<std::size_t>(n);
  }
  return true;
}

bool UsageLedger::record(nlohmann::json call) {
  const std::int64_t ts = utc_timestamp_ms();
  call["ts"] = ts;
  call["agent_id"] = agent_id_;
  call["run_dir"] = run_dir_.string();
  call["pid"] = pid_;
  call["seq"] = seq_.fetch_add(1) + 1;
  std::string line = call.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + '\n';

  const std::filesystem::path path = file_for(home_, ts);
  std::error_code code;
  std::filesystem::create_directories(path.parent_path(), code);
  if (code) return false;

  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
  if (fd < 0) return false;
  int locked;
  do {
    locked = ::flock(fd, LOCK_EX);
  } while (locked != 0 && errno == EINTR);
  if (locked != 0) {
    ::close(fd);
    return false;
  }

  // A writer killed mid-line leaves a fragment; starting on a fresh line keeps
  // that one record unreadable instead of corrupting this one too.
  struct stat info {};
  if (::fstat(fd, &info) == 0 && info.st_size > 0) {
    char last = '\n';
    if (::pread(fd, &last, 1, info.st_size - 1) == 1 && last != '\n') line.insert(0, 1, '\n');
  }

  const bool written = write_all(fd, line);
  const bool synced = ::fsync(fd) == 0;
  ::close(fd);  // releases the lock
  return written && synced;
}

}  // namespace Harness
