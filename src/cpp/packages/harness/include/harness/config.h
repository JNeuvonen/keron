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

  bool is_signal() const { return script.empty() && exec.empty(); }
};

struct Budget {
  std::int64_t tokens = 0;
  std::int64_t wall_clock_seconds = 0;
  int max_turns = 0;
};

struct Config {
  std::string model;
  std::filesystem::path system_prompt_file;
  std::string system_prompt;  // resolved contents

  // Checked once at load, so a broken interpreter fails before any tokens are
  // spent rather than on the first tool call forty turns in.
  std::filesystem::path python;

  Budget budget;
  std::vector<ToolSpec> tools;
  std::filesystem::path base_dir;  // relative paths resolve against the config file

  const ToolSpec* find_tool(std::string_view name) const;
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
