#pragma once

#include <harness/config.h>

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <sys/types.h>
#include <vector>

#include <nlohmann/json.hpp>

namespace Harness {

struct SubprocessRequest {
  std::vector<std::string> argv;           // argv[0] already an absolute path
  nlohmann::json input;                    // dumped to stdin
  std::map<std::string, std::string> env;  // the child's entire environment
  std::filesystem::path cwd;
  std::size_t max_output_bytes = 1024 * 1024;
};

struct SubprocessResult {
  int exit_code = -1;
  nlohmann::json value;  // set only when ok()
  std::string stdout_raw;
  std::string stderr;
  std::string error;  // empty iff ok(); this is the text a caller hands on

  bool ok() const { return error.empty(); }
};

// A live child. Agent holds these; still_running() is non-blocking so the agent
// worker is not stuck in waitpid. Destroying a still-running handle kills the child.
class SubprocessHandle {
 public:
  SubprocessHandle();
  ~SubprocessHandle();
  SubprocessHandle(SubprocessHandle&&) noexcept;
  SubprocessHandle& operator=(SubprocessHandle&&) noexcept;
  SubprocessHandle(const SubprocessHandle&) = delete;
  SubprocessHandle& operator=(const SubprocessHandle&) = delete;

  pid_t pid() const;

  // timeout_ms 0 = nonblocking (Agent), -1 = block until I/O or exit (sync wrapper).
  // Returns true if the child is still running.
  bool still_running(int timeout_ms = 0);

  SubprocessResult take_result();

 private:
  friend SubprocessHandle start_subprocess(const SubprocessRequest& request);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

SubprocessHandle start_subprocess(const SubprocessRequest& request);

SubprocessResult run_subprocess(const SubprocessRequest& request);

std::map<std::string, std::string> child_environment(const Config& config,
                                                     const std::vector<std::string>& extra_names);

SubprocessHandle start_tool(const Config& config, const ToolSpec& spec, const nlohmann::json& arguments);

// The context provider runs once, before the first model call, so it is the one
// subprocess the harness waits for.
SubprocessResult run_context(const Config& config);
SubprocessResult run_tool(const Config& config, const ToolSpec& spec, const nlohmann::json& arguments);

}  // namespace Harness
