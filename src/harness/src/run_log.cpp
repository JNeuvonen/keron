#include <harness/agentic_loop.h>
#include <harness/run_log.h>
#include <harness/time.h>

namespace Harness {

RunLog::RunLog(std::filesystem::path run_dir, bool enabled)
    : run_dir_(std::move(run_dir)), enabled_(enabled) {
  if (!enabled_) {
    ok_.store(true);
    return;
  }
  std::error_code code;
  std::filesystem::create_directories(run_dir_, code);
  if (code) return;
  out_.open(run_dir_ / "transcript.jsonl", std::ios::out | std::ios::app);
  ok_.store(static_cast<bool>(out_));
}

RunLog::~RunLog() {
  if (write_done_.valid()) write_done_.wait();
}

bool RunLog::append(nlohmann::json record) {
  if (!enabled_) return true;
  if (!ok_.load()) return false;

  record["ts"] = utc_timestamp_ms();
  const std::string line =
      record.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + '\n';

  bool submit = false;
  {
    std::lock_guard lock(mutex_);
    if (!ok_.load()) return false;
    pending_.push(line);
    if (!write_in_progress_) {
      write_in_progress_ = true;
      submit = true;
    }
  }
  if (submit) {
    write_done_ = AgenticLoop::instance().log_writes().submit([this] { write_pending(); });
  }
  return true;
}

void RunLog::write_pending() {
  for (;;) {
    std::string line;
    {
      std::lock_guard lock(mutex_);
      if (pending_.empty()) {
        write_in_progress_ = false;
        return;
      }
      line = std::move(pending_.front());
      pending_.pop();
    }
    out_ << line;
    out_.flush();
    if (!out_) {
      std::lock_guard lock(mutex_);
      ok_.store(false);
      pending_ = {};
      write_in_progress_ = false;
      return;
    }
  }
}

bool RunLog::header(const std::string& role, const nlohmann::json& tools,
                    const std::string& model_id) {
  nlohmann::json record;
  record["type"] = "header";
  record["role"] = role;
  record["tools"] = tools;
  record["model"] = model_id;
  return append(record);
}

bool RunLog::message(const ChatMessage& message) {
  nlohmann::json record = message;
  record["type"] = "message";
  return append(record);
}

bool RunLog::compact(std::string_view tool_call_id, std::size_t chars_before,
                     std::size_t chars_after) {
  nlohmann::json record;
  record["type"] = "compact";
  record["tool_call_id"] = tool_call_id;
  record["chars_before"] = chars_before;
  record["chars_after"] = chars_after;
  return append(record);
}

bool RunLog::summarize(std::size_t messages_folded, std::int64_t tokens_before,
                       std::int64_t tokens_after, std::string_view model_id,
                       std::string_view summary) {
  nlohmann::json record;
  record["type"] = "summarize";
  record["messages_folded"] = messages_folded;
  record["tokens_before"] = tokens_before;
  record["tokens_after"] = tokens_after;
  record["model_id"] = model_id;
  record["summary"] = summary;
  return append(record);
}

bool RunLog::summarize_failed(std::string_view error, std::string_view model_id) {
  nlohmann::json record;
  record["type"] = "summarize_failed";
  record["error"] = error;
  record["model_id"] = model_id;
  return append(record);
}

bool RunLog::turn(int n, const ChatResponse& response, double cost_usd, double spent_usd) {
  nlohmann::json record;
  record["type"] = "turn";
  record["n"] = n;
  record["model_id"] = response.model_id;
  record["input_tokens"] = response.input_tokens;
  record["cached_input_tokens"] = response.cached_input_tokens;
  record["output_tokens"] = response.output_tokens;
  record["finish_reason"] = response.finish_reason;
  if (response.first_token_ms >= 0) record["first_token_ms"] = response.first_token_ms;
  record["duration_ms"] = response.duration_ms;
  record["cost_usd"] = cost_usd;
  record["spent_usd"] = spent_usd;
  record["raw"] = response.raw;
  return append(record);
}

bool RunLog::retried(int n, int attempts, std::string_view model_id, int status) {
  nlohmann::json record;
  record["type"] = "retry";
  record["n"] = n;
  record["attempts"] = attempts;
  record["model_id"] = model_id;
  record["status"] = status;
  return append(record);
}

bool RunLog::turn_error(int n, std::string_view error, std::string_view model_id, int status) {
  nlohmann::json record;
  record["type"] = "turn";
  record["n"] = n;
  record["error"] = error;
  record["model_id"] = model_id;
  record["status"] = status;
  return append(record);
}

bool RunLog::stop(std::string_view reason) {
  nlohmann::json record;
  record["type"] = "stop";
  record["reason"] = reason;
  return append(record);
}

}  // namespace Harness
