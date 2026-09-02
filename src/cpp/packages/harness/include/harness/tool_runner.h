#pragma once

#include <string>
#include <string_view>

#include <harness/config.h>

namespace Harness {

// What the model is shown after a tool call.
//
// On success `output` is the tool's JSON, verbatim. On failure it is a message
// explaining what went wrong, because a tool that fails silently teaches the
// model nothing and it will simply call the tool again.
struct ToolInvocation {
  bool ok = false;
  std::string output;
  std::string stderr_log;
  int exit_code = 0;
  bool timed_out = false;
  bool truncated = false;
  int duration_ms = 0;
};

// Runs a tool as a child process: JSON on stdin, JSON on stdout, exit zero.
//
// stdout must parse as exactly one JSON value. A stray print() is therefore a
// hard failure showing the raw output, rather than something the harness tries
// to salvage — guessing which line was meant to be the result is how a wrong
// number reaches a ledger.
//
// stderr is captured as a log and never parsed, so warnings and tracebacks are
// harmless.
class ToolRunner {
 public:
  explicit ToolRunner(const Config& config) : config_(config) {}

  ToolInvocation run(const ToolSpec& tool, std::string_view input_json) const;

  // Same protocol, same spawn: one implementation rather than a second
  // subprocess path to keep correct.
  ToolInvocation run(const ContextProvider& provider) const;

 private:
  ToolInvocation execute(const std::vector<std::string>& exec,
                         const std::vector<std::string>& env, int timeout_ms,
                         std::size_t max_output_bytes, std::string_view input_json) const;

  const Config& config_;
};

}  // namespace Harness
