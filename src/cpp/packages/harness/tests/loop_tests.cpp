#include <harness/loop.h>

#include <cstdlib>
#include <filesystem>

#include <testing/check.h>

using namespace Harness;

namespace {
std::filesystem::path test_home() {
  return std::filesystem::path(FIXTURE_DIR) / "harness_home";
}
}  // namespace

namespace {

Config load() {
  auto config = load_config(std::filesystem::path(FIXTURE_DIR) / "config.json", test_home());
  if (!config) {
    check::expect(false, "fixture config: " + config.error().message);
    return Config{};
  }
  return *config;
}

// A model that replays a fixed script, so the loop runs end to end with no
// network and no nondeterminism.
ModelClient scripted(std::vector<ModelResponse> responses) {
  auto index = std::make_shared<std::size_t>(0);
  auto script = std::make_shared<std::vector<ModelResponse>>(std::move(responses));
  return [index, script](const Config&, const Transcript&) -> ModelResponse {
    if (*index >= script->size()) return ModelResponse{false, "script exhausted", "", {}, {}};
    return (*script)[(*index)++];
  };
}

ModelResponse calls(std::string tool, std::string arguments) {
  ModelResponse response;
  response.tool_calls.push_back(ToolCall{"call-1", std::move(tool), std::move(arguments)});
  response.usage = Usage{10, 5};
  return response;
}

ModelResponse says(std::string text) {
  ModelResponse response;
  response.text = std::move(text);
  response.usage = Usage{10, 5};
  return response;
}

void a_tool_call_runs_and_the_result_comes_back() {
  const Config config = load();
  const ToolRunner tools{config};
  const RunResult result = run_loop(
      config, scripted({calls("echo", R"({"value":42})"), says("done")}), tools, "do the thing");

  check::expect(result.stop_reason == StopReason::ModelFinished,
                "the loop ends when the model stops calling tools");
  check::expect_eq(result.tool_calls_made, 1, "one tool ran");

  const auto& messages = result.transcript.messages;
  check::expect_eq(messages.size(), std::size_t{5},
                   "system, task, assistant, tool result, assistant");
  check::expect(messages[0].role == Role::System, "the prompt is the first message");
  check::expect(messages[3].role == Role::ToolResult, "the tool result is fed back");
  check::expect(!messages[3].is_error, "and it succeeded");
  check::expect(messages[3].text.find("42") != std::string::npos,
                "carrying what the tool actually returned");
  check::expect_eq(result.transcript.usage.total(), std::int64_t{30}, "usage accumulates");
}

// A signal tool ends the run without executing anything.
void a_signal_tool_stops_the_run() {
  const Config config = load();
  const ToolRunner tools{config};
  const RunResult result = run_loop(
      config, scripted({calls("echo", "{}"), calls("work_complete", R"({"summary":"closed"})")}),
      tools, "close the books");

  check::expect(result.stop_reason == StopReason::EndedByTool, "the terminating tool stopped the loop");
  check::expect_eq(result.ending_tool, std::string("work_complete"), "which one fired");
  check::expect(result.ending_arguments.find("closed") != std::string::npos,
                "and what it said, for the caller to act on");
  check::expect_eq(result.tool_calls_made, 1, "only the real tool ran; the terminator executed nothing");
}

// A hallucinated tool name is recoverable, so it is a tool error rather than an abort.
void an_unknown_tool_is_reported_not_fatal() {
  const Config config = load();
  const ToolRunner tools{config};
  const RunResult result =
      run_loop(config, scripted({calls("no_such_tool", "{}"), says("sorry")}), tools, "go");

  check::expect(result.stop_reason == StopReason::ModelFinished, "the run continued");
  check::expect_eq(result.tool_calls_made, 0, "nothing was executed");
  const auto& message = result.transcript.messages[3];
  check::expect(message.is_error, "the model was told it was an error");
  check::expect(message.text.find("unknown tool") != std::string::npos, "and which name failed");
}

void a_failing_tool_does_not_stop_the_loop() {
  const Config config = load();
  const ToolRunner tools{config};
  const RunResult result =
      run_loop(config, scripted({calls("failing", "{}"), says("i will try something else")}),
               tools, "go");

  check::expect(result.stop_reason == StopReason::ModelFinished, "the model gets to react");
  check::expect(result.transcript.messages[3].is_error, "the failure is marked as one");
  check::expect(result.transcript.messages[3].text.find("refused") != std::string::npos,
                "with the tool's own explanation");
}

// With no turn cap the run continues until the model ends it, so a config that
// would once have been capped now keeps going.
void an_unset_turn_cap_runs_until_a_tool_ends_it() {
  Config config = load();
  config.budget.max_turns = 0;
  const ToolRunner tools{config};

  const RunResult result = run_loop(
      config,
      scripted({calls("echo", "{}"), calls("echo", "{}"), calls("echo", "{}"),
                calls("echo", "{}"), calls("work_complete", R"({"summary":"done"})")}),
      tools, "go");

  check::expect(result.stop_reason == StopReason::EndedByTool, "the model ended it");
  check::expect_eq(result.transcript.turns, 5, "after more turns than the old cap allowed");
  check::expect_eq(result.tool_calls_made, 4, "the terminator itself executed nothing");
}

// ends_loop is independent of having something to run.
void a_tool_can_both_run_and_end_the_run() {
  Config config = load();
  ToolSpec* echo = const_cast<ToolSpec*>(config.find_tool("echo"));
  echo->ends_loop = true;
  const ToolRunner tools{config};

  const RunResult result =
      run_loop(config, scripted({calls("echo", R"({"value":7})"), says("unreachable")}), tools, "go");

  check::expect(result.stop_reason == StopReason::EndedByTool, "it ended the run");
  check::expect_eq(result.tool_calls_made, 1, "and still executed");
  check::expect(result.transcript.messages.back().text.find("7") != std::string::npos,
                "its result is in the transcript before the run stops");
}

void budgets_stop_the_run() {
  Config config = load();
  const ToolRunner tools{config};

  config.budget.max_turns = 2;
  const RunResult turns = run_loop(
      config, scripted({calls("echo", "{}"), calls("echo", "{}"), calls("echo", "{}")}), tools, "go");
  check::expect(turns.stop_reason == StopReason::TurnLimit, "the turn cap holds");
  check::expect_eq(turns.transcript.turns, 2, "and stops exactly at it");

  config = load();
  config.budget.tokens = 20;  // each scripted turn costs 15
  const RunResult tokens = run_loop(
      config, scripted({calls("echo", "{}"), calls("echo", "{}"), calls("echo", "{}")}), tools, "go");
  check::expect(tokens.stop_reason == StopReason::TokenBudget, "the token budget holds");
  check::expect(tokens.transcript.usage.total() >= 20, "checked after it was exceeded, not before");

  config = load();
  config.budget.wall_clock_seconds = 0;
  const RunResult clock = run_loop(config, scripted({says("never reached")}), tools, "go");
  check::expect(clock.stop_reason == StopReason::WallClockBudget, "the clock holds");
  check::expect_eq(clock.transcript.turns, 0, "an exhausted budget costs no model call at all");
}

void a_model_error_ends_the_run() {
  const Config config = load();
  const ToolRunner tools{config};
  const RunResult result =
      run_loop(config, scripted({ModelResponse{false, "429 rate limited", "", {}, {}}}), tools, "go");

  check::expect(result.stop_reason == StopReason::ModelError, "a provider failure stops the run");
  check::expect(result.transcript.messages.back().is_error, "and is recorded in the transcript");
}

// Context is fetched once and joins the task in the first user message, leaving
// the system prompt byte-identical so its cache survives across runs.
void context_reaches_the_first_user_message() {
  Config config = load();
  config.context.exec = {config.executables.at("python").path,
                         (std::filesystem::path(FIXTURE_DIR) / "context_tool.py").string()};
  const ToolRunner tools{config};

  const RunResult result = run_loop(config, scripted({says("understood")}), tools, "close September");

  check::expect(result.stop_reason == StopReason::ModelFinished, "the run proceeded");
  const auto& system = result.transcript.messages[0];
  const auto& first_user = result.transcript.messages[1];
  check::expect_eq(system.text, config.system_prompt, "the system prompt is untouched");
  check::expect(first_user.text.find("CHART:") != std::string::npos,
                "the context landed in the first user message");
  check::expect(first_user.text.find("close September") != std::string::npos,
                "alongside the task");
}

// A run that cannot read its context should not start: an agent coding against a
// chart of accounts it could not load is worse than no run.
void a_failing_context_stops_the_run() {
  Config config = load();
  config.context.exec = {config.executables.at("python").path,
                         (std::filesystem::path(FIXTURE_DIR) / "fail_tool.py").string()};
  const ToolRunner tools{config};

  const RunResult result = run_loop(config, scripted({says("never reached")}), tools, "go");
  check::expect(result.stop_reason == StopReason::ContextUnavailable, "the run stopped");
  check::expect_eq(result.transcript.turns, 0, "before spending a single turn");
  check::expect(result.transcript.messages.back().is_error, "and says why");
}

}  // namespace

int main() {
  // The fixture declares this on one of its tools, and a config may only declare
  // variables that resolve, so set it the way a scheduler would.
  ::setenv("HARNESS_TEST_ALLOWED", "visible", 1);
  ::setenv("HARNESS_TEST_KEY", "not-a-real-key", 1);

  a_tool_call_runs_and_the_result_comes_back();
  a_signal_tool_stops_the_run();
  an_unknown_tool_is_reported_not_fatal();
  a_failing_tool_does_not_stop_the_loop();
  an_unset_turn_cap_runs_until_a_tool_ends_it();
  a_tool_can_both_run_and_end_the_run();
  budgets_stop_the_run();
  a_model_error_ends_the_run();
  context_reaches_the_first_user_message();
  a_failing_context_stops_the_run();
  return check::report("loop");
}
