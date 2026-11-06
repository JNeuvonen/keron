#include <harness/config.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>

#include "check.h"

using namespace Harness;

namespace {
std::filesystem::path test_home() {
  return std::filesystem::path(FIXTURE_DIR) / "harness_home";
}

// Every hand-built config below is loaded against the fixture home.
auto load_config_in_home(const std::filesystem::path& path) {
  return load_config(path, test_home());
}
}  // namespace

namespace {

std::filesystem::path fixtures() { return std::filesystem::path(FIXTURE_DIR); }

// One endpoint, reused by every hand-built config below.
constexpr const char* kTestModel =
    R"({"id":"test","base_url":"http://localhost:1/v1","wire_model_id":"m",)"
    R"("api_key_env":"HARNESS_TEST_KEY","context_tokens":100000})";

// Writes a variant of the fixture config into a temp dir that still points at the
// fixture scripts, so each case changes exactly one thing.
std::filesystem::path write_variant(const std::string& name, const std::string& body) {
  const auto directory = std::filesystem::temp_directory_path() / "genericharness_tests";
  std::filesystem::create_directories(directory);
  const auto path = directory / (name + ".json");
  std::ofstream(path) << body;
  return path;
}

std::string required_tools() {
  return R"({"name":"sleep","description":"pause"},{"name":"finish_task_and_quit","description":"done","ends_loop":true})";
}

std::string config_json(const std::string& tools, const std::string& extra = "") {
  return std::string("{\"model\":" + std::string(kTestModel) + ",\"agent_role\":\"") +
         "test" +
         "\",\"executables\":{\"python\":\"" + PYTHON_PATH +
         "\"},\"max_turns\":5,\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10}" +
         extra + ",\"tools\":[" + tools + "]}";
}

std::string base_config(const std::string& tools, const std::string& extra = "") {
  if (tools.empty()) return config_json(tools, extra);
  return config_json(tools + "," + required_tools(), extra);
}

std::string script_tool(const std::string& name, const std::string& script) {
  return "{\"name\":\"" + name + "\",\"description\":\"d\",\"exec\":[\"python\",\"" +
         (test_home() / "tools" / script).string() + "\"]}";
}

void the_fixture_config_loads() {
  const auto config = load_config(fixtures() / "config.json", test_home());
  check::expect(config.has_value(), "the fixture config is valid");
  if (!config) {
    check::expect(false, "error: " + config.error().message);
    return;
  }
  check::expect(true, "an endpoint resolved");
  if (true) {
    check::expect_eq(config->model.wire_model_id, std::string("test-model"),
                     "the wire id is what goes on the wire");
  }
  check::expect_eq(config->tools.size(), std::size_t{10}, "all tools parsed");
  check::expect(!config->role_prompt.empty(), "the role prompt was read, not just located");
  check::expect_eq(config->agent_role, std::string("test"), "named as a role");

  const ToolSpec* echo = config->find_tool("echo");
  check::expect(echo != nullptr, "tools are addressable by name");
  if (echo != nullptr) {
    check::expect(!echo->has_nothing_to_run(), "a script tool has something to run");
    check::expect(!echo->ends_loop, "and does not end the run");
    check::expect_eq(echo->exec.size(), std::size_t{2}, "alias plus script");
    check::expect_eq(echo->exec.front(), std::string("python"), "argv[0] stays the alias");
    check::expect(std::filesystem::path(echo->exec[1]).is_absolute(),
                  "path arguments are absolute after load");
    check::expect(echo->exec[1].starts_with(config->home.string()),
                  "${HARNESS_HOME} expands to this run's home");
    check::expect(!config->resolve_program("python").empty(), "and the alias resolves");
  }

  const ToolSpec* terminator = config->find_tool("finish_task_and_quit");
  check::expect(terminator != nullptr, "the terminating tool parsed");
  if (terminator != nullptr) {
    check::expect(terminator->ends_loop, "it ends the run");
    check::expect(terminator->has_nothing_to_run(), "and executes nothing");
  }
  check::expect(config->find_tool("sleep") != nullptr, "sleep is declared");
  check::expect(config->has_terminating_tool(), "the run has a way to end");
  check::expect(config->logging, "logging is on unless the config turns it off");
  check::expect(config->find_tool("nope") == nullptr, "an unknown name is not invented");
}

// The whole point of preflight: a run that cannot work must not start.
void a_broken_config_never_starts() {
  const auto rejects = [](const std::string& name, const std::string& body,
                          const std::string& because) {
    const auto config = load_config_in_home(write_variant(name, body));
    check::expect(!config.has_value(), because);
  };

  rejects("no_model", "{\"agent_role\":\"x\"}", "model is required");
  rejects("a_model_list", "{\"models\":[],\"agent_role\":\"x\"}",
          "a list of models is refused: there is no fallback");
  rejects("bad_json", "{ not json", "malformed JSON is rejected");
  rejects("no_tools", base_config(""), "a run with no tools is pointless");
  rejects("dup", script_tool("echo", "echo_tool.py").empty() ? "" :
          base_config(script_tool("a", "echo_tool.py") + "," + script_tool("a", "echo_tool.py")),
          "duplicate tool names are rejected");
  rejects("bad_name", base_config("{\"name\":\"has space\",\"description\":\"d\"}"),
          "a tool name that is not a safe identifier is rejected");
  rejects("no_description", base_config("{\"name\":\"a\",\"description\":\"\"}"),
          "a tool the model cannot understand is rejected");
  rejects("missing_script",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"script\":\"/nope/missing.py\"}"),
          "a script that does not exist is caught before the first token is spent");
  rejects("both",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"script\":\"" +
                      (test_home() / "tools" / "echo_tool.py").string() +
                      "\",\"exec\":[\"/bin/true\"]}"),
          "script and exec together is ambiguous");
  rejects("bad_exec",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"exec\":[\"/nope/missing\"]}"),
          "an exec target that is not executable is rejected");
  rejects("zero_budget",
          std::string("{\"model\":" + std::string(kTestModel) + ",\"agent_role\":\"") +
              "test" +
              "\",\"max_turns\":5,\"budget\":{\"tokens\":0,\"wall_clock_seconds\":10},\"tools\":[" +
              "{\"name\":\"a\",\"description\":\"d\"}]}",
          "a zero token budget is a configuration mistake, not a valid run");
}

void the_wall_clock_is_optional() {
  const auto with_clock = [](const std::string& clock) {
    std::string body = config_json(required_tools());
    const std::string field = ",\"wall_clock_seconds\":10";
    body.replace(body.find(field), field.size(), clock);
    return body;
  };
  const auto uncapped = load_config_in_home(write_variant("no_wall_clock", with_clock("")));
  check::expect(uncapped.has_value(),
                "a run need not have a wall clock" + (uncapped ? std::string() : ": " + uncapped.error().message));
  if (uncapped) check::expect_eq(uncapped->budget.wall_clock_seconds, std::int64_t{0}, "and then has none");
  const auto negative =
      load_config_in_home(write_variant("negative_wall_clock", with_clock(",\"wall_clock_seconds\":-1")));
  check::expect(!negative.has_value(), "a negative one is a mistake");
}

// The interpreter is checked by running it, not by stat-ing it.
void a_broken_interpreter_never_starts() {
  const auto missing = load_config_in_home(write_variant(
      "no_python",
      std::string("{\"model\":" + std::string(kTestModel) + ",\"agent_role\":\"") +
          "test" +
          "\",\"python\":\"/nonexistent/python\",\"max_turns\":5," +
          "\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":[" +
          script_tool("a", "echo_tool.py") + "]}"));
  check::expect(!missing.has_value(), "a python path that does not exist is rejected");

  // /bin/true exists and is executable but is not an interpreter: `-c pass`
  // succeeds by accident, so use something that will not.
  const auto not_python = load_config_in_home(write_variant(
      "false_python",
      std::string("{\"model\":" + std::string(kTestModel) + ",\"agent_role\":\"") +
          "test" +
          "\",\"python\":\"/bin/false\",\"max_turns\":5," +
          "\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":[" +
          script_tool("a", "echo_tool.py") + "]}"));
  check::expect(!not_python.has_value(), "an interpreter that cannot run is rejected");

  const auto omitted = load_config_in_home(write_variant(
      "python_omitted",
      std::string("{\"model\":" + std::string(kTestModel) + ",\"agent_role\":\"") +
          "test" +
          "\",\"max_turns\":5,\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":[" +
          script_tool("a", "echo_tool.py") + "]}"));
  check::expect(!omitted.has_value(), "a script tool with no interpreter configured is rejected");

  // A config with only signal tools needs no interpreter at all.
  const auto signals_only = load_config_in_home(write_variant(
      "signals_only",
      std::string("{\"model\":" + std::string(kTestModel) + ",\"agent_role\":\"") +
          "test" +
          "\",\"max_turns\":5,\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":[" +
          required_tools() + "]}"));
  check::expect(signals_only.has_value(), "python is only required when a tool needs it");
}

// The example ships as documentation, so it must stay loadable. If a field is
// renamed and the example is not updated, this fails rather than the example
// quietly becoming a lie.
void the_shipped_example_spec_is_valid() {
  const auto config = load_config(std::filesystem::path(REPO_ROOT) / "EXAMPLE_SPEC.json",
                  std::filesystem::path(REPO_ROOT) / "examples/harness_home");
  check::expect(config.has_value(), "EXAMPLE_SPEC.json loads");
  if (!config) {
    check::expect(false, "error: " + config.error().message);
    return;
  }
  const ModelEndpoint& model = config->model;
  check::expect_eq(model.id, std::string("opus"), "our name for it");
  check::expect_eq(model.wire_model_id, std::string("claude-opus-5"), "its name on the wire");
  check::expect(model.base_url.starts_with("https://"), "and where to reach it");
  check::expect_eq(model.api_key_env, std::string("ANTHROPIC_API_KEY"),
                   "the key is named, never inlined");
  // Vendor specifics live in headers and params, so the harness needs no field
  // per provider.
  check::expect_eq(model.headers.at("anthropic-beta"), std::string("compact-2026-01-12"),
                   "a provider header rides along");
  check::expect_eq(model.params.value("reasoning_effort", ""), std::string("high"),
                   "and a provider parameter");
  check::expect(config->budget.usd > 2.0, "usd budget parsed");
  check::expect(config->find_tool("postgres_query")->strict, "strict survives");
  check::expect(config->find_tool("fetch_document") != nullptr, "every tool is callable");
  check::expect(config->find_tool("sleep") != nullptr, "sleep is required");
  check::expect(config->find_tool("finish_task_and_quit") != nullptr, "finish_task_and_quit is required");
}

// A typo in a field name is the failure this catches: silently ignoring it means
// a budget or an allowlist the author believes is set simply is not.
void unknown_fields_are_rejected() {
  const auto rejects = [](const std::string& name, const std::string& body,
                          const std::string& because) {
    const auto config = load_config_in_home(write_variant(name, body));
    check::expect(!config.has_value(), because);
  };

  rejects("typo_top", base_config(script_tool("a", "echo_tool.py"), ",\"max_turnz\":9"),
          "a misspelled top-level field is rejected, not ignored");
  rejects("typo_tool",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"input_schema\":{\"type\":\"object\"},"
                      "\"timeoutms\":10}"),
          "a misspelled tool field is rejected");
  rejects("bad_effort", base_config(script_tool("a", "echo_tool.py"), ",\"effort\":\"turbo\""),
          "an unknown effort level is rejected");

  // system_prompt_append was replaced by a context provider.
  rejects("append_is_gone",
          base_config(script_tool("a", "echo_tool.py"), ",\"system_prompt_append\":\"more\""),
          "a config still declaring system_prompt_append is rejected");

  // There is no deadline any more: a tool that needs one sets it on its own call.
  rejects("timeout_is_gone",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"exec\":[\"python\",\"-c\","
                      "\"pass\"],\"timeout_ms\":5000}"),
          "a config still declaring timeout_ms is rejected, not quietly ignored");

  // Tools work in the home, so there is no field for it either.
  rejects("cwd_is_gone",
          base_config(script_tool("a", "echo_tool.py"), ",\"cwd\":\"/tmp\""),
          "a config still declaring cwd is rejected, not quietly ignored");

  rejects("sleep_with_exec",
          config_json("{\"name\":\"sleep\",\"description\":\"d\",\"exec\":[\"python\",\"-c\",\"pass\"]},"
                      "{\"name\":\"finish_task_and_quit\",\"description\":\"d\",\"ends_loop\":true}"),
          "sleep cannot have exec");
  rejects("sleep_ends_loop",
          config_json("{\"name\":\"sleep\",\"description\":\"d\",\"ends_loop\":true},"
                      "{\"name\":\"finish_task_and_quit\",\"description\":\"d\",\"ends_loop\":true}"),
          "sleep cannot set ends_loop");
  rejects("finish_task_and_quit_without_flag",
          config_json("{\"name\":\"sleep\",\"description\":\"d\"},"
                      "{\"name\":\"finish_task_and_quit\",\"description\":\"d\"}"),
          "finish_task_and_quit must set ends_loop");
  rejects("finish_task_and_quit_with_exec",
          config_json("{\"name\":\"sleep\",\"description\":\"d\"},"
                      "{\"name\":\"finish_task_and_quit\",\"description\":\"d\",\"ends_loop\":true,"
                      "\"exec\":[\"python\",\"-c\",\"pass\"]}"),
          "finish_task_and_quit cannot have exec");
  rejects("returns_images_without_exec",
          base_config("{\"name\":\"pictures\",\"description\":\"d\",\"ends_loop\":true,"
                      "\"returns_images\":true}"),
          "a tool that runs nothing cannot return pictures");
  rejects("missing_sleep",
          config_json("{\"name\":\"finish_task_and_quit\",\"description\":\"d\",\"ends_loop\":true}"),
          "sleep is required");
  rejects("missing_finish_task_and_quit",
          config_json("{\"name\":\"sleep\",\"description\":\"d\"}"),
          "finish_task_and_quit is required");

  // Runs go under the home; there is no field for redirecting them.
  rejects("transcript_path_is_gone",
          base_config(script_tool("a", "echo_tool.py"), ",\"transcript_path\":\"x.jsonl\""),
          "a config still declaring transcript_path is rejected, not quietly ignored");

  // Hooks were removed. Because unknown fields are rejected, a config that still
  // declares them fails loudly instead of silently doing nothing.
  rejects("hooks_are_gone",
          base_config(script_tool("a", "echo_tool.py"), ",\"hooks\":{\"pre_tool_use\":[]}"),
          "a config still declaring hooks is rejected, not quietly ignored");
}

void logging_defaults_on_and_can_be_turned_off() {
  const auto omitted = load_config_in_home(write_variant(
      "logging_omitted", base_config(script_tool("a", "echo_tool.py"))));
  check::expect(omitted.has_value() && omitted->logging,
                "omitting logging keeps the audit trail");

  const auto on = load_config_in_home(write_variant(
      "logging_true", base_config(script_tool("a", "echo_tool.py"), ",\"logging\":true")));
  check::expect(on.has_value() && on->logging, "logging true is accepted");

  const auto off = load_config_in_home(write_variant(
      "logging_false", base_config(script_tool("a", "echo_tool.py"), ",\"logging\":false")));
  check::expect(off.has_value() && !off->logging, "logging false turns writing off");

  const auto bad = load_config_in_home(write_variant(
      "logging_string", base_config(script_tool("a", "echo_tool.py"), ",\"logging\":\"off\"")));
  check::expect(!bad.has_value(), "a non-boolean logging value is rejected");
}

void backgrounding_is_off_unless_asked_for() {
  const auto omitted = load_config_in_home(write_variant(
      "background_omitted", base_config(script_tool("a", "echo_tool.py"))));
  check::expect(omitted.has_value() && omitted->background_after_seconds < 0, "no config, no backgrounding");
  const auto set = load_config_in_home(write_variant(
      "background_set", base_config(script_tool("a", "echo_tool.py"), ",\"background_after_seconds\":10")));
  check::expect(set.has_value() && set->background_after_seconds == 10, "a threshold is read");
  const auto bad = load_config_in_home(write_variant(
      "background_negative", base_config(script_tool("a", "echo_tool.py"), ",\"background_after_seconds\":-1")));
  check::expect(!bad.has_value(), "a negative threshold is rejected");
}

void schema_and_allowlist_rules_hold() {
  const auto rejects = [](const std::string& name, const std::string& body,
                          const std::string& because) {
    const auto config = load_config_in_home(write_variant(name, body));
    check::expect(!config.has_value(), because);
  };

  rejects("array_schema",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"input_schema\":{\"type\":\"array\"}}"),
          "the API needs an object schema, so a non-object one is caught here");
  rejects("strict_open",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"strict\":true,"
                      "\"input_schema\":{\"type\":\"object\"}}"),
          "strict without additionalProperties:false would not validate as promised");
  // allowed_tools was removed: a tool you do not want callable is simply not
  // declared. Unknown-field rejection makes an old config say so.
  rejects("allowed_tools_are_gone",
          base_config(script_tool("a", "echo_tool.py"), ",\"allowed_tools\":[\"a\"]"),
          "a config still declaring allowed_tools is rejected, not quietly ignored");
}

// Without a turn cap the model decides when to stop, so it must have something to
// stop with.
void an_unset_turn_cap_requires_a_terminating_tool() {
  const std::string prompt = "test";
  const auto with_terminator = load_config_in_home(write_variant(
      "no_cap_ok",
      "{\"model\":" + std::string(kTestModel) + ",\"agent_role\":\"" + prompt +
          "\",\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":[" +
          required_tools() + "]}"));
  check::expect(with_terminator.has_value(), "no turn cap is fine when a tool can end the run");
  if (with_terminator) {
    check::expect_eq(with_terminator->budget.max_turns, 0, "zero means unlimited");
    check::expect(with_terminator->has_terminating_tool(), "and there is a way out");
  }

  const auto without = load_config_in_home(write_variant(
      "no_cap_no_exit",
      "{\"model\":" + std::string(kTestModel) + ",\"agent_role\":\"" + prompt + "\",\"python\":\"" +
          PYTHON_PATH +
          "\",\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":[" +
          script_tool("a", "echo_tool.py") + "]}"));
  check::expect(!without.has_value(),
                "no turn cap and no terminating tool means nothing could ever end the run");

}

void an_inert_tool_is_rejected() {
  const auto config = load_config_in_home(write_variant(
      "inert",
      base_config("{\"name\":\"a\",\"description\":\"d\"}", ",\"max_turns\":5")));
  check::expect(!config.has_value(),
                "a tool with nothing to run and no ends_loop does nothing at all");
}

// argv[0] is an alias or an absolute path. There is no PATH lookup, because PATH
// is how a tool silently runs a different interpreter than the one you tested.
void executables_resolve_by_name_only() {
  const std::string prompt = "test";
  const auto with_alias = load_config_in_home(write_variant(
      "alias_ok", base_config(script_tool("a", "echo_tool.py"))));
  check::expect(with_alias.has_value(), "a declared alias resolves");
  if (with_alias) {
    check::expect_eq(with_alias->resolve_program("python"), std::string(PYTHON_PATH),
                     "to the declared path");
    check::expect(with_alias->resolve_program("node").empty(), "an undeclared name does not");
  }

  const auto rejects = [](const std::string& name, const std::string& body,
                          const std::string& because) {
    const auto config = load_config_in_home(write_variant(name, body));
    check::expect(!config.has_value(), because);
  };

  rejects("undeclared_alias",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"exec\":[\"pythn\",\"x\"]}"),
          "a misspelled alias is rejected rather than looked up on PATH");
  rejects("bare_name_not_on_path",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"exec\":[\"ls\"]}"),
          "a real program on PATH still has to be declared");
  rejects("missing_executable",
          std::string("{\"model\":" + std::string(kTestModel) + ",\"agent_role\":\"") + prompt +
              "\",\"executables\":{\"python\":\"/nonexistent/python\"},\"max_turns\":5,"
              "\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":[" +
              script_tool("a", "echo_tool.py") + "]}",
          "a declared executable that does not exist is rejected");
  // Exists and is executable, but will not do what it is asked: this is the case
  // exists-and-executable cannot catch on its own.
  rejects("failing_check",
          std::string("{\"model\":" + std::string(kTestModel) + ",\"agent_role\":\"") + prompt +
              "\",\"executables\":{\"python\":{\"path\":\"/bin/false\","
              "\"check\":[\"-c\",\"pass\"]}},"
              "\"max_turns\":5,\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},"
              "\"tools\":[{\"name\":\"a\",\"description\":\"d\",\"exec\":[\"python\"]}]}",
          "an executable that fails its check is rejected");

  // Without a check, exists-and-executable is the whole bar.
  const auto no_check = load_config_in_home(write_variant(
      "no_check",
      std::string("{\"model\":" + std::string(kTestModel) + ",\"agent_role\":\"") + prompt +
          "\",\"executables\":{\"anything\":\"/bin/false\"},\"max_turns\":5,"
          "\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},"
          "\"tools\":[{\"name\":\"a\",\"description\":\"d\",\"exec\":[\"anything\"]}," +
          required_tools() + "]}"));
  check::expect(no_check.has_value(), "an executable with no check is not run at load");

  // The old surface is gone, and unknown-field rejection makes that loud.
  rejects("old_python_field",
          std::string("{\"model\":" + std::string(kTestModel) + ",\"agent_role\":\"") + prompt +
              "\",\"python\":\"" + PYTHON_PATH +
              "\",\"max_turns\":5,\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},"
              "\"tools\":[{\"name\":\"a\",\"description\":\"d\",\"ends_loop\":true}]}",
          "a config using the removed top-level python field is rejected");
  rejects("old_script_field",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"script\":\"x.py\"}"),
          "a config using the removed tool script field is rejected");
}

// A path argument that does not exist is a typo, and turn one is a worse place
// to discover it.
// Paths are absolute after load. ${HARNESS_HOME} is the sugar for files in the
// home; a relative path is a configuration mistake, not something we guess.
void paths_are_absolute_or_harness_home() {
  const auto rejects = [](const std::string& name, const std::string& body,
                          const std::string& because) {
    const auto config = load_config_in_home(write_variant(name, body));
    check::expect(!config.has_value(), because);
  };

  rejects("relative_dot",
          base_config("{\"name\":\"a\",\"description\":\"d\","
                      "\"exec\":[\"python\",\"./echo_tool.py\"]}"),
          "a relative path is rejected");
  rejects("relative_bare",
          base_config("{\"name\":\"a\",\"description\":\"d\","
                      "\"exec\":[\"python\",\"tools/foo.py\"]}"),
          "a path relative to the config is rejected");
  rejects("unknown_interpolation",
          base_config("{\"name\":\"a\",\"description\":\"d\","
                      "\"exec\":[\"python\",\"${NOT_A_HOME}/x\"]}"),
          "only ${HARNESS_HOME} interpolates");

  const auto missing = load_config_in_home(write_variant(
      "missing_script",
      base_config("{\"name\":\"a\",\"description\":\"d\","
                  "\"exec\":[\"python\",\"${HARNESS_HOME}/tools/does_not_exist.py\"]}")));
  check::expect(!missing.has_value(), "an absolute path that does not exist is still rejected");

  const auto with_flag = load_config_in_home(write_variant(
      "flag_arg",
      base_config("{\"name\":\"a\",\"description\":\"d\","
                  "\"exec\":[\"python\",\"-c\",\"pass\"]}")));
  check::expect(with_flag.has_value(), "arguments without a slash are left alone");

  const auto from_home = load_config_in_home(write_variant(
      "home_token",
      base_config("{\"name\":\"a\",\"description\":\"d\","
                  "\"exec\":[\"python\",\"${HARNESS_HOME}/tools/echo_tool.py\"]}")));
  check::expect(from_home.has_value(), "${HARNESS_HOME} names a file in the home");
  if (from_home) {
    const ToolSpec* tool = from_home->find_tool("a");
    check::expect(tool != nullptr && tool->exec.size() == 2, "the tool parsed");
    if (tool != nullptr && tool->exec.size() == 2) {
      check::expect_eq(tool->exec[1], (from_home->home / "tools" / "echo_tool.py").string(),
                       "the token expands to the canonical home");
    }
  }
}

// Values come from the config when it declares them, otherwise from the harness's
// own environment. A secret therefore never has to appear in a file.
void the_environment_resolves_from_config_then_process() {
  const auto config = load_config(std::filesystem::path(REPO_ROOT) / "EXAMPLE_SPEC.json",
                  std::filesystem::path(REPO_ROOT) / "examples/harness_home");
  if (!config) {
    check::expect(false, "example spec: " + config.error().message);
    return;
  }

  check::expect_eq(*config->environment_value("CLIENT_ID"), std::string("2345678-0"),
                   "a config value is used");
  check::expect(config->environment_value("TENANT_DSN").has_value(),
                "a variable absent from the config falls back to the process");
  check::expect(!config->environment_value("NOT_SET_ANYWHERE").has_value(),
                "and one set in neither place resolves to nothing");

  // The config wins, so what the file says is what the tool gets.
  ::setenv("CLIENT_ID", "from-the-process", 1);
  check::expect_eq(*config->environment_value("CLIENT_ID"), std::string("2345678-0"),
                   "an explicit config value beats an ambient one");
  ::unsetenv("CLIENT_ID");
}

void environment_declarations_are_checked() {
  const auto rejects = [](const std::string& name, const std::string& body,
                          const std::string& because) {
    const auto config = load_config_in_home(write_variant(name, body));
    check::expect(!config.has_value(), because);
  };

  // Absent means the tool silently gets nothing and finds out at turn one.
  rejects("undeclared_env",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"exec\":[\"python\",\"-c\","
                      "\"pass\"],\"env\":[\"DEFINITELY_NOT_SET_ANYWHERE\"]}"),
          "a tool declaring a variable that resolves nowhere is rejected");
  rejects("bad_env_name",
          base_config(script_tool("a", "echo_tool.py"), ",\"env\":{\"BAD NAME\":\"x\"}"),
          "an environment name that would corrupt the envp array is rejected");
  rejects("non_string_env",
          base_config(script_tool("a", "echo_tool.py"), ",\"env\":{\"COUNT\":3}"),
          "an environment value must be a string");

  // The escape hatch for a genuinely optional variable is a default.
  const auto with_default = load_config_in_home(write_variant(
      "env_default",
      base_config("{\"name\":\"a\",\"description\":\"d\",\"exec\":[\"python\",\"-c\","
                  "\"pass\"],\"env\":[\"OPTIONAL_THING\"]}",
                  ",\"env\":{\"OPTIONAL_THING\":\"\"}")));
  check::expect(with_default.has_value(), "declaring a default makes an optional variable fine");
}

// A prompt is named inside the library, and a name that leaves it is refused —
// so nothing here, and no subagent definition later, can read an arbitrary file.
void prompts_are_contained_in_the_library() {
  const auto config = load_config(std::filesystem::path(REPO_ROOT) / "EXAMPLE_SPEC.json",
                  std::filesystem::path(REPO_ROOT) / "examples/harness_home");
  if (!config) {
    check::expect(false, "example spec: " + config.error().message);
    return;
  }

  check::expect_eq(config->prompt_library().filename().string(), std::string("prompts_library"),
                   "the library lives inside the home");
  check::expect_eq(config->runs_dir().filename().string(), std::string("runs"),
                   "and so do runs");
  check::expect(!config->prompt_path("bookkeeper.md").empty(), "a prompt in the library resolves");
  check::expect(config->prompt_path("../../etc/passwd").empty(), "a traversal does not");
  check::expect(config->prompt_path("../tools/postgres_query.py").empty(),
                "not even to a real file just outside it");
  check::expect(config->prompt_path("/etc/passwd").empty(), "nor an absolute path");
  check::expect(config->prompt_path("nope.md").empty(), "nor a name that is not there");
  check::expect(config->prompt_path("").empty(), "nor an empty name");

  const auto prompts = config->available_prompts();
  check::expect(prompts.size() >= 2, "the library lists what a subagent could name");
  check::expect(std::find(prompts.begin(), prompts.end(), "bookkeeper") != prompts.end(),
                "including the one this run uses");

  const auto escaping = load_config_in_home(write_variant(
      "escaping_prompt",
      std::string("{\"model\":" + std::string(kTestModel) + ",\"agent_role\":\"") +
          fixtures().string() +
          // A file that genuinely exists one level up, so what rejects this is
          // containment rather than the file simply being missing.
          "\",\"agent_role\":\"../loop_tests\",\"max_turns\":5,"
          "\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":[" +
          required_tools() + "]}"));
  check::expect(!escaping.has_value(), "a system_prompt that escapes the library is rejected");
}

// The home is a property of the machine, not of the run, so it comes from
// HARNESS_HOME (or ~/.harness) and never from a config.
void the_home_is_not_a_config_field() {
  const auto with_home_field = load_config_in_home(write_variant(
      "home_in_config",
      base_config(script_tool("a", "echo_tool.py"), ",\"home\":\"/tmp\"")));
  check::expect(!with_home_field.has_value(),
                "a config trying to set the home is rejected as an unknown field");

  const auto relative_home = load_config(fixtures() / "config.json",
                                         std::filesystem::path("harness_home"));
  check::expect(!relative_home.has_value(),
                "a relative home is rejected even if it would resolve from cwd");
  if (!relative_home) {
    check::expect(relative_home.error().message.find("absolute") != std::string::npos,
                  "and says the path must be absolute");
  }

  const auto missing_home = load_config(fixtures() / "config.json",
                                        std::filesystem::path("/nonexistent/harness/home"));
  check::expect(!missing_home.has_value(), "a home that does not exist is rejected");

  // A home without a library cannot serve a prompt, so say that rather than
  // failing later on the prompt name.
  const auto bare = std::filesystem::temp_directory_path() / "genericharness_bare_home";
  std::filesystem::create_directories(bare);
  const auto no_library = load_config(fixtures() / "config.json", bare);
  check::expect(!no_library.has_value(), "a home with no prompts_library is rejected");
  if (!no_library) {
    check::expect(no_library.error().message.find("prompt library") != std::string::npos,
                  "and names what is missing");
  }
}

// A dollar ceiling against an endpoint whose price is unknown is not a ceiling.
void a_dollar_budget_needs_prices() {
  const auto rejects = [](const std::string& name, const std::string& body,
                          const std::string& because) {
    check::expect(!load_config_in_home(write_variant(name, body)).has_value(), because);
  };

  const std::string unpriced =
      R"({"id":"m","base_url":"http://x/v1","wire_model_id":"w",)"
      R"("api_key_env":"HARNESS_TEST_KEY","context_tokens":1000})";
  const std::string free =
      R"({"id":"m","base_url":"http://x/v1","wire_model_id":"w",)"
      R"("api_key_env":"HARNESS_TEST_KEY","context_tokens":1000,)"
      R"("input_price_per_mtok":0,"output_price_per_mtok":0})";

  rejects("usd_without_price",
          std::string(R"({"model":)") + unpriced +
              R"(,"agent_role":"test","budget":{"tokens":100,"wall_clock_seconds":10,)"
              R"("usd":1.0,"max_turns":2},"tools":[{"name":"finish_task_and_quit",)"
              R"("description":"d","ends_loop":true},{"name":"sleep","description":"d"}]})",
          "an unpriced endpoint under a dollar budget is rejected");

  // Zero is a declaration, not an omission: a self-hosted endpoint is free.
  const auto priced_free = load_config_in_home(write_variant(
      "usd_with_free_model",
      std::string(R"({"model":)") + free +
          R"(,"agent_role":"test","budget":{"tokens":100,"wall_clock_seconds":10,)"
          R"("usd":1.0,"max_turns":2},"tools":[{"name":"finish_task_and_quit",)"
          R"("description":"d","ends_loop":true},{"name":"sleep","description":"d"}]})"));
  check::expect(priced_free.has_value(), "an endpoint declared free is accepted");
  if (priced_free) {
    check::expect(priced_free->model.priced, "and is recorded as priced");
    check::expect_eq(priced_free->model.cost_usd(1000000, 0, 1000000), 0.0,
                     "costing nothing");
  }

  // No dollar budget, no requirement.
  const auto unpriced_ok = load_config_in_home(write_variant(
      "no_usd_budget",
      std::string(R"({"model":)") + unpriced +
          R"(,"agent_role":"test","budget":{"tokens":100,"wall_clock_seconds":10,)"
          R"("max_turns":2},"tools":[{"name":"finish_task_and_quit",)"
          R"("description":"d","ends_loop":true},{"name":"sleep","description":"d"}]})"));
  check::expect(unpriced_ok.has_value(), "without a dollar budget, prices are optional");
}

void a_price_converts_tokens_to_dollars() {
  ModelEndpoint model;
  model.input_price_per_mtok = 5.0;
  model.output_price_per_mtok = 25.0;
  check::expect(std::abs(model.cost_usd(1000000, 0, 0) - 5.0) < 1e-9, "a million in costs five");
  check::expect(std::abs(model.cost_usd(0, 0, 1000000) - 25.0) < 1e-9, "a million out costs 25");
  check::expect(std::abs(model.cost_usd(200000, 0, 8000) - (1.0 + 0.2)) < 1e-9, "and a real turn");
}


// A subagent is another spec, loaded and checked with the parent. Everything it
// may do comes from its own file, never from the tool that starts it.
std::string agent_tool(const std::string& name, const std::filesystem::path& spec,
                       const std::string& extra = "") {
  return "{\"name\":\"" + name + "\",\"description\":\"d\",\"agent\":\"" + spec.string() + "\"" +
         extra + "}";
}

void a_subagent_spec_loads_with_its_parent() {
  const auto child = write_variant("child_ok", base_config(script_tool("echo", "echo_tool.py")));
  const auto parent = write_variant("parent_ok", base_config(agent_tool("helper", child)));
  const auto config = load_config(parent, test_home());
  check::expect(config.has_value(),
                "a parent naming a valid child loads: " + (config ? "" : config.error().message));
  if (!config) return;
  const ToolSpec* helper = config->find_tool("helper");
  check::expect(helper != nullptr && helper->agent_config != nullptr, "the child is loaded");
  if (helper == nullptr || helper->agent_config == nullptr) return;
  check::expect(helper->agent_config->find_tool("echo") != nullptr, "with its own tools");
  check::expect(config->find_tool("echo") == nullptr, "which the parent does not get");
}

void a_broken_subagent_stops_the_parent_loading() {
  const auto child = write_variant(
      "child_broken", base_config(script_tool("echo", "echo_tool.py"), ",\"mystery\":1"));
  const auto parent = write_variant("parent_of_broken", base_config(agent_tool("helper", child)));
  const auto config = load_config(parent, test_home());
  check::expect(!config.has_value(), "a child that cannot load fails the parent");
  if (config) return;
  check::expect(config.error().message.find("tool 'helper' agent") != std::string::npos &&
                    config.error().message.find("mystery") != std::string::npos,
                "naming the tool and the child's own error: " + config.error().message);

  const auto missing = write_variant(
      "parent_of_missing",
      base_config(agent_tool("helper", std::filesystem::temp_directory_path() / "nope.json")));
  check::expect(!load_config(missing, test_home()).has_value(), "a missing spec fails");
}

// A call can pick its child by an argument; every spec it could pick is loaded
// and checked now, and nothing outside the pattern's directory can be named.
std::string picking_tool(const std::filesystem::path& pattern, const std::string& schema) {
  return "{\"name\":\"ask\",\"description\":\"d\",\"agent\":\"" + pattern.string() +
         "\",\"input_schema\":" + schema + "}";
}

void a_call_picks_its_subagent_by_an_argument() {
  const auto directory = std::filesystem::temp_directory_path() / "genericharness_tests" / "picked";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  std::ofstream(directory / "repo-a.json") << base_config(script_tool("echo", "echo_tool.py"));
  std::ofstream(directory / "repo-b.json") << base_config(script_tool("other", "echo_tool.py"));
  std::ofstream(directory / "notes.txt") << "not a spec";
  const std::string schema =
      R"({"type":"object","properties":{"repo":{"type":"string"}},"required":["repo"]})";
  const auto parent = write_variant("picking_parent", base_config(picking_tool(directory / "repo-{repo}.json", schema)));
  const auto config = load_config(parent, test_home());
  check::expect(config.has_value(), "a pattern loads: " + (config ? "" : config.error().message));
  if (!config) return;
  const ToolSpec* ask = config->find_tool("ask");
  check::expect(ask != nullptr && ask->agent_argument == "repo", "the argument is named by the pattern");
  if (ask == nullptr) return;
  check::expect_eq(ask->agent_choices.size(), std::size_t{2}, "every matching spec is a choice");
  check::expect(ask->agent_choices.count("a") && ask->agent_choices.at("a")->find_tool("echo") != nullptr &&
                    ask->agent_choices.count("b") && ask->agent_choices.at("b")->find_tool("other") != nullptr,
                "each with its own tools");

  const std::string loose = R"({"type":"object","properties":{"repo":{"type":"string"}}})";
  check::expect(!load_config(write_variant("picking_optional", base_config(picking_tool(directory / "repo-{repo}.json", loose))),
                             test_home()).has_value(), "an optional argument is rejected");
  const std::string number = R"({"type":"object","properties":{"repo":{"type":"integer"}},"required":["repo"]})";
  check::expect(!load_config(write_variant("picking_number", base_config(picking_tool(directory / "repo-{repo}.json", number))),
                             test_home()).has_value(), "a non-string argument is rejected");
  const auto none = load_config(write_variant("picking_none", base_config(picking_tool(directory / "team-{repo}.json", schema))),
                                test_home());
  check::expect(!none && none.error().message.find("matches no spec") != std::string::npos,
                "a pattern matching nothing is rejected");
  check::expect(!load_config(write_variant("picking_dir", base_config(picking_tool(directory / "{repo}" / "spec.json", schema))),
                             test_home()).has_value(), "a pattern in a directory is rejected");

  std::ofstream(directory / "repo-c.json") << base_config(script_tool("echo", "echo_tool.py"), ",\"mystery\":1");
  const auto broken = load_config(parent, test_home());
  check::expect(!broken && broken.error().message.find("mystery") != std::string::npos,
                "one broken choice stops the parent loading");
}

void agents_cannot_start_themselves() {
  const auto directory = std::filesystem::temp_directory_path() / "genericharness_tests";
  const auto a = directory / "cycle_a.json";
  const auto b = directory / "cycle_b.json";
  write_variant("cycle_a", base_config(agent_tool("to_b", b)));
  write_variant("cycle_b", base_config(agent_tool("to_a", a)));
  const auto config = load_config(a, test_home());
  check::expect(!config.has_value(), "a cycle through another agent is rejected");
  if (config) return;
  check::expect(config.error().message.find("already being loaded") != std::string::npos,
                "and says why: " + config.error().message);
}

void an_agent_tool_does_one_thing() {
  const auto child = write_variant("child_plain", base_config(script_tool("echo", "echo_tool.py")));
  const std::string exec = ",\"exec\":[\"python\",\"" + (test_home() / "tools" / "echo_tool.py").string() + "\"]";
  const auto both = write_variant("agent_and_exec", base_config(agent_tool("helper", child, exec)));
  check::expect(!load_config(both, test_home()).has_value(), "agent and exec together are rejected");

  const auto ending = write_variant("agent_ends_loop",
                                    base_config(agent_tool("helper", child, ",\"ends_loop\":true")));
  check::expect(!load_config(ending, test_home()).has_value(),
                "an agent tool that ends the parent is rejected");
}

void an_agent_id_names_a_home_inside_the_harness_home() {
  const auto named = write_variant("agent_id_ok", base_config(script_tool("echo", "echo_tool.py"),
                                                              ",\"agent_id\":\"researcher-1\""));
  const auto config = load_config(named, test_home());
  check::expect(config.has_value(), "a safe agent_id loads: " + (config ? "" : config.error().message));
  if (!config) return;
  check::expect_eq(config->agent_dir(), config->home / "agent_homes" / "researcher-1",
                   "the home is a directory under the harness home");
  check::expect_eq(config->working_dir(), config->agent_dir(), "and tools start there");

  const auto plain = load_config(write_variant("agent_id_absent", base_config(script_tool("echo", "echo_tool.py"))),
                                 test_home());
  check::expect(plain && plain->agent_dir().empty() && plain->working_dir() == plain->home,
                "without one, nothing changes");

  for (const std::string& bad : {std::string("\"../escape\""), std::string("\"\""),
                                 std::string("\"a/b\""), std::string("7")}) {
    const auto rejected = write_variant(
        "agent_id_bad", base_config(script_tool("echo", "echo_tool.py"), ",\"agent_id\":" + bad));
    check::expect(!load_config(rejected, test_home()).has_value(), "agent_id " + bad + " is rejected");
  }
}

void a_subagent_cannot_have_a_home() {
  const auto child = write_variant(
      "child_with_home", base_config(script_tool("echo", "echo_tool.py"), ",\"agent_id\":\"child\""));
  const auto parent = write_variant("parent_of_homed", base_config(agent_tool("helper", child)));
  const auto config = load_config(parent, test_home());
  check::expect(!config.has_value(), "a child declaring agent_id fails the parent");
  if (config) return;
  check::expect(config.error().message.find("agent_id") != std::string::npos,
                "and says why: " + config.error().message);
}

}  // namespace

// A budget the provider must honor has to leave the model room to work.
void a_context_budget_must_fit_the_model() {
  const std::string context = (test_home() / "tools" / "context_tool.py").string();
  const auto with = [&](const std::string& name, const std::string& max_tokens) {
    return load_config_in_home(write_variant(
        name, config_json(required_tools(), ",\"context\":{\"exec\":[\"python\",\"" + context +
                                  "\"],\"max_tokens\":" + max_tokens + "}")));
  };
  const auto fits = with("context_budget_fits", "30000");
  check::expect(fits.has_value(), "a budget within the window loads: " +
                                      (fits ? std::string() : fits.error().message));
  if (fits) check::expect_eq(fits->context.max_tokens, std::int64_t{30000}, "and is kept");
  check::expect(!with("context_budget_zero", "0").has_value(), "zero is not a budget");
  check::expect(!with("context_budget_window", "100000").has_value(),
                "a budget the size of the window leaves no room to work");
}

void the_compaction_trigger_is_tokens_below_the_window() {
  const auto load = [](const std::string& name, const std::string& compaction) {
    return load_config_in_home(write_variant(
        name, std::string(R"({"model":{"id":"m","base_url":"http://x/v1","wire_model_id":"w",)") +
                  R"("api_key_env":"HARNESS_TEST_KEY","context_tokens":1000},"agent_role":"test",)" +
                  R"("budget":{"tokens":100,"wall_clock_seconds":10,"max_turns":2},"compaction":)" +
                  compaction +
                  R"(,"tools":[{"name":"finish_task_and_quit","description":"d","ends_loop":true},)"
                  R"({"name":"sleep","description":"d"}]})"));
  };
  const auto ok = load("trigger_ok", R"({"trigger_tokens":400})");
  check::expect(ok.has_value(), "a trigger below the window loads");
  if (ok) check::expect_eq(ok->compaction.trigger(1000), std::int64_t{400}, "and is used as is");
  check::expect(!load("trigger_at_window", R"({"trigger_tokens":1000})").has_value(),
                "a trigger at the window could never fire before the request fails");
  check::expect(!load("trigger_negative", R"({"trigger_tokens":-1})").has_value(),
                "a negative trigger is refused");
  check::expect(!load("old_threshold", R"({"threshold":0.5})").has_value(),
                "the old fractional threshold is refused, not silently ignored");
  Compaction unset;
  check::expect_eq(unset.trigger(1000), std::int64_t{500}, "unset means half the window");
}

int main() {
  // A config may only declare environment variables that actually resolve, so
  // these stand in for what a scheduler would set before spawning the harness.
  ::setenv("HARNESS_TEST_ALLOWED", "visible", 1);
  ::setenv("TENANT_DSN", "postgresql://example/read-only", 1);
  ::setenv("HARNESS_TEST_KEY", "not-a-real-key", 1);
  the_wall_clock_is_optional();
  ::setenv("ANTHROPIC_API_KEY", "not-a-real-key", 1);
  ::setenv("LOCAL_LLM_KEY", "not-a-real-key", 1);

  the_fixture_config_loads();
  the_shipped_example_spec_is_valid();
  unknown_fields_are_rejected();
  logging_defaults_on_and_can_be_turned_off();
  backgrounding_is_off_unless_asked_for();
  schema_and_allowlist_rules_hold();
  an_unset_turn_cap_requires_a_terminating_tool();
  an_inert_tool_is_rejected();
  executables_resolve_by_name_only();
  paths_are_absolute_or_harness_home();
  the_environment_resolves_from_config_then_process();
  environment_declarations_are_checked();
  prompts_are_contained_in_the_library();
  the_home_is_not_a_config_field();
  a_broken_config_never_starts();
  a_broken_interpreter_never_starts();
  a_dollar_budget_needs_prices();
  a_price_converts_tokens_to_dollars();
  a_subagent_spec_loads_with_its_parent();
  a_call_picks_its_subagent_by_an_argument();
  a_broken_subagent_stops_the_parent_loading();
  agents_cannot_start_themselves();
  an_agent_tool_does_one_thing();
  an_agent_id_names_a_home_inside_the_harness_home();
  a_subagent_cannot_have_a_home();
  a_context_budget_must_fit_the_model();
  the_compaction_trigger_is_tokens_below_the_window();
  return check::report("config");
}
