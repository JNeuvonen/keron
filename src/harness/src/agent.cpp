#include <harness/agent.h>

#include <harness/prompt.h>

namespace Harness {

Agent::Agent(const Config& config, const std::string& role)
    : config_(config), provider_(config), role_(role) {
  transcript_.push_back(ChatMessage{"system", build_prompt(config, "").joined(), {}, {}, {}});
}

Agent::~Agent() = default;

void Agent::step_impl(ThreadPool& thread_pool) {
  for (auto& subagent : subagents_) {
    subagent->step(thread_pool);
  }
  run_model_call();
  working_.store(false);
}

void Agent::run_model_call() {
  const auto response = provider_.chat(transcript_, tool_schemas(config_.tools));
  if (!response) {
    last_error_ = response.error().message;
    done_.store(true);
    return;
  }

  transcript_.push_back(response->message);

  // No tool call means the model has said what it has to say.
  if (response->message.tool_calls.empty()) {
    done_.store(true);
    return;
  }

  for (const ToolCall& call : response->message.tool_calls) {
    const ToolSpec* spec = config_.find_tool(call.name);
    if (spec == nullptr) {
      // Recoverable: a model that invented a tool name can correct itself if it
      // is told so, where aborting the run teaches it nothing.
      transcript_.push_back(ChatMessage{"tool", "unknown tool: " + call.name, {}, {}, call.id});
      continue;
    }
    if (spec->ends_loop) {
      done_.store(true);
      return;
    }
    // TODO: execute the tool subprocess and append its result.
    transcript_.push_back(ChatMessage{"tool", "tool execution not wired up yet", {}, {}, call.id});
  }
}

void Agent::step(ThreadPool& thread_pool) {
  if (is_working() || is_done()) {
    return;
  }

  working_.store(true);
  thread_pool.submit([this, &thread_pool]() { step_impl(thread_pool); });
}

}  // namespace Harness
