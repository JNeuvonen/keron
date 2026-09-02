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

}  // namespace

int main() {
  the_fixture_config_loads();
  a_broken_config_never_starts();
  a_broken_interpreter_never_starts();
  return check::report("config");
}
