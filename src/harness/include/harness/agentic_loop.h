#pragma once

#include <harness/agent.h>
#include <harness/agent_home.h>
#include <harness/config.h>
#include <harness/thread_pool.h>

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

  AgenticLoop(const AgenticLoop&) = delete;
  AgenticLoop& operator=(const AgenticLoop&) = delete;

 private:
  AgenticLoop() = default;

  ThreadPool agent_step_pool_{32};
  ThreadPool log_write_pool_{4};
  std::unique_ptr<Agent> root_agent_;
};

}  // namespace Harness
