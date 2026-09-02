#include <harness/loop.h>

#include <harness/prompt.h>

#include <algorithm>
#include <chrono>

namespace Harness {

PruneResult prune_tool_output(Transcript& transcript, const Compaction& policy) {
  PruneResult result;
  if (transcript.messages.empty()) return result;

  const std::size_t protected_from =
      transcript.messages.size() > static_cast<std::size_t>(policy.protect_recent_messages)
          ? transcript.messages.size() - static_cast<std::size_t>(policy.protect_recent_messages)
          : 0;

  const std::size_t start = static_cast<std::size_t>(policy.protect_leading_messages);
  for (std::size_t index = start; index < protected_from; ++index) {
    Message& message = transcript.messages[index];
    if (message.role != Role::ToolResult || message.pruned) continue;
    if (message.text.size() <= policy.tool_output_max_chars) continue;

    const std::size_t before = message.text.size();
    message.text.resize(policy.tool_output_max_chars);
    // Say so in the transcript: a model that cannot tell truncation from a short
    // answer will draw conclusions from the wrong thing.
    message.text += "\n... [truncated, " + std::to_string(before - policy.tool_output_max_chars) +
                    " characters removed to make room]";
    message.pruned = true;
    ++result.messages_pruned;
    result.characters_freed += before - message.text.size();
  }
  return result;
}

std::string_view stop_reason_name(StopReason reason) {
  switch (reason) {
    case StopReason::ModelFinished: return "ModelFinished";
    case StopReason::EndedByTool: return "EndedByTool";
    case StopReason::TurnLimit: return "TurnLimit";
    case StopReason::TokenBudget: return "TokenBudget";
    case StopReason::WallClockBudget: return "WallClockBudget";
    case StopReason::ModelError: return "ModelError";
    case StopReason::ContextUnavailable: return "ContextUnavailable";
    case StopReason::ContextExhausted: return "ContextExhausted";
  }
  return "Unknown";
}

RunResult run_loop(const Config& config, const ModelClient& model, const ToolRunner& tools,
                   std::string task) {
  const auto started = std::chrono::steady_clock::now();

  RunResult result;

  std::string context;
  if (config.context.is_set()) {
    const ToolInvocation fetched = tools.run(config.context);
    if (!fetched.ok) {
      result.transcript.messages.push_back(
          Message{Role::User, "context unavailable: " + fetched.output, {}, {}, true});
      result.stop_reason = StopReason::ContextUnavailable;
      return result;
    }
    context = fetched.output;
  }

  const PromptSections prompt = build_prompt(config, context);
  result.transcript.messages.push_back(Message{Role::System, prompt.joined(), {}, {}, false});
  result.transcript.messages.push_back(Message{Role::User, std::move(task), {}, {}, false});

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
    result.transcript.prompt_tokens = response.usage.input_tokens;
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

    const std::int64_t window = config.models.empty() ? 0 : config.models.front().context_tokens;
    if (window > 0 && result.transcript.prompt_tokens >= config.compaction.trigger_tokens(window)) {
      const PruneResult pruned = prune_tool_output(result.transcript, config.compaction);
      if (pruned.did_anything()) {
        ++result.prunes;
      } else if (result.transcript.prompt_tokens >= window) {
        // Already over the window with nothing left to cut: continuing would
        // only produce a provider error, so stop and say why.
        result.stop_reason = StopReason::ContextExhausted;
        return result;
      }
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
