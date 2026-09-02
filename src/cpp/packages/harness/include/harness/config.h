#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace Harness {

// One tool the model may call.
//
// A tool with neither `script` nor `exec` is a signal tool: the loop records the
// call and stops, without running anything. That is how a consumer expresses
// "work_complete" or "needs_human" without the harness knowing what those mean.
struct ToolSpec {
  std::string name;
  std::string description;
  nlohmann::json input_schema;

  std::string script;             // run with Config::python, relative to the config
  std::vector<std::string> exec;  // arbitrary argv, for tools that are not Python

  // Allowlist. A tool receives these variables from the harness environment and
  // nothing else, so a credential meant for one tool cannot be read by another.
  std::vector<std::string> env;

  int timeout_ms = 30000;
  std::size_t max_output_bytes = 1024 * 1024;

  // With additionalProperties:false and a required list, the API guarantees the
  // arguments validate exactly. Worth insisting on when a tool's input ends up
  // in a ledger.
  bool strict = false;

  bool is_signal() const { return script.empty() && exec.empty(); }
};

// Runs around a tool call. A pre hook may deny the call and say why; a post hook
// observes the result. Both are subprocesses on the same protocol as tools, so a
// consumer adds validation, redaction or audit logging without touching the
// harness.
struct HookSpec {
  std::string match;  // a tool name, or "*" for every tool
  std::string script;
  std::vector<std::string> exec;
  std::vector<std::string> env;
  int timeout_ms = 5000;
  std::size_t max_output_bytes = 64 * 1024;

  bool matches(std::string_view tool_name) const {
    return match == "*" || match == tool_name;
  }
};

struct Hooks {
  std::vector<HookSpec> pre_tool_use;
  std::vector<HookSpec> post_tool_use;

  bool empty() const { return pre_tool_use.empty() && post_tool_use.empty(); }
};

struct Budget {
  std::int64_t tokens = 0;
  std::int64_t wall_clock_seconds = 0;
  int max_turns = 0;

  // Optional, and the unit that actually matters. Zero means unset.
  double usd = 0.0;
};

struct Config {
  std::string model;
  std::string fallback_model;  // used when the primary is unavailable

  // low | medium | high | xhigh | max. Empty leaves the API default.
  std::string effort;
  std::vector<std::string> betas;

  std::filesystem::path system_prompt_file;
  std::string system_prompt;  // resolved contents, with any append applied

  // Checked once at load, so a broken interpreter fails before any tokens are
  // spent rather than on the first tool call forty turns in.
  std::filesystem::path python;

  std::filesystem::path cwd;              // working directory for tool processes
  std::filesystem::path transcript_path;  // where the run is written, if anywhere

  Budget budget;
  std::vector<ToolSpec> tools;

  // A subset of the declared tools this run may call. Empty means all of them.
  // One tool pack, many runs, each narrowed — without editing the pack.
  std::vector<std::string> allowed_tools;

  Hooks hooks;
  std::filesystem::path base_dir;  // relative paths resolve against the config file

  const ToolSpec* find_tool(std::string_view name) const;
  bool tool_is_allowed(std::string_view name) const;
};

// Malformed JSON, a missing field and a broken interpreter are the same thing to
// a caller: the run cannot start.
struct ConfigError {
  std::string message;
};

// Parses, resolves paths, reads the system prompt, then validates everything it
// can reach — including running the interpreter. Nothing starts until this
// returns a value.
std::expected<Config, ConfigError> load_config(const std::filesystem::path& path);

}  // namespace Harness
