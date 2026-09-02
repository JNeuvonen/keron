#include <harness/loop.h>

#include <chrono>

namespace Harness {

std::string_view stop_reason_name(StopReason reason) {
  switch (reason) {
    case StopReason::ModelFinished: return "ModelFinished";
    case StopReason::EndedByTool: return "EndedByTool";
    case StopReason::TurnLimit: return "TurnLimit";
    case StopReason::TokenBudget: return "TokenBudget";
    case StopReason::WallClockBudget: return "WallClockBudget";
    case StopReason::ModelError: return "ModelError";
    case StopReason::ContextUnavailable: return "ContextUnavailable";
  }
  return "Unknown";
}

RunResult run_loop(const Config& config, const ModelClient& model, const ToolRunner& tools,
                   std::string task) {
  const auto started = std::chrono::steady_clock::now();

  RunResult result;
  result.transcript.messages.push_back(Message{Role::System, config.system_prompt, {}, {}, false});

  // Context joins the task in the first user message, not the system prompt: the
  // system prompt is the cached prefix and per-run content there would cold-start
  // the cache on every run.
  std::string opening = std::move(task);
  if (config.context.is_set()) {
    const ToolInvocation fetched = tools.run(config.context);
    if (!fetched.ok) {
      result.transcript.messages.push_back(
          Message{Role::User, "context unavailable: " + fetched.output, {}, {}, true});
      result.stop_reason = StopReason::ContextUnavailable;
      return result;
    }
    opening = fetched.output + "\n\n" + opening;
  }
  result.transcript.messages.push_back(Message{Role::User, std::move(opening), {}, {}, false});

  while (true) {
    // Budgets are checked before the call that would spend them, so an exhausted
    // budget costs nothing rather than one more turn.
    if (config.budget.max_turns > 0 && result.transcript.turns >= config.budget.max_turns) {
      result.stop_reason = StopReason::TurnLimit;
      return result;
    }
    if (result.transcript.usage.total() >= config.budget.tokens) {
      result.stop_reason = StopReason::TokenBudget;
      return result;
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::steady_clock::now() - started).count();
    if (elapsed >= config.budget.wall_clock_seconds) {
      result.stop_reason = StopReason::WallClockBudget;
      return result;
    }

    const ModelResponse response = model(config, result.transcript);
    ++result.transcript.turns;
    result.transcript.usage.input_tokens += response.usage.input_tokens;
    result.transcript.usage.output_tokens += response.usage.output_tokens;

    if (!response.ok) {
      result.transcript.messages.push_back(
          Message{Role::Assistant, response.error, {}, {}, true});
      result.stop_reason = StopReason::ModelError;
      return result;
    }

    result.transcript.messages.push_back(
        Message{Role::Assistant, response.text, response.tool_calls, {}, false});

    if (response.tool_calls.empty()) {
      result.stop_reason = StopReason::ModelFinished;
      return result;
    }

    for (const ToolCall& call : response.tool_calls) {
      const ToolSpec* spec = config.find_tool(call.name);

      if (spec == nullptr) {
        // Handed back as a tool error rather than aborting: a model that
        // hallucinates a tool name can recover if it is told so.
        result.transcript.messages.push_back(
            Message{Role::ToolResult, "unknown tool: " + call.name, {}, call.id, true});
        continue;
      }

      // Running and ending are independent: a bare work_complete ends without
      // executing, while a tool that does real work may also end the run.
      if (!spec->has_nothing_to_run()) {
        const ToolInvocation invocation = tools.run(*spec, call.arguments_json);
        ++result.tool_calls_made;
        result.transcript.messages.push_back(
            Message{Role::ToolResult, invocation.output, {}, call.id, !invocation.ok});
      }

      if (spec->ends_loop) {
        result.stop_reason = StopReason::EndedByTool;
        result.ending_tool = call.name;
        result.ending_arguments = call.arguments_json;
        return result;
      }
    }
  }
}

}  // namespace Harness
