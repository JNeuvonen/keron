#include <harness/tool_runner.h>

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

void a_tool_round_trips_json() {
  const Config config = load();
  const ToolRunner runner{config};
  const ToolInvocation result = runner.run(*config.find_tool("echo"), R"({"sql":"select 1"})");

  check::expect(result.ok, "a well-behaved python tool succeeds");
  check::expect(result.output.find("select 1") != std::string::npos,
                "the input reached the tool and came back");
  check::expect_eq(result.exit_code, 0, "exit code");
  check::expect(!result.timed_out, "not a timeout");
}

// stderr is a log, never part of the protocol.
void noise_on_stderr_is_harmless() {
  const Config config = load();
  const ToolRunner runner{config};
  const ToolInvocation result = runner.run(*config.find_tool("stderr_noise"), "{}");

  check::expect(result.ok, "a warning on stderr does not fail the call");
  check::expect(result.stderr_log.find("nobody should parse") != std::string::npos,
                "but it is captured for the operator");
}

// The failure mode Python invites most: a debug print on stdout.
void a_stray_print_fails_loudly() {
  const Config config = load();
  const ToolRunner runner{config};
  const ToolInvocation result = runner.run(*config.find_tool("noisy"), "{}");

  check::expect(!result.ok, "stdout that is not exactly one JSON value is a failure");
  check::expect(result.output.find("not a single JSON value") != std::string::npos,
                "and says so rather than silently salvaging a line");
  check::expect(result.output.find("about to work") != std::string::npos,
                "showing the raw output, so the mistake is obvious");
}

void a_failing_tool_reports_why() {
  const Config config = load();
  const ToolRunner runner{config};
  const ToolInvocation result = runner.run(*config.find_tool("failing"), "{}");

  check::expect(!result.ok, "a non-zero exit is a failure");
  check::expect_eq(result.exit_code, 3, "the exit code survives");
  check::expect(result.output.find("refused the connection") != std::string::npos,
                "stderr is surfaced to the model so it can react");
}

void a_hung_tool_is_killed() {
  const Config config = load();
  const ToolRunner runner{config};
  const ToolSpec* slow = config.find_tool("slow");
  const ToolInvocation result = runner.run(*slow, "{}");

  check::expect(!result.ok, "a tool past its timeout fails");
  check::expect(result.timed_out, "reported as a timeout");
  check::expect(result.duration_ms < slow->timeout_ms + 2000,
                "and is actually killed rather than waited out");
  check::expect(result.output.find("timed out") != std::string::npos, "with a clear message");
}

void runaway_output_is_capped() {
  const Config config = load();
  const ToolRunner runner{config};
  const ToolInvocation result = runner.run(*config.find_tool("big"), "{}");

  check::expect(!result.ok, "output past the cap fails rather than filling the context window");
  check::expect(result.truncated, "reported as truncated");
}

// Run parameters reach every child without being declared; secrets still do not.
void config_env_propagates_but_process_env_does_not() {
  ::setenv("HARNESS_TEST_SECRET", "should-not-leak", 1);

  const Config config = load();
  const ToolRunner runner{config};
  // env_probe declares HARNESS_TEST_ALLOWED and nothing else.
  const ToolInvocation result = runner.run(*config.find_tool("env_probe"), "{}");

  check::expect(result.ok, "the probe ran");
  check::expect_eq(config.env.at("RUN_PARAMETER"), std::string("from-the-config"),
                   "the config declares a run parameter");

  check::expect(result.output.find("from-the-config") != std::string::npos,
                "and the child sees it without having declared it");
  check::expect(result.output.find("should-not-leak") == std::string::npos,
                "while an undeclared process variable still never arrives");
}

// A credential meant for one tool must be absent from another, not merely unused.
void the_environment_allowlist_bites() {
  ::setenv("HARNESS_TEST_ALLOWED", "visible", 1);
  ::setenv("HARNESS_TEST_KEY", "not-a-real-key", 1);
  ::setenv("HARNESS_TEST_SECRET", "should-not-leak", 1);

  const Config config = load();
  const ToolRunner runner{config};
  const ToolInvocation result = runner.run(*config.find_tool("env_probe"), "{}");

  check::expect(result.ok, "the probe ran");
  check::expect(result.output.find("visible") != std::string::npos,
                "a declared variable is passed through");
  check::expect(result.output.find("should-not-leak") == std::string::npos,
                "an undeclared one never reaches the child");
  check::expect(result.output.find("\"secret\":null") != std::string::npos ||
                    result.output.find("\"secret\": null") != std::string::npos,
                "the tool sees it as absent");
}

// cwd was parsed and unused for a while; this is the check that it is applied.
void tools_run_in_the_home() {
  const Config config = load();
  const ToolRunner runner{config};
  const ToolInvocation result = runner.run(*config.find_tool("where"), "{}");

  check::expect(result.ok, "the probe ran");
  const auto home = std::filesystem::canonical(config.home).string();
  check::expect(result.output.find(home) != std::string::npos,
                "the child started in the home, not where the harness was launched");
  check::expect(result.output.find(std::filesystem::current_path().string()) == std::string::npos ||
                    std::filesystem::current_path().string() == home,
                "which is a different directory from ours");
}

}  // namespace

int main() {
  // The fixture declares this on one of its tools, and a config may only declare
  // variables that resolve, so set it the way a scheduler would.
  ::setenv("HARNESS_TEST_ALLOWED", "visible", 1);
  ::setenv("HARNESS_TEST_KEY", "not-a-real-key", 1);

  a_tool_round_trips_json();
  noise_on_stderr_is_harmless();
  a_stray_print_fails_loudly();
  a_failing_tool_reports_why();
  a_hung_tool_is_killed();
  runaway_output_is_capped();
  config_env_propagates_but_process_env_does_not();
  the_environment_allowlist_bites();
  tools_run_in_the_home();
  return check::report("tool_runner");
}
