#include <harness/agentic_loop.h>

#include <chrono>
#include <thread>

namespace Harness {

AgenticLoop::AgenticLoop(const Config& config) : config_(config) {}

AgenticLoop::~AgenticLoop() = default;

void AgenticLoop::run_agent(const std::string& task) {
  root_agent_ = std::make_unique<Agent>(config_, config_.agent_role, task);

  // A tick: step whatever is not already working, and wait. step() returns
  // immediately, so this thread stays free for the subagent tree that will hang
  // off the root.
  while (!root_agent_->is_stop_hit()) {
    root_agent_->step(agent_work_pool_);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

}  // namespace Harness
