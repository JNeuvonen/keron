#pragma once

#include <harness/agent.h>
#include <harness/config.h>
#include <harness/thread_pool.h>

#include <memory>

namespace Harness {

class AgenticLoop {
 public:
  AgenticLoop(const Config& config);
  ~AgenticLoop();

  void run_agent();

 private:
  const Config& config_;
  ThreadPool agent_work_pool_{32};
  std::unique_ptr<Agent> root_agent_;
};

}  // namespace Harness
