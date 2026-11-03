#pragma once

#include <harness/chat.h>
#include <harness/config.h>
#include <harness/inbox.h>
#include <harness/provider.h>
#include <harness/run_log.h>
#include <harness/subprocess.h>
#include <harness/usage_ledger.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Harness {

// What a caller learns without parsing a string. A scheduler has to tell "come
// back later" from "someone needs to look at this", and those are different
// actions on a leased tenant.
enum ExitCode : int {
  kFinished = 0,     // the agent called its terminating tool
  kUsage = 2,        // the config or the invocation is wrong
  kUnfinished = 1,   // a limit stopped it; the work is resumable
  kFailed = 3,       // something broke; it will not resolve on its own
  kBusy = 4,         // another run of this agent holds its home; nothing ran
};

int exit_code_for(std::string_view stop_reason);

std::filesystem::path new_run_dir(const Config& config, const std::string& role);

class Agent {
 public:
  // `task` becomes the first user message. The harness treats it as opaque text;
  // whether it is a task, a question or a standing instruction is the consumer's
  // framing, not ours.
  Agent(const Config& config, const std::string& role, const std::string& task);

  // The same, with the run directory chosen by the caller: a parent keeps a
  // subagent's transcript under its own run, and a persistent agent's runs live
  // in its home.
  Agent(const Config& config, const std::string& role, const std::string& task,
        std::filesystem::path run_dir);

  // A subagent records its calls in its root's ledger, under the root's run.
  Agent(const Config& config, const std::string& role, const std::string& task,
        std::filesystem::path run_dir, std::shared_ptr<UsageLedger> ledger);
  ~Agent();

  Agent(const Agent&) = delete;
  Agent& operator=(const Agent&) = delete;

  void schedule_step();

  // Messages left in the inbox reach the model between turns, and cut a sleep
  // short. Only a root agent with a home has one.
  void attach_inbox(Inbox inbox) { inbox_.emplace(std::move(inbox)); }

  // Safe from any thread: the next step stops the run as `terminated`.
  void request_termination() { termination_requested_.store(true); }
  // What a run that cannot wait for its step to end reports.
  int turns_seen() const { return turns_seen_.load(); }
  double spent_seen() const { return spent_seen_.load(); }
  bool step_in_progress() const { return step_in_progress_.load(); }

  bool halted() const { return halted_.load(); }
  const std::string& stop_reason() const { return stop_reason_; }

  const std::vector<ChatMessage>& transcript() const { return transcript_; }
  int turns() const { return turns_; }
  // Includes every subagent that has finished; their spend is ours.
  double spent_usd() const { return spent_usd_; }

  // What the tool that ended the run returned: its stdout, or for a signal tool
  // the arguments it was called with. Empty unless the stop reason is ends_loop.
  // It is what a parent receives as the answer to the call that started us.
  const std::string& result() const { return result_; }
  const std::filesystem::path& run_dir() const { return log_.run_dir(); }
  std::size_t in_flight_count() const { return in_flight_tools_.size(); }

 private:
  struct InFlightTool {
    std::string tool_call_id;
    std::string name;
    bool ends_loop = false;
    std::optional<SubprocessHandle> child;
    Agent* subagent = nullptr;  // owned by subagents_
    std::optional<std::chrono::steady_clock::time_point> sleep_until;
    double sleep_seconds = 0;
    std::string content;
    std::vector<std::string> images;
    bool finished = false;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();

    // Its call was answered as running in the background so a message could get a
    // turn. The result arrives later as a message of its own.
    bool backgrounded = false;
    bool answered = false;

    // A tool that ends the run must have succeeded at it. A checkpoint that
    // silently did not happen is worse than one that failed loudly.
    bool failed = false;
  };

  void run_step();
  void step_agent();
  bool halt_if_over_budget();
  bool compact_if_needed(const nlohmann::json& tools);
  bool summarize_span(const nlohmann::json& tools, std::size_t cut);
  std::int64_t measured_tokens(const nlohmann::json& tools) const;
  void calibrate(std::int64_t counted, const ChatResponse& response);
  void collect_finished_tools();
  bool background_slow_tools();
  bool has_unanswered_calls() const;
  void deliver_background_results();
  void dispatch_tools(const std::vector<ToolCall>& calls);
  void start_subagent(InFlightTool& tool, const ToolSpec& spec, const ToolCall& call);
  void push_message(ChatMessage message);
  bool deliver_messages();
  bool inbox_has_new();
  void halt(std::string_view reason);

  // Prices a provider call, adds it to our spend and puts it in the ledger. A
  // call the ledger could not record stops the run: spend nobody can see is
  // spend no budget can hold.
  double charge(std::string_view purpose, const ChatResponse& response);
  void record_failed_call(std::string_view purpose, const ProviderError& error);
  void record_usage(nlohmann::json call);
  static std::int64_t steady_now_ms();

  const Config& config_;
  Provider provider_;
  std::string role_;
  RunLog log_;
  std::shared_ptr<UsageLedger> ledger_;
  std::vector<ChatMessage> transcript_;
  std::vector<std::unique_ptr<Agent>> subagents_;
  std::vector<InFlightTool> in_flight_tools_;
  std::vector<InFlightTool> background_results_;  // finished in the background, not yet shown
  double slept_seconds_ = 0;

  // Pictures from the current tool group, held until every call in it is answered:
  // a user message between two tool results is a malformed conversation.
  std::vector<std::string> pending_images_;
  std::string pending_image_sources_;

  // Atomics are not movable, so an Agent is neither copied nor moved. It is held
  // through unique_ptr wherever it needs to live in a container.
  std::atomic<bool> step_in_progress_{false};
  std::atomic<bool> halted_{false};
  std::string stop_reason_;
  std::string result_;
  bool ending_ = false;

  int turns_ = 0;

  // Consecutive provider failures, and when the next attempt is due. A failed
  // step ends rather than blocking, and the tick loop brings the agent back with
  // the same transcript to try again.
  double spent_usd_ = 0.0;
  int retry_attempt_ = 0;

  // Provider tokens per token we count. Our tokenizer is cl100k, the model's is
  // its own, and the trigger is in the model's tokens: it is what is paid for.
  double token_scale_ = 1.0;
  static constexpr int kMaxSummaryPasses = 3;

  static constexpr int kMaxIdenticalTurns = 6;
  std::string last_calls_;
  int identical_turns_ = 0;
  std::atomic<std::int64_t> retry_at_ms_{0};

  std::optional<Inbox> inbox_;
  std::int64_t inbox_checked_ms_ = 0;
  std::vector<std::string> delivering_;  // in the transcript, not yet answered by a turn
  std::atomic<bool> termination_requested_{false};
  std::atomic<int> turns_seen_{0};
  std::atomic<double> spent_seen_{0.0};
  std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
};

}  // namespace Harness
