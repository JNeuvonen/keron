#pragma once

#include <harness/chat.h>

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <queue>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace Harness {

// Append-only JSONL under an agent directory. Each record is stamped with
// Unix milliseconds UTC so the exact time of every event is reconstructable.
// The request on turn N is the header plus every message above that turn —
// never rewritten, never dumped again. Writes run on the loop's log-write pool
// so the agent thread does not wait on disk.
class RunLog {
 public:
  explicit RunLog(std::filesystem::path run_dir, bool enabled = true);
  ~RunLog();

  RunLog(const RunLog&) = delete;
  RunLog& operator=(const RunLog&) = delete;

  bool ok() const { return ok_.load(); }
  bool enabled() const { return enabled_; }
  const std::filesystem::path& run_dir() const { return run_dir_; }

  bool header(const std::string& role, const nlohmann::json& tools,
              const std::vector<std::string>& model_ids);
  bool message(const ChatMessage& message);
  bool compact(std::string_view tool_call_id, std::size_t chars_before, std::size_t chars_after);

  // The span a summary replaced, and the summary itself. Without both, "did
  // compaction lose something?" is unanswerable after the fact — and it is the
  // one operation here that destroys information on purpose.
  bool summarize(std::size_t messages_folded, std::int64_t tokens_before,
                 std::int64_t tokens_after, std::string_view model_id,
                 std::string_view summary);
  bool summarize_failed(std::string_view error, std::string_view model_id);
  bool turn(int n, const ChatResponse& response, double cost_usd, double spent_usd);

  // A run that took three minutes because of backoff is otherwise inexplicable.
  bool retried(int n, int attempts, std::string_view model_id, int status);
  bool turn_error(int n, std::string_view error, std::string_view model_id, int status);
  bool stop(std::string_view reason);

 private:
  bool append(nlohmann::json record);
  void write_pending();

  std::filesystem::path run_dir_;
  std::ofstream out_;
  bool enabled_ = true;
  std::atomic<bool> ok_{false};

  std::mutex mutex_;
  std::queue<std::string> pending_;
  bool write_in_progress_ = false;
  std::future<void> write_done_;
};

}  // namespace Harness
