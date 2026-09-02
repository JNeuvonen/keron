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

// The system prompt is assembled at run start: environment the harness knows,
// then the prompt file, then whatever the context provider fetched.
void context_is_assembled_into_the_system_prompt() {
  Config config = load();
  config.context.exec = {config.executables.at("python").path,
                         (std::filesystem::path(FIXTURE_DIR) / "context_tool.py").string()};
  const ToolRunner tools{config};

  const RunResult result = run_loop(config, scripted({says("understood")}), tools, "close September");

  check::expect(result.stop_reason == StopReason::ModelFinished, "the run proceeded");
  const auto& system = result.transcript.messages[0];
  const auto& first_user = result.transcript.messages[1];

  check::expect(system.text.find("<environment>") != std::string::npos,
                "the harness contributes what it knows");
  check::expect(system.text.find(config.role_prompt) != std::string::npos,
                "the prompt file is included verbatim");
  check::expect(system.text.find("CHART:") != std::string::npos,
                "and the fetched context");
  check::expect(system.text.find("<environment>") < system.text.find(config.role_prompt),
                "in a stable order, because this is the cached prefix");

  check::expect_eq(first_user.text, std::string("close September"),
                   "the first user message is the task and nothing else");
}

// Pruning is deterministic and free: a run near its limit must not have to spend
// tokens to make room for tokens.
void old_tool_output_is_pruned_and_recent_output_is_not() {
  Config config = load();
  config.compaction.tool_output_max_chars = 50;
  config.compaction.protect_recent_messages = 2;
  config.compaction.protect_leading_messages = 1;  // just the system prompt

  Transcript transcript;
  transcript.messages.push_back(Message{Role::System, "prompt", {}, {}, false});
  for (int index = 0; index < 5; ++index) {
    transcript.messages.push_back(
        Message{Role::ToolResult, std::string(500, 'x'), {}, "call", false});
  }
  const std::size_t before = transcript.messages.back().text.size();

  const PruneResult pruned = prune_tool_output(transcript, config.compaction);
  check::expect(pruned.did_anything(), "something was pruned");
  check::expect_eq(pruned.messages_pruned, 3, "all but the protected tail");
  check::expect(transcript.messages[1].text.size() < 200, "an old result was cut");
  check::expect(transcript.messages[1].text.find("truncated") != std::string::npos,
                "and says so, so the model does not read it as a short answer");
  check::expect_eq(transcript.messages.back().text.size(), before, "the newest is untouched");
  check::expect_eq(transcript.messages[0].text, std::string("prompt"),
                   "and the system prompt is never pruned");

  check::expect(!prune_tool_output(transcript, config.compaction).did_anything(),
                "a second pass finds nothing left to cut");
}

// The opening establishes the working set. Dropping it makes the agent fetch it
// all again, which costs more than the prune saved.
void the_opening_is_protected_too() {
  Config config = load();
  config.compaction.tool_output_max_chars = 50;
  config.compaction.protect_recent_messages = 1;
  config.compaction.protect_leading_messages = 3;

  Transcript transcript;
  transcript.messages.push_back(Message{Role::System, "prompt", {}, {}, false});
  transcript.messages.push_back(Message{Role::User, "the original task", {}, {}, false});
  for (int index = 0; index < 6; ++index) {
    transcript.messages.push_back(
        Message{Role::ToolResult, std::string(500, 'x'), {}, "call", false});
  }

  prune_tool_output(transcript, config.compaction);

  check::expect_eq(transcript.messages[0].text, std::string("prompt"), "system prompt survives");
  check::expect_eq(transcript.messages[1].text, std::string("the original task"),
                   "and so does the original task");
  check::expect_eq(transcript.messages[2].text.size(), std::size_t{500},
                   "the first tool result is inside the protected opening");
  check::expect(transcript.messages[3].text.size() < 200, "the one after it is not");
  check::expect_eq(transcript.messages.back().text.size(), std::size_t{500},
                   "and the newest is still protected at the other end");
}

// Even with nothing protected, the task is not a tool result and so is never cut.
void the_task_is_never_pruned() {
  Config config = load();
  config.compaction.tool_output_max_chars = 10;
  config.compaction.protect_recent_messages = 0;
  config.compaction.protect_leading_messages = 0;

  Transcript transcript;
  transcript.messages.push_back(Message{Role::System, std::string(500, 's'), {}, {}, false});
  transcript.messages.push_back(Message{Role::User, std::string(500, 't'), {}, {}, false});
  transcript.messages.push_back(Message{Role::ToolResult, std::string(500, 'x'), {}, "c", false});

  prune_tool_output(transcript, config.compaction);
  check::expect_eq(transcript.messages[0].text.size(), std::size_t{500}, "system prompt intact");
  check::expect_eq(transcript.messages[1].text.size(), std::size_t{500}, "task intact");
  check::expect(transcript.messages[2].text.size() < 100, "only tool output is cut");
}

// Crossing the threshold prunes rather than failing.
void crossing_the_threshold_prunes() {
  Config config = load();
  config.compaction.tool_output_max_chars = 20;
  config.compaction.protect_recent_messages = 1;
  const std::int64_t window = config.models.front().context_tokens;

  // The window and the spend budget are different limits; raise the latter so
  // this exercises the former.
  config.budget.tokens = window * 100;
  config.budget.max_turns = 3;

  // Every turn reports a prompt past 75% of the window, and calls a tool whose
  // output is long enough to be worth cutting.
  const std::string payload = R"({"value":")" + std::string(200, 'x') + R"("})";
  auto over_budget = [&](const Config&, const Transcript&) {
    ModelResponse response;
    response.tool_calls.push_back(ToolCall{"call-1", "echo", payload});
    response.usage = Usage{static_cast<std::int64_t>(window * 0.9), 5};
    return response;
  };
  const ToolRunner tools{config};

  const RunResult result = run_loop(config, over_budget, tools, "go");
  check::expect(result.stop_reason == StopReason::TurnLimit, "the run continued to its cap");
  check::expect(result.prunes > 0, "and pruned on the way rather than failing");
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
  context_is_assembled_into_the_system_prompt();
  old_tool_output_is_pruned_and_recent_output_is_not();
  the_opening_is_protected_too();
  the_task_is_never_pruned();
  crossing_the_threshold_prunes();
  a_failing_context_stops_the_run();
  return check::report("loop");
}
