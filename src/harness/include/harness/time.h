#pragma once

#include <chrono>
#include <cstdint>

namespace Harness {

inline std::int64_t utc_timestamp_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace Harness
