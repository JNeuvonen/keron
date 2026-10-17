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

  // Absolute paths, read and encoded only when a request is built, so a transcript
  // records which pictures were shown without carrying their bytes.
  std::vector<std::string> images{};
};

inline void to_json(nlohmann::json& j, const ToolCall& call) {
  j = {{"id", call.id}, {"name", call.name}, {"arguments", call.arguments}};
}

inline void to_json(nlohmann::json& j, const ChatMessage& message) {
  j = {{"role", message.role}, {"content", message.content}};
  if (!message.reasoning_content.empty()) j["reasoning_content"] = message.reasoning_content;
  if (!message.tool_calls.empty()) j["tool_calls"] = message.tool_calls;
  if (!message.tool_call_id.empty()) j["tool_call_id"] = message.tool_call_id;
  if (!message.images.empty()) j["images"] = message.images;
}

struct ChatResponse {
  ChatMessage message;
  std::int64_t input_tokens = 0;  // includes cached_input_tokens
  std::int64_t cached_input_tokens = 0;
  std::int64_t output_tokens = 0;
  std::string finish_reason;
  std::string model_id;  // the endpoint id we reached, not the wire name
  std::int64_t first_token_ms = -1;  // -1 when the provider did not stream
  std::int64_t duration_ms = 0;

  // The provider's response verbatim, so a transcript records what came back
  // rather than what we managed to parse out of it — and so compaction blocks
  // and anything else we do not model yet survive a round trip.
  nlohmann::json raw;
};

}  // namespace Harness
