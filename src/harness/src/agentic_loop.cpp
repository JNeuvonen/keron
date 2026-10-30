#include <harness/agentic_loop.h>

#include <cstdlib>

#include <atomic>
#include <chrono>
#include <optional>
#include <thread>

namespace Harness {

namespace {
std::atomic<bool> termination_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free, "set from a signal handler");
}  // namespace

void AgenticLoop::request_termination() noexcept { termination_requested.store(true); }

std::size_t AgenticLoop::step_threads() {
  constexpr std::size_t kDefault = 32;
  const char* raw = ::getenv("HARNESS_STEP_THREADS");
  if (raw == nullptr) return kDefault;
  const long parsed = std::strtol(raw, nullptr, 10);
  return parsed > 0 ? static_cast<std::size_t>(parsed) : kDefault;
}

AgenticLoop& AgenticLoop::instance() {
  static AgenticLoop loop;
  return loop;
}

RunOutcome AgenticLoop::run_agent(const Config& config, const std::string& task) {
  std::optional<AgentHome> home;
  std::filesystem::path run_dir = new_run_dir(config, config.agent_role);
  if (!config.agent_id.empty()) {
    auto claimed = AgentHome::claim(config);
    if (!claimed) {
      const std::string reason =
          claimed.error().busy ? "agent_busy" : "agent_home_unavailable: " + claimed.error().message;
      return RunOutcome{reason, exit_code_for(reason), 0, 0.0, {}, {}};
    }
    home.emplace(std::move(*claimed));
    run_dir = home->new_run_dir();
    if (!home->record_start(run_dir, config.agent_role, task)) {
      const std::string reason = "journal_failed: cannot write the start of the run";
      return RunOutcome{reason, exit_code_for(reason), 0, 0.0, {}, {}};
    }
  }

  root_agent_ = std::make_unique<Agent>(config, config.agent_role, task, run_dir);
  if (home) root_agent_->attach_inbox(Inbox(config.agent_dir() / "inbox"));
  std::optional<std::chrono::steady_clock::time_point> deadline;
  bool abandoned = false;
  while (!root_agent_->halted()) {
    if (termination_requested.load() && !deadline) {
      root_agent_->request_termination();
      deadline = std::chrono::steady_clock::now() + kTerminationGrace;
    }
    if (deadline && std::chrono::steady_clock::now() >= *deadline) {
      abandoned = true;
      break;
    }
    root_agent_->schedule_step();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  // A subagent's step can still be on the pool when the root halts; it must not
  // outlive the tree it belongs to.
  if (deadline && !abandoned) {
    abandoned = !agent_step_pool_.wait_idle_for(std::chrono::duration_cast<std::chrono::milliseconds>(
        *deadline - std::chrono::steady_clock::now()));
  } else if (!abandoned) {
    agent_step_pool_.wait_idle();
  }
  wait_log_writes();
  termination_requested.store(false);  // a request ends one run, not every later one

  const Agent& root = *root_agent_;
  RunOutcome outcome =
      abandoned
          ? RunOutcome{"terminated", exit_code_for("terminated"), root.turns_seen(),
                       root.spent_seen(), config.logging ? root.run_dir() : std::filesystem::path{},
                       {}, true}
          : RunOutcome{root.stop_reason(), exit_code_for(root.stop_reason()), root.turns(),
                       root.spent_usd(), config.logging ? root.run_dir() : std::filesystem::path{},
                       root.result()};
  // A run the journal does not record would be invisible to the next run, so the
  // caller must not treat it as having succeeded.
  if (home && !home->record_end(outcome)) {
    outcome.stop_reason = "journal_failed: ran, but could not record the end (" +
                          outcome.stop_reason + ")";
    outcome.exit_code = exit_code_for(outcome.stop_reason);
  }
  return outcome;
}

}  // namespace Harness
