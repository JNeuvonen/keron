#pragma once

#include <functional>
#include <string>
#include <string_view>

#include <harness/config.h>
#include <harness/tool_runner.h>
#include <harness/transcript.h>

namespace Harness {

// Truncates the oldest tool results, leaving the most recent messages intact.
// Tool output dominates a long run, and the model needs its immediate working
// state far more than the twentieth query result from an hour ago.
//
// Deterministic and free: no model call, so a run near its limit does not have
// to spend tokens to make room for tokens.
PruneResult prune_tool_output(Transcript& transcript, const Compaction& policy);

enum class StopReason {
  ModelFinished,    // the model replied without calling a tool
  EndedByTool,      // a tool marked ends_loop was called; the consumer defines what it means
  TurnLimit,        // only reachable when max_turns is set
  TokenBudget,
  WallClockBudget,
  ModelError,
  ContextUnavailable,  // the context provider failed; the run never started
  ContextExhausted,    // over the window with nothing left to prune
};

std::string_view stop_reason_name(StopReason reason);

struct ModelResponse {
  bool ok = true;
  std::string error;
  std::string text;
  std::vector<ToolCall> tool_calls;
  Usage usage;
};

// The provider seam. A real client is a function object holding an HTTP
// connection; tests supply a scripted one, so the loop is exercised end to end
// without a network.
using ModelClient = std::function<ModelResponse(const Config&, const Transcript&)>;

struct RunResult {
  StopReason stop_reason = StopReason::ModelFinished;
  std::string ending_tool;        // set when stop_reason is EndedByTool
  std::string ending_arguments;   // the arguments it was called with, verbatim
  Transcript transcript;
  int tool_calls_made = 0;
  int prunes = 0;
};

// Runs until the model stops calling tools, a signal tool fires, or a budget is
// exhausted. It never decides whether to run again — the caller reads the stop
// reason and decides that, because only the caller knows what unfinished means.
RunResult run_loop(const Config& config, const ModelClient& model, const ToolRunner& tools,
                   std::string task);

}  // namespace Harness
