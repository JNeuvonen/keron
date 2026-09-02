#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace Harness {

// A program a tool may run, declared once and referred to by name.
//
// There is deliberately no PATH lookup anywhere: PATH is how a tool silently
// runs a different interpreter than the one you tested against.
struct Executable {
  std::string path;

  // Optional arguments to run at load, requiring exit 0. Exists-and-executable
  // already catches a dangling venv symlink; this catches the interpreter that
  // stats fine and still will not start.
  std::vector<std::string> check;
};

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

  // argv. The first element is either an absolute path or a name declared in
  // Config::executables. Any element containing a '/' is a path: resolved
  // against the config file's directory and required to exist.
  std::vector<std::string> exec;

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

  bool has_nothing_to_run() const { return exec.empty(); }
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
  // Tried in order. The first is the model a run uses; the rest are what it falls
  // back to when one is unavailable. An ordered list says that more plainly than
  // a model plus a fallback_model, and does not stop at one fallback.
  std::vector<std::string> models;

  // low | medium | high | xhigh | max. Empty leaves the API default.
  std::string effort;
  std::vector<std::string> betas;

  std::filesystem::path system_prompt_file;
  std::string system_prompt;  // resolved contents, with any append applied

  // Every program any tool may run. All of them are validated at load, whether
  // referenced or not: a stale entry pointing at a missing binary is a config
  // error worth surfacing.
  std::map<std::string, Executable> executables;

  // Values handed to tools that ask for them. This is for run parameters — a
  // client id, a period — not for secrets: a config file gets logged, committed
  // and diffed. A secret reaches a tool by being set in the harness's own
  // environment and named in that tool's `env`, so it never appears in a file.
  //
  // A tool still has to list a name in its own `env` to receive it. The per-tool
  // list stays the single place that answers what a tool can see.
  std::map<std::string, std::string> env;

  std::filesystem::path cwd;              // working directory for tool processes
  std::filesystem::path transcript_path;  // where the run is written, if anywhere

  Budget budget;
  std::vector<ToolSpec> tools;

  std::filesystem::path base_dir;  // relative paths resolve against the config file

  const ToolSpec* find_tool(std::string_view name) const;
  const std::string& primary_model() const {
    static const std::string kNone;
    return models.empty() ? kNone : models.front();
  }

  // Whether any declared tool can end the run.
  bool has_terminating_tool() const;

  // The value a tool would receive for `name`: the config's value if it declares
  // one, otherwise the harness's own environment. Nullopt when neither has it.
  std::optional<std::string> environment_value(const std::string& name) const;

  // Absolute path for a tool's argv[0], or empty if it names nothing declared.
  // Validation guarantees this never comes back empty at run time.
  std::string resolve_program(const std::string& program) const;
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
