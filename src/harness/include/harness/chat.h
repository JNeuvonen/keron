#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace Harness {

// The OpenAI chat-completions wire shape. Any endpoint that speaks it works,
// which is the whole reason a model here is a URL rather than a name.
struct ToolCall {
  std::string id;
  std::string name;
  nlohmann::json arguments;
};

struct ChatMessage {
  std::string role;  // system | user | assistant | tool
  std::string content;

  // Reasoning models return this alongside content. It is never sent back:
  // providers reject their own reasoning on a subsequent request.
  std::string reasoning_content;

  std::vector<ToolCall> tool_calls;  // assistant turns
  std::string tool_call_id;          // tool results
};

struct ChatResponse {
  ChatMessage message;
  std::int64_t input_tokens = 0;
  std::int64_t output_tokens = 0;
  std::string finish_reason;
  std::string model_id;  // the endpoint id we reached, not the wire name

  // The provider's response verbatim, so a transcript records what came back
  // rather than what we managed to parse out of it — and so compaction blocks
  // and anything else we do not model yet survive a round trip.
  nlohmann::json raw;
};

}  // namespace Harness
