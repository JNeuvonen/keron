#include <harness/config.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>

#include <testing/check.h>

using namespace Harness;

namespace {

std::filesystem::path fixtures() { return std::filesystem::path(FIXTURE_DIR); }

// Writes a variant of the fixture config into a temp dir that still points at the
// fixture scripts, so each case changes exactly one thing.
std::filesystem::path write_variant(const std::string& name, const std::string& body) {
  const auto directory = std::filesystem::temp_directory_path() / "genericharness_tests";
  std::filesystem::create_directories(directory);
  const auto path = directory / (name + ".json");
  std::ofstream(path) << body;
  return path;
}

std::string base_config(const std::string& tools, const std::string& extra = "") {
  return std::string("{\"model\":\"m\",\"system_prompt_file\":\"") +
         (fixtures() / "system_prompt.md").string() + "\",\"python\":\"" +
         PYTHON_PATH + "\",\"max_turns\":5,\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10}" +
         extra + ",\"tools\":[" + tools + "]}";
}

std::string script_tool(const std::string& name, const std::string& script) {
  return "{\"name\":\"" + name + "\",\"description\":\"d\",\"script\":\"" +
         (fixtures() / script).string() + "\"}";
}

void the_fixture_config_loads() {
  const auto config = load_config(fixtures() / "config.json");
  check::expect(config.has_value(), "the fixture config is valid");
  if (!config) {
    check::expect(false, "error: " + config.error().message);
    return;
  }
  check::expect_eq(config->model, std::string("test-model"), "model");
  check::expect_eq(config->tools.size(), std::size_t{8}, "all tools parsed");
  check::expect(!config->system_prompt.empty(), "the prompt file was read, not just located");

  const ToolSpec* echo = config->find_tool("echo");
  check::expect(echo != nullptr, "tools are addressable by name");
  if (echo != nullptr) {
    check::expect(!echo->is_signal(), "a script tool is not a signal tool");
    check::expect(std::filesystem::path(echo->script).is_absolute(),
                  "script paths resolve against the config, not the working directory");
  }

  const ToolSpec* signal = config->find_tool("work_complete");
  check::expect(signal != nullptr, "the signal tool parsed");
  if (signal != nullptr) {
    check::expect(signal->is_signal(), "a tool with no script and no exec is a signal tool");
  }
  check::expect(config->find_tool("nope") == nullptr, "an unknown name is not invented");
}

// The whole point of preflight: a run that cannot work must not start.
void a_broken_config_never_starts() {
  const auto rejects = [](const std::string& name, const std::string& body,
                          const std::string& because) {
    const auto config = load_config(write_variant(name, body));
    check::expect(!config.has_value(), because);
  };

  rejects("no_model", "{\"system_prompt_file\":\"x\"}", "model is required");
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
                      (fixtures() / "echo_tool.py").string() +
                      "\",\"exec\":[\"/bin/true\"]}"),
          "script and exec together is ambiguous");
  rejects("bad_exec",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"exec\":[\"/nope/missing\"]}"),
          "an exec target that is not executable is rejected");
  rejects("zero_budget",
          std::string("{\"model\":\"m\",\"system_prompt_file\":\"") +
              (fixtures() / "system_prompt.md").string() +
              "\",\"max_turns\":5,\"budget\":{\"tokens\":0,\"wall_clock_seconds\":10},\"tools\":[" +
              "{\"name\":\"a\",\"description\":\"d\"}]}",
          "a zero token budget is a configuration mistake, not a valid run");
}

// The interpreter is checked by running it, not by stat-ing it.
void a_broken_interpreter_never_starts() {
  const auto missing = load_config(write_variant(
      "no_python",
      std::string("{\"model\":\"m\",\"system_prompt_file\":\"") +
          (fixtures() / "system_prompt.md").string() +
          "\",\"python\":\"/nonexistent/python\",\"max_turns\":5," +
          "\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":[" +
          script_tool("a", "echo_tool.py") + "]}"));
  check::expect(!missing.has_value(), "a python path that does not exist is rejected");

  // /bin/true exists and is executable but is not an interpreter: `-c pass`
  // succeeds by accident, so use something that will not.
  const auto not_python = load_config(write_variant(
      "false_python",
      std::string("{\"model\":\"m\",\"system_prompt_file\":\"") +
          (fixtures() / "system_prompt.md").string() +
          "\",\"python\":\"/bin/false\",\"max_turns\":5," +
          "\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":[" +
          script_tool("a", "echo_tool.py") + "]}"));
  check::expect(!not_python.has_value(), "an interpreter that cannot run is rejected");

  const auto omitted = load_config(write_variant(
      "python_omitted",
      std::string("{\"model\":\"m\",\"system_prompt_file\":\"") +
          (fixtures() / "system_prompt.md").string() +
          "\",\"max_turns\":5,\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":[" +
          script_tool("a", "echo_tool.py") + "]}"));
  check::expect(!omitted.has_value(), "a script tool with no interpreter configured is rejected");

  // A config with only signal tools needs no interpreter at all.
  const auto signals_only = load_config(write_variant(
      "signals_only",
      std::string("{\"model\":\"m\",\"system_prompt_file\":\"") +
          (fixtures() / "system_prompt.md").string() +
          "\",\"max_turns\":5,\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":[" +
          "{\"name\":\"done\",\"description\":\"d\"}]}"));
  check::expect(signals_only.has_value(), "python is only required when a tool needs it");
}

// The example ships as documentation, so it must stay loadable. If a field is
// renamed and the example is not updated, this fails rather than the example
// quietly becoming a lie.
void the_shipped_example_spec_is_valid() {
  const auto config = load_config(std::filesystem::path(REPO_ROOT) / "EXAMPLE_SPEC.json");
  check::expect(config.has_value(), "EXAMPLE_SPEC.json loads");
  if (!config) {
    check::expect(false, "error: " + config.error().message);
    return;
  }
  check::expect_eq(config->model, std::string("claude-opus-5"), "model");
  check::expect_eq(config->fallback_model, std::string("claude-sonnet-5"), "fallback");
  check::expect_eq(config->effort, std::string("high"), "effort");
  check::expect_eq(config->betas.size(), std::size_t{1}, "betas");
  check::expect(config->budget.usd > 2.0, "usd budget parsed");
  check::expect_eq(config->hooks.pre_tool_use.size(), std::size_t{1}, "one pre hook");
  check::expect_eq(config->hooks.post_tool_use.size(), std::size_t{1}, "one post hook");
  check::expect(config->hooks.post_tool_use.front().matches("anything"), "* matches every tool");
  check::expect(!config->hooks.pre_tool_use.front().matches("fetch_document"),
                "a named matcher does not");
  check::expect(config->find_tool("postgres_query")->strict, "strict survives");

  // Declared but not in allowed_tools for this run.
  check::expect(config->find_tool("fetch_document") != nullptr, "declared");
  check::expect(!config->tool_is_allowed("fetch_document"), "but not allowed this run");
  check::expect(config->tool_is_allowed("postgres_query"), "while this one is");
}

// A typo in a field name is the failure this catches: silently ignoring it means
// a budget or an allowlist the author believes is set simply is not.
void unknown_fields_are_rejected() {
  const auto rejects = [](const std::string& name, const std::string& body,
                          const std::string& because) {
    const auto config = load_config(write_variant(name, body));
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
  rejects("unknown_hook_event",
          base_config(script_tool("a", "echo_tool.py"),
                      ",\"hooks\":{\"during_tool_use\":[]}"),
          "an unknown hook event is rejected");
}

void schema_and_allowlist_rules_hold() {
  const auto rejects = [](const std::string& name, const std::string& body,
                          const std::string& because) {
    const auto config = load_config(write_variant(name, body));
    check::expect(!config.has_value(), because);
  };

  rejects("array_schema",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"input_schema\":{\"type\":\"array\"}}"),
          "the API needs an object schema, so a non-object one is caught here");
  rejects("strict_open",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"strict\":true,"
                      "\"input_schema\":{\"type\":\"object\"}}"),
          "strict without additionalProperties:false would not validate as promised");
  rejects("allow_unknown",
          base_config(script_tool("a", "echo_tool.py"), ",\"allowed_tools\":[\"ghost\"]"),
          "allowing a tool that is not declared is a mistake, not a no-op");
  rejects("hook_on_unknown_tool",
          base_config(script_tool("a", "echo_tool.py"),
                      ",\"hooks\":{\"pre_tool_use\":[{\"match\":\"ghost\",\"script\":\"x.py\"}]}"),
          "a hook matching a tool that does not exist would never fire");
  rejects("hook_missing_script",
          base_config(script_tool("a", "echo_tool.py"),
                      ",\"hooks\":{\"pre_tool_use\":[{\"match\":\"a\",\"script\":\"/nope.py\"}]}"),
          "a hook script that does not exist is caught before the run starts");
  rejects("hook_no_action",
          base_config(script_tool("a", "echo_tool.py"),
                      ",\"hooks\":{\"pre_tool_use\":[{\"match\":\"a\"}]}"),
          "a hook with nothing to run is meaningless; there is no signal-hook");
}

}  // namespace

int main() {
  the_fixture_config_loads();
  the_shipped_example_spec_is_valid();
  unknown_fields_are_rejected();
  schema_and_allowlist_rules_hold();
  a_broken_config_never_starts();
  a_broken_interpreter_never_starts();
  return check::report("config");
}
