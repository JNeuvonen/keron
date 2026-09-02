#include <harness/agentic_loop.h>

#include <iostream>
namespace Harness {

AgenticLoop::AgenticLoop(const Config& config) : config_(config) {
  root_agent_ = std::make_unique<Agent>(config_, config_.agent_role);
}

AgenticLoop::~AgenticLoop() = default;

void AgenticLoop::run_agent() {
  while (true) {
  }
}

}  // namespace Harness
