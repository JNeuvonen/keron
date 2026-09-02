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
         (fixtures() / "system_prompt.md").string() +
         "\",\"executables\":{\"python\":\"" + PYTHON_PATH +
         "\"},\"max_turns\":5,\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10}" +
         extra + ",\"tools\":[" + tools + "]}";
}

std::string script_tool(const std::string& name, const std::string& script) {
  return "{\"name\":\"" + name + "\",\"description\":\"d\",\"exec\":[\"python\",\"" +
         (fixtures() / script).string() + "\"]}";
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
    check::expect(!echo->has_nothing_to_run(), "a script tool has something to run");
    check::expect(!echo->ends_loop, "and does not end the run");
    check::expect_eq(echo->exec.size(), std::size_t{2}, "alias plus script");
    check::expect_eq(echo->exec.front(), std::string("python"), "argv[0] stays the alias");
    check::expect(std::filesystem::path(echo->exec[1]).is_absolute(),
                  "path arguments resolve against the config, not the working directory");
    check::expect(!config->resolve_program("python").empty(), "and the alias resolves");
  }

  const ToolSpec* terminator = config->find_tool("work_complete");
  check::expect(terminator != nullptr, "the terminating tool parsed");
  if (terminator != nullptr) {
    check::expect(terminator->ends_loop, "it ends the run");
    check::expect(terminator->has_nothing_to_run(), "and executes nothing");
  }
  check::expect(config->has_terminating_tool(), "the run has a way to end");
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
          "{\"name\":\"done\",\"description\":\"d\",\"ends_loop\":true}]}"));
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

  // Hooks were removed. Because unknown fields are rejected, a config that still
  // declares them fails loudly instead of silently doing nothing.
  rejects("hooks_are_gone",
          base_config(script_tool("a", "echo_tool.py"), ",\"hooks\":{\"pre_tool_use\":[]}"),
          "a config still declaring hooks is rejected, not quietly ignored");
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
}

// Without a turn cap the model decides when to stop, so it must have something to
// stop with.
void an_unset_turn_cap_requires_a_terminating_tool() {
  const std::string prompt = (fixtures() / "system_prompt.md").string();
  const auto with_terminator = load_config(write_variant(
      "no_cap_ok",
      "{\"model\":\"m\",\"system_prompt_file\":\"" + prompt +
          "\",\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":["
          "{\"name\":\"done\",\"description\":\"d\",\"ends_loop\":true}]}"));
  check::expect(with_terminator.has_value(), "no turn cap is fine when a tool can end the run");
  if (with_terminator) {
    check::expect_eq(with_terminator->budget.max_turns, 0, "zero means unlimited");
    check::expect(with_terminator->has_terminating_tool(), "and there is a way out");
  }

  const auto without = load_config(write_variant(
      "no_cap_no_exit",
      "{\"model\":\"m\",\"system_prompt_file\":\"" + prompt + "\",\"python\":\"" +
          PYTHON_PATH +
          "\",\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":[" +
          script_tool("a", "echo_tool.py") + "]}"));
  check::expect(!without.has_value(),
                "no turn cap and no terminating tool means nothing could ever end the run");

  // A terminator that this run is not allowed to call is not a way out.
  const auto not_allowed = load_config(write_variant(
      "no_cap_terminator_disallowed",
      "{\"model\":\"m\",\"system_prompt_file\":\"" + prompt + "\",\"python\":\"" +
          PYTHON_PATH +
          "\",\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},"
          "\"allowed_tools\":[\"a\"],\"tools\":[" +
          script_tool("a", "echo_tool.py") +
          ",{\"name\":\"done\",\"description\":\"d\",\"ends_loop\":true}]}"));
  check::expect(!not_allowed.has_value(),
                "a terminator outside allowed_tools does not count");
}

void an_inert_tool_is_rejected() {
  const auto config = load_config(write_variant(
      "inert",
      base_config("{\"name\":\"a\",\"description\":\"d\"}", ",\"max_turns\":5")));
  check::expect(!config.has_value(),
                "a tool with nothing to run and no ends_loop does nothing at all");
}

// argv[0] is an alias or an absolute path. There is no PATH lookup, because PATH
// is how a tool silently runs a different interpreter than the one you tested.
void executables_resolve_by_name_only() {
  const std::string prompt = (fixtures() / "system_prompt.md").string();
  const auto with_alias = load_config(write_variant(
      "alias_ok", base_config(script_tool("a", "echo_tool.py"))));
  check::expect(with_alias.has_value(), "a declared alias resolves");
  if (with_alias) {
    check::expect_eq(with_alias->resolve_program("python"), std::string(PYTHON_PATH),
                     "to the declared path");
    check::expect(with_alias->resolve_program("node").empty(), "an undeclared name does not");
  }

  const auto rejects = [](const std::string& name, const std::string& body,
                          const std::string& because) {
    const auto config = load_config(write_variant(name, body));
    check::expect(!config.has_value(), because);
  };

  rejects("undeclared_alias",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"exec\":[\"pythn\",\"x\"]}"),
          "a misspelled alias is rejected rather than looked up on PATH");
  rejects("bare_name_not_on_path",
          base_config("{\"name\":\"a\",\"description\":\"d\",\"exec\":[\"ls\"]}"),
          "a real program on PATH still has to be declared");
  rejects("missing_executable",
          std::string("{\"model\":\"m\",\"system_prompt_file\":\"") + prompt +
              "\",\"executables\":{\"python\":\"/nonexistent/python\"},\"max_turns\":5,"
              "\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},\"tools\":[" +
              script_tool("a", "echo_tool.py") + "]}",
          "a declared executable that does not exist is rejected");
  // Exists and is executable, but will not do what it is asked: this is the case
  // exists-and-executable cannot catch on its own.
  rejects("failing_check",
          std::string("{\"model\":\"m\",\"system_prompt_file\":\"") + prompt +
              "\",\"executables\":{\"python\":{\"path\":\"/bin/false\","
              "\"check\":[\"-c\",\"pass\"]}},"
              "\"max_turns\":5,\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},"
              "\"tools\":[{\"name\":\"a\",\"description\":\"d\",\"exec\":[\"python\"]}]}",
          "an executable that fails its check is rejected");

  // Without a check, exists-and-executable is the whole bar.
  const auto no_check = load_config(write_variant(
      "no_check",
      std::string("{\"model\":\"m\",\"system_prompt_file\":\"") + prompt +
          "\",\"executables\":{\"anything\":\"/bin/false\"},\"max_turns\":5,"
          "\"budget\":{\"tokens\":100,\"wall_clock_seconds\":10},"
          "\"tools\":[{\"name\":\"a\",\"description\":\"d\",\"exec\":[\"anything\"]}]}"));
  check::expect(no_check.has_value(), "an executable with no check is not run at load");

  // The old surface is gone, and unknown-field rejection makes that loud.
  rejects("old_python_field",
          std::string("{\"model\":\"m\",\"system_prompt_file\":\"") + prompt +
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
void path_arguments_must_exist() {
  const auto config = load_config(write_variant(
      "missing_script",
      base_config("{\"name\":\"a\",\"description\":\"d\","
                  "\"exec\":[\"python\",\"./does_not_exist.py\"]}")));
  check::expect(!config.has_value(), "a path-looking argument is checked for existence");

  // A flag has no slash, so it is passed through rather than treated as a path.
  const auto with_flag = load_config(write_variant(
      "flag_arg",
      base_config("{\"name\":\"a\",\"description\":\"d\","
                  "\"exec\":[\"python\",\"-c\",\"pass\"]}")));
  check::expect(with_flag.has_value(), "arguments without a slash are left alone");
}

}  // namespace

int main() {
  the_fixture_config_loads();
  the_shipped_example_spec_is_valid();
  unknown_fields_are_rejected();
  schema_and_allowlist_rules_hold();
  an_unset_turn_cap_requires_a_terminating_tool();
  an_inert_tool_is_rejected();
  executables_resolve_by_name_only();
  path_arguments_must_exist();
  a_broken_config_never_starts();
  a_broken_interpreter_never_starts();
  return check::report("config");
}
