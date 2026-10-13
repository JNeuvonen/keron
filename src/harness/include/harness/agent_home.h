#pragma once

#include <harness/config.h>

#include <expected>
#include <filesystem>
#include <string>

#include <nlohmann/json.hpp>

namespace Harness {

// What a run came to, in the shape a caller and the journal both record.
struct RunOutcome {
  std::string stop_reason;
  int exit_code = 0;
  int turns = 0;
  double spent_usd = 0.0;
  std::filesystem::path run_dir;  // empty when nothing was written
  std::string result;             // what the ending tool returned
  // Terminated while a step was still on the pool: the process must end without
  // joining it, since a provider call can hold it for minutes.
  bool steps_abandoned = false;

  nlohmann::json to_json() const;
};

// A persistent agent's directory, held for the length of one run. The lock is
// what makes "one run per agent" true whoever starts the harness: a scheduler,
// an operator, or a second scheduler that should not exist.
class AgentHome {
 public:
  struct Refusal {
    bool busy = false;  // another run holds the home; otherwise it could not be made
    std::string message;
  };

  static std::expected<AgentHome, Refusal> claim(const Config& config);

  AgentHome(AgentHome&& other) noexcept;
  AgentHome& operator=(AgentHome&&) = delete;
  ~AgentHome();

  std::filesystem::path new_run_dir() const;

  // Written before the run starts and after it stops, outside the transcript's
  // asynchronous writer: a start with no end is how a killed run is recognized.
  bool record_start(const std::filesystem::path& run_dir, const std::string& role,
                    const std::string& task);
  bool record_end(const RunOutcome& outcome);

 private:
  AgentHome(std::filesystem::path dir, int lock_fd) : dir_(std::move(dir)), lock_fd_(lock_fd) {}
  bool append(nlohmann::json record);

  std::filesystem::path dir_;
  int lock_fd_ = -1;
};

}  // namespace Harness
