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
// `ends_loop` marks a tool whose call terminates the run. It is orthogonal to
// having something to execute: a bare `work_complete` ends without running
// anything, while a `submit_filing` could run and then end. A tool with nothing
// to execute and no `ends_loop` would do nothing at all, so it is rejected.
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

  // Calling this tool stops the run. The consumer decides what it means.
  bool ends_loop = false;

  bool has_nothing_to_run() const { return script.empty() && exec.empty(); }
};

struct Budget {
  std::int64_t tokens = 0;
  std::int64_t wall_clock_seconds = 0;
  // Zero means no turn cap: the run ends when the model calls a tool marked
  // `ends_loop`, or a budget is exhausted. Allowed only when such a tool exists,
  // otherwise nothing could ever stop the run.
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

  std::filesystem::path base_dir;  // relative paths resolve against the config file

  const ToolSpec* find_tool(std::string_view name) const;
  bool tool_is_allowed(std::string_view name) const;

  // Whether any tool this run may call can end it.
  bool has_terminating_tool() const;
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
