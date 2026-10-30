#pragma once

#include <harness/agent.h>
#include <harness/agent_home.h>
#include <harness/config.h>
#include <harness/thread_pool.h>

#include <chrono>
#include <memory>

namespace Harness {

class AgenticLoop {
 public:
  static AgenticLoop& instance();

  ThreadPool& agent_steps() { return agent_step_pool_; }
  ThreadPool& log_writes() { return log_write_pool_; }
  void wait_log_writes() { log_write_pool_.wait_idle(); }

  // Steps the root agent until it is done, then returns. The loop never decides
  // whether to run again — the caller reads the outcome and decides that.
  RunOutcome run_agent(const Config& config, const std::string& task);

  const Agent& root() const { return *root_agent_; }

  // Async-signal-safe. The run stops at its next step as `terminated`; a step
  // that does not end within the grace period is abandoned.
  static void request_termination() noexcept;
  static constexpr std::chrono::seconds kTerminationGrace{20};

  AgenticLoop(const AgenticLoop&) = delete;
  AgenticLoop& operator=(const AgenticLoop&) = delete;

 private:
  AgenticLoop() = default;

  // HARNESS_STEP_THREADS sizes how many agents of one run can step at once.
  static std::size_t step_threads();

  ThreadPool agent_step_pool_{step_threads()};
  ThreadPool log_write_pool_{4};
  std::unique_ptr<Agent> root_agent_;
};

}  // namespace Harness
