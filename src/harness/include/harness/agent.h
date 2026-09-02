#pragma once

#include <harness/chat.h>
#include <harness/config.h>
#include <harness/provider.h>
#include <harness/thread_pool.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace Harness {

class Agent {
 public:
  Agent(const Config& config, const std::string& role);
  ~Agent();

  Agent(const Agent&) = delete;
  Agent& operator=(const Agent&) = delete;

  void step(ThreadPool& thread_pool);
  bool is_working() const { return working_.load(); }

  // True once the model answered without asking for a tool, or a tool ended the
  // run. The loop stops stepping an agent that is done.
  bool is_done() const { return done_.load(); }

  const std::vector<ChatMessage>& transcript() const { return transcript_; }
  const std::string& last_error() const { return last_error_; }

 private:
  void step_impl(ThreadPool& thread_pool);
  void run_model_call();
  const Config& config_;
  Provider provider_;
  std::string role_;
  std::vector<ChatMessage> transcript_;
  std::string last_error_;
  std::vector<std::unique_ptr<Agent>> subagents_;

  // Atomics are not movable, so an Agent is neither copied nor moved. It is held
  // through unique_ptr wherever it needs to live in a container.
  std::atomic<bool> working_{false};
  std::atomic<bool> done_{false};
};

}  // namespace Harness
