#pragma once

#include <harness/chat.h>
#include <harness/config.h>
#include <harness/provider.h>
#include <harness/thread_pool.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace Harness {

class Agent {
 public:
  // `task` becomes the first user message. The harness treats it as opaque text;
  // whether it is a task, a question or a standing instruction is the consumer's
  // framing, not ours.
  Agent(const Config& config, const std::string& role, const std::string& task);
  ~Agent();

  Agent(const Agent&) = delete;
  Agent& operator=(const Agent&) = delete;

  void step(ThreadPool& thread_pool);
  bool is_working() const { return working_.load(); }

  bool is_stop_hit() const { return is_stop_hit_.load(); }

  const std::vector<ChatMessage>& transcript() const { return transcript_; }
  int turns() const { return turns_; }

 private:
  void step_impl(ThreadPool& thread_pool);
  void run_model_call();
  const Config& config_;
  Provider provider_;
  std::string role_;
  std::vector<ChatMessage> transcript_;
  std::vector<std::unique_ptr<Agent>> subagents_;

  // Atomics are not movable, so an Agent is neither copied nor moved. It is held
  // through unique_ptr wherever it needs to live in a container.
  std::atomic<bool> working_{false};
  std::atomic<bool> is_stop_hit_{false};

  int turns_ = 0;
  std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
};

}  // namespace Harness
