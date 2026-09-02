#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace Harness {

enum class Role { System, User, Assistant, ToolResult };

struct ToolCall {
  std::string id;
  std::string name;
  std::string arguments_json;
};

struct Message {
  Role role = Role::User;
  std::string text;
  std::vector<ToolCall> tool_calls;  // assistant turns only
  std::string tool_call_id;          // tool results only
  bool is_error = false;
};

struct Usage {
  std::int64_t input_tokens = 0;
  std::int64_t output_tokens = 0;

  std::int64_t total() const { return input_tokens + output_tokens; }
};

struct Transcript {
  std::vector<Message> messages;
  Usage usage;
  int turns = 0;
};

}  // namespace Harness
