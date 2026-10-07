#include <harness/agentic_loop.h>

#include <chrono>
#include <thread>

namespace Harness {

AgenticLoop& AgenticLoop::instance() {
  static AgenticLoop loop;
  return loop;
}

void AgenticLoop::run_agent(const Config& config, const std::string& task) {
  root_agent_ = std::make_unique<Agent>(config, config.agent_role, task);

  while (!root_agent_->halted()) {
    root_agent_->schedule_step();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  // A subagent's step can still be on the pool when the root halts; it must not
  // outlive the tree it belongs to.
  agent_step_pool_.wait_idle();
  wait_log_writes();
}

}  // namespace Harness
