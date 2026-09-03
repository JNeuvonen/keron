#include <harness/agent.h>
#include <harness/agentic_loop.h>
#include <harness/compaction.h>
#include <harness/prompt.h>
#include <harness/time.h>

namespace Harness {

std::filesystem::path new_run_dir(const Config& config, const std::string& role) {
  return config.runs_dir() / role / std::to_string(utc_timestamp_ms());
}

Agent::Agent(const Config& config, const std::string& role, const std::string& task)
    : config_(config),
      provider_(config),
      role_(role),
      log_(new_run_dir(config, role), config.logging) {
  if (!log_.ok()) {
    halted_.store(true);
    stop_reason_ = "log_failed";
    return;
  }

  std::vector<std::string> model_ids;
  model_ids.reserve(config.models.size());
  for (const ModelEndpoint& model : config.models) model_ids.push_back(model.id);
  if (!log_.header(role, tool_schemas(config.tools), model_ids)) {
    halted_.store(true);
    stop_reason_ = "log_failed";
    return;
  }

  push_message(ChatMessage{"system", build_prompt(config, "").joined(), {}, {}, {}});
  if (halted()) return;
  push_message(ChatMessage{"user", task, {}, {}, {}});
}

Agent::~Agent() = default;

void Agent::push_message(ChatMessage message) {
  transcript_.push_back(std::move(message));
  if (!log_.message(transcript_.back())) {
    halted_.store(true);
    if (stop_reason_.empty()) stop_reason_ = "log_failed";
  }
}

void Agent::halt(std::string_view reason) {
  stop_reason_ = std::string(reason);
  halted_.store(true);
  log_.stop(reason);
}

bool Agent::halt_if_over_budget() {
  if (config_.budget.max_turns > 0 && turns_ >= config_.budget.max_turns) {
    halt("max_turns");
    return true;
  }
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started_)
          .count();
  if (config_.budget.wall_clock_seconds > 0 && elapsed >= config_.budget.wall_clock_seconds) {
    halt("wall_clock");
    return true;
  }
  return false;
}

void Agent::collect_finished_tools() {
  const auto now = std::chrono::steady_clock::now();
  for (InFlightTool& tool : in_flight_tools_) {
    if (tool.finished) continue;
    if (tool.child) {
      if (!tool.child->still_running(0)) {
        const SubprocessResult result = tool.child->take_result();
        tool.content = result.ok() ? result.value.dump() : result.error;
        tool.finished = true;
      }
      continue;
    }
    if (tool.sleep_until && now >= *tool.sleep_until) {
      tool.content = nlohmann::json{{"slept", tool.sleep_seconds}}.dump();
      tool.finished = true;
    }
  }
}

void Agent::dispatch_tools(const std::vector<ToolCall>& calls) {
  for (const ToolCall& call : calls) {
    InFlightTool tool;
    tool.tool_call_id = call.id;
    tool.name = call.name;

    if (call.name == "sleep") {
      if (!call.arguments.is_object() || !call.arguments.contains("seconds") ||
          !call.arguments.at("seconds").is_number()) {
        tool.content = "sleep requires a non-negative seconds number";
        tool.finished = true;
      } else {
        const double seconds = call.arguments.at("seconds").get<double>();
        if (seconds < 0) {
          tool.content = "sleep requires a non-negative seconds number";
          tool.finished = true;
        } else {
          tool.sleep_seconds = seconds;
          tool.sleep_until =
              std::chrono::steady_clock::now() +
              std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                  std::chrono::duration<double>(seconds));
        }
      }
      in_flight_tools_.push_back(std::move(tool));
      continue;
    }

    const ToolSpec* spec = config_.find_tool(call.name);
    if (spec == nullptr) {
      tool.content = "unknown tool: " + call.name;
      tool.finished = true;
    } else {
      tool.ends_loop = spec->ends_loop;
      if (spec->exec.empty()) {
        tool.content = call.arguments.dump();
        tool.finished = true;
      } else {
        tool.child = start_tool(config_, *spec, call.arguments);
      }
    }
    in_flight_tools_.push_back(std::move(tool));
  }
}

void Agent::run_step() {
  for (auto& subagent : subagents_) {
    subagent->schedule_step();
  }

  collect_finished_tools();

  bool any_finished = false;
  for (const InFlightTool& tool : in_flight_tools_) {
    if (tool.finished) any_finished = true;
  }
  if (!in_flight_tools_.empty() && !any_finished) {
    halt_if_over_budget();
    step_in_progress_.store(false);
    return;
  }

  step_agent();
  step_in_progress_.store(false);
}

void Agent::step_agent() {
  bool ends = false;
  for (std::size_t i = 0; i < in_flight_tools_.size();) {
    InFlightTool& tool = in_flight_tools_[i];
    if (!tool.finished) {
      ++i;
      continue;
    }
    push_message(ChatMessage{"tool", tool.content, {}, {}, tool.tool_call_id});
    if (tool.ends_loop) ends = true;
    in_flight_tools_.erase(in_flight_tools_.begin() + i);
    if (halted()) return;
  }
  if (ends) {
    halt("ends_loop");
    return;
  }

  if (halt_if_over_budget()) return;

  const nlohmann::json tools = tool_schemas(config_.tools);
  if (const ModelEndpoint* model = config_.primary_model()) {
    const CompactResult compacted =
        compact_transcript(transcript_, tools, config_.compaction, model->context_tokens);
    for (const CompactCut& cut : compacted.cuts) {
      if (!log_.compact(cut.tool_call_id, cut.chars_before, cut.chars_after)) {
        halted_.store(true);
        if (stop_reason_.empty()) stop_reason_ = "log_failed";
        return;
      }
    }
    if (compacted.outcome == CompactOutcome::context_exhausted) {
      halt("context_exhausted");
      return;
    }
  }

  ++turns_;
  const auto response = provider_.chat(transcript_, tools);
  if (!response) {
    if (!log_.turn_error(turns_, response.error().message, response.error().model_id,
                         response.error().status)) {
      halted_.store(true);
      if (stop_reason_.empty()) stop_reason_ = "log_failed";
      return;
    }
    halt("provider_error");
    return;
  }

  if (!log_.turn(turns_, *response)) {
    halted_.store(true);
    if (stop_reason_.empty()) stop_reason_ = "log_failed";
    return;
  }

  push_message(response->message);
  if (halted()) return;

  if (response->message.tool_calls.empty()) {
    halt("no_tool_calls");
    return;
  }

  dispatch_tools(response->message.tool_calls);
}

void Agent::schedule_step() {
  if (step_in_progress() || halted()) {
    return;
  }

  step_in_progress_.store(true);
  AgenticLoop::instance().agent_steps().submit([this]() { run_step(); });
}

}  // namespace Harness
