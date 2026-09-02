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

  // Already truncated. Without this a second pass would re-cut the message and
  // append a second marker, since the marker itself puts it back over the limit.
  bool pruned = false;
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

  // How much of the window the last request occupied. Taken from the provider's
  // own accounting rather than a tokenizer of ours, which would be a second
  // opinion that can disagree with the thing actually enforcing the limit.
  std::int64_t prompt_tokens = 0;
};

struct PruneResult {
  int messages_pruned = 0;
  std::size_t characters_freed = 0;

  bool did_anything() const { return messages_pruned > 0; }
};

}  // namespace Harness
