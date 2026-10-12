#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>

#include <nlohmann/json.hpp>

namespace Harness {

// Every provider call a run makes, durable before the run moves on: root turns,
// subagent turns, summaries and failed calls alike. Spend is money already gone,
// so it is recorded where a killed process cannot lose it rather than reported at
// the end. One file per UTC day under $HARNESS_HOME/usage/, shared by every
// process using that home; a reader ingests complete lines only.
class UsageLedger {
 public:
  UsageLedger(std::filesystem::path home, std::string agent_id, std::filesystem::path run_dir);

  // Appends one line under an exclusive flock and fsyncs it. `call` is stamped
  // with what identifies it: the root run, this process and a sequence number
  // that together make the line unique, so ingesting twice cannot count twice.
  bool record(nlohmann::json call);

  static std::filesystem::path file_for(const std::filesystem::path& home, std::int64_t ts_ms);

 private:
  std::filesystem::path home_;
  std::string agent_id_;
  std::filesystem::path run_dir_;
  long pid_;
  std::atomic<std::int64_t> seq_{0};
};

}  // namespace Harness
