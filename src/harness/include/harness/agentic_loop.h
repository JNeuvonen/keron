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

  // Steps the root agent until it is done, then returns. The loop never decides
  // whether to run again — the caller reads the outcome and decides that.
  void run_agent(const std::string& task);

  const Agent& root() const { return *root_agent_; }

 private:
  const Config& config_;
  ThreadPool agent_work_pool_{32};
  std::unique_ptr<Agent> root_agent_;
};

}  // namespace Harness
