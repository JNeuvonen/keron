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
  int attempts = 1;      // passes over the model chain
  int retry_after_seconds = 0;  // from the response header, when the server said
};

// A 401 is a wrong key and a 400 is a malformed request: retrying either burns
// wall clock to fail the same way. Status 0 means the request never completed.
bool is_retryable(int status);

// Exponential, jittered so a chain of endpoints and concurrent agents do not
// retry in lockstep and collide on the same limit again. A server that told us
// when to come back beats us guessing.
int retry_delay_ms(int attempt, int retry_after_seconds, const Retry& retry);

// cpp-httplib wants a host and every route prefixed separately, so a base_url of
// https://api.example.com/v1 has to be split before it can be used.
struct BaseUrl {
  std::string host;
  std::string path_prefix;
};

BaseUrl split_base_url(const std::string& base_url);

// Named tools the config must declare and the harness implements, because they
// act on its own state and a subprocess cannot reach them. sleep is a timer;
// finish_task_and_quit stops the run. A consumer writes the description the model reads.
//
// Deliberately one list rather than names scattered through the source: adding
// one is a visible diff here, and a test pins the contents. load_config fails
// if either is missing. Anything a consumer could write as a subprocess does
// not belong.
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

  // One named endpoint rather than the chain. Summarizing a hundred thousand
  // tokens on the model doing the reasoning is waste, and an empty id means the
  // run's own chain.
  std::expected<ChatResponse, ProviderError> chat_with(const std::string& model_id,
                                                       const std::vector<ChatMessage>& messages,
                                                       const nlohmann::json& tools) const;

 private:
  std::expected<ChatResponse, ProviderError> chat_endpoint(const ModelEndpoint& model,
                                                          const std::vector<ChatMessage>& messages,
                                                          const nlohmann::json& tools) const;

  const Config& config_;
};

}  // namespace Harness
