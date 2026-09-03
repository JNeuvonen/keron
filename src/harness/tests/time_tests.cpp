#include <harness/time.h>

#include <chrono>
#include <cstdint>

#include "check.h"

int main() {
  const auto before = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const std::int64_t ts = Harness::utc_timestamp_ms();
  const auto after = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();

  check::expect(ts >= before, "timestamp is not before the call");
  check::expect(ts <= after, "timestamp is not after the call");
  check::expect(ts > 1'700'000'000'000, "timestamp is after 2023 in unix ms");

  return check::report("time");
}
