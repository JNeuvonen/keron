#include <harness/config.h>
#include <harness/subprocess.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "check.h"

using namespace Harness;

namespace {

std::filesystem::path fixtures() { return std::filesystem::path(FIXTURE_DIR); }

Config load() {
  auto config = load_config(fixtures() / "config.json", fixtures() / "harness_home");
  if (!config) {
    check::expect(false, "fixture config: " + config.error().message);
    return Config{};
  }
  return *config;
}

const ToolSpec& require_tool(const Config& config, std::string_view name) {
  const ToolSpec* spec = config.find_tool(name);
  check::expect(spec != nullptr, "fixture has tool " + std::string(name));
  static ToolSpec missing;
  return spec == nullptr ? missing : *spec;
}

void echo_round_trips_the_arguments() {
  const Config config = load();
  const auto result = run_tool(config, require_tool(config, "echo"), nlohmann::json{{"x", 1}});
  check::expect(result.ok(), "echo succeeds");
  if (!result.ok()) {
    check::expect(false, "echo error: " + result.error);
    return;
  }
  check::expect_eq(result.value.at("echoed").at("x").get<int>(), 1, "arguments come back echoed");
}

void noisy_stdout_is_not_salvaged() {
  const Config config = load();
  const auto result = run_tool(config, require_tool(config, "noisy"), nlohmann::json::object());
  check::expect(!result.ok(), "a stray print fails the call");
  check::expect(result.error.find("debug: about to work") != std::string::npos,
                "the raw stdout is what the caller sees, not a guessed JSON line");
}

void stderr_noise_still_succeeds() {
  const Config config = load();
  const auto result = run_tool(config, require_tool(config, "stderr_noise"), nlohmann::json::object());
  check::expect(result.ok(), "warnings on stderr are harmless");
  if (!result.ok()) return;
  check::expect(result.value.at("ok").get<bool>(), "the JSON result is used");
  check::expect(result.stderr.find("a warning nobody should parse") != std::string::npos,
                "stderr is captured and never parsed");
}

void a_nonzero_exit_hands_stderr_back() {
  const Config config = load();
  const auto result = run_tool(config, require_tool(config, "failing"), nlohmann::json::object());
  check::expect(!result.ok(), "a non-zero exit is a failure");
  check::expect_eq(result.exit_code, 3, "the child's exit status");
  check::expect(result.error.find("the database refused the connection") != std::string::npos,
                "stderr is handed on so the model can react");
}

void oversize_stdout_is_rejected() {
  const Config config = load();
  const auto result = run_tool(config, require_tool(config, "big"), nlohmann::json::object());
  check::expect(!result.ok(), "output past the cap fails");
  check::expect(result.error.find("stdout exceeded max_output_bytes") != std::string::npos,
                "with the cap named rather than a truncated parse");
}

void the_child_sees_only_the_env_it_was_given() {
  const Config config = load();
  const auto result = run_tool(config, require_tool(config, "env_probe"), nlohmann::json::object());
  check::expect(result.ok(), "env_probe succeeds");
  if (!result.ok()) {
    check::expect(false, "env_probe error: " + result.error);
    return;
  }

  check::expect_eq(result.value.at("allowed").get<std::string>(), std::string("visible"),
                   "a declared secret is present");
  check::expect_eq(result.value.at("run_parameter").get<std::string>(), std::string("from-the-config"),
                   "config env reaches every tool");
  check::expect(result.value.at("secret").is_null(),
                "an undeclared secret is absent, not merely unused");

  const auto names = result.value.at("names").get<std::vector<std::string>>();
  auto has = [&](std::string_view name) {
    return std::find(names.begin(), names.end(), name) != names.end();
  };
  check::expect(has("HARNESS_TEST_ALLOWED"), "declared secret name");
  check::expect(has("RUN_PARAMETER"), "config env name");
  check::expect(!has("HARNESS_TEST_SECRET"),
                "the secret does not appear in the child's environment at all");
  check::expect(!has("HARNESS_TEST_KEY"), "the model key is not leaked to a tool");
  check::expect(!has("PATH"), "the parent environment is not inherited");
  check::expect(!has("HOME"), "nor HOME");
}

void the_child_runs_in_the_harness_home() {
  const Config config = load();
  const auto result = run_tool(config, require_tool(config, "where"), nlohmann::json::object());
  check::expect(result.ok(), "where succeeds");
  if (!result.ok()) {
    check::expect(false, "where error: " + result.error);
    return;
  }
  check::expect_eq(result.value.at("cwd").get<std::string>(), config.home.string(),
                   "tools work in the home, not wherever the harness was started");
}

void a_missing_cwd_fails_without_hanging() {
  const Config config = load();
  SubprocessRequest request;
  request.argv = {config.resolve_program("python"), "-c", "pass"};
  request.input = nlohmann::json::object();
  request.cwd = "/nonexistent/genericharness/no_such_home";
  request.max_output_bytes = 1024;

  const auto result = run_subprocess(request);
  check::expect(!result.ok(), "a missing cwd is an error");
  check::expect(result.error.find("chdir") != std::string::npos,
                "named as a chdir failure rather than a hang");
}

}  // namespace

int main() {
  ::setenv("HARNESS_TEST_ALLOWED", "visible", 1);
  ::setenv("HARNESS_TEST_KEY", "not-a-real-key", 1);
  ::setenv("HARNESS_TEST_SECRET", "must-not-reach-the-child", 1);

  echo_round_trips_the_arguments();
  noisy_stdout_is_not_salvaged();
  stderr_noise_still_succeeds();
  a_nonzero_exit_hands_stderr_back();
  oversize_stdout_is_rejected();
  the_child_sees_only_the_env_it_was_given();
  the_child_runs_in_the_harness_home();
  a_missing_cwd_fails_without_hanging();
  return check::report("subprocess");
}
