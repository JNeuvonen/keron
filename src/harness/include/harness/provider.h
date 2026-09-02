#pragma once

#include <harness/chat.h>
#include <harness/config.h>

#include <expected>
#include <string>
#include <vector>

namespace Harness {

struct ProviderError {
  std::string message;
  std::string model_id;  // which endpoint produced it
  int status = 0;        // HTTP status, 0 when the request never completed
};

// cpp-httplib wants a host and every route prefixed separately, so a base_url of
// https://api.example.com/v1 has to be split before it can be used.
struct BaseUrl {
  std::string host;
  std::string path_prefix;
};

BaseUrl split_base_url(const std::string& base_url);

// Tools the harness itself provides, because they act on its own state and a
// subprocess cannot reach them — spawning a subagent is the case this exists for.
//
// Empty today, and deliberately one list rather than registrations scattered
// through the source: adding a primitive is a visible diff here, and a test pins
// the contents. Anything a consumer could write as a subprocess does not belong,
// however many consumers would want it.
const std::vector<std::string>& harness_primitives();

// Tool declarations as the wire wants them.
nlohmann::json tool_schemas(const std::vector<ToolSpec>& tools);

nlohmann::json build_request(const ModelEndpoint& model, const std::vector<ChatMessage>& messages,
                             const nlohmann::json& tools);

std::expected<ChatResponse, ProviderError> parse_response(const std::string& body);

// Tries each endpoint in order and returns the first that answers. A failure
// carries the last endpoint's error rather than a summary, because the last one
// is the one that ran out of alternatives.
class Provider {
 public:
  explicit Provider(const Config& config) : config_(config) {}

  std::expected<ChatResponse, ProviderError> chat(const std::vector<ChatMessage>& messages,
                                                  const nlohmann::json& tools) const;

 private:
  std::expected<ChatResponse, ProviderError> call(const ModelEndpoint& model,
                                                  const std::vector<ChatMessage>& messages,
                                                  const nlohmann::json& tools) const;

  const Config& config_;
};

}  // namespace Harness
