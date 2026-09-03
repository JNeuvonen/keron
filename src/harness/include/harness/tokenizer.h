#pragma once

#include <cstdint>
#include <string_view>

namespace Harness {

// cl100k BPE token count of a UTF-8 string. Compaction's unit; not a bill.
std::int64_t count_tokens(std::string_view text);

}  // namespace Harness
