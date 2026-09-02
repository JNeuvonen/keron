#pragma once

#include <iostream>
#include <string>

namespace check {

inline int failures = 0;

inline void expect(bool condition, const std::string& what) {
  if (!condition) {
    std::cerr << "FAIL: " << what << '\n';
    ++failures;
  }
}

template <typename Actual, typename Expected>
void expect_eq(const Actual& actual, const Expected& expected, const std::string& what) {
  if (!(actual == expected)) {
    std::cerr << "FAIL: " << what << " (actual " << actual << ", expected " << expected << ")\n";
    ++failures;
  }
}

inline int report(const char* suite) {
  if (failures == 0) {
    std::cout << suite << ": ok\n";
    return 0;
  }
  std::cerr << suite << ": " << failures << " failure(s)\n";
  return 1;
}

}  // namespace check
