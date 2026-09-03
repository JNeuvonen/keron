#include <harness/provider.h>

#include <httplib.h>

#include <algorithm>
#include <chrono>
#include <random>
#include <thread>

namespace Harness {
namespace {

// value() only falls back when the key is absent; providers send explicit nulls
// for fields they have nothing to say about.
std::string string_or_empty(const nlohmann::json& node, const char* key) {
  if (!node.contains(key) || !node.at(key).is_string()) return {};
  return node.at(key).get<std::string>();
}

nlohmann::json messages_to_json(const std::vector<ChatMessage>& messages) {
  nlohmann::json payload = nlohmann::json::array();
  for (const ChatMessage& message : messages) {
    nlohmann::json item{{"role", message.role}, {"content", message.content}};
    if (!message.tool_call_id.empty()) item["tool_call_id"] = message.tool_call_id;
    if (!message.tool_calls.empty()) {
      nlohmann::json calls = nlohmann::json::array();
      for (const ToolCall& call : message.tool_calls) {
        calls.push_back({{"id", call.id},
                         {"type", "function"},
                         {"function",
                          {{"name", call.name}, {"arguments", call.arguments.dump()}}}});
      }
      item["tool_calls"] = std::move(calls);
    }
    payload.push_back(std::move(item));
  }
  return payload;
}

}  // namespace

BaseUrl split_base_url(const std::string& base_url) {
  BaseUrl parts;
  const auto scheme_end = base_url.find("://");
  const auto search_from = scheme_end == std::string::npos ? 0 : scheme_end + 3;
  const auto path_start = base_url.find('/', search_from);
  if (path_start == std::string::npos) {
    parts.host = base_url;
  } else {
    parts.host = base_url.substr(0, path_start);
    parts.path_prefix = base_url.substr(path_start);
  }
  while (!parts.path_prefix.empty() && parts.path_prefix.back() == '/') {
    parts.path_prefix.pop_back();
  }
  return parts;
}

const std::vector<std::string>& harness_primitives() {
  static const std::vector<std::string> primitives{"sleep", "finish_task_and_quit"};
  return primitives;
}

nlohmann::json tool_schemas(const std::vector<ToolSpec>& tools) {
  nlohmann::json schemas = nlohmann::json::array();
  for (const ToolSpec& tool : tools) {
    nlohmann::json function{{"name", tool.name},
                            {"description", tool.description},
                            {"parameters", tool.input_schema}};
    if (tool.strict) function["strict"] = true;
    schemas.push_back({{"type", "function"}, {"function", std::move(function)}});
  }
  return schemas;
}

nlohmann::json build_request(const ModelEndpoint& model, const std::vector<ChatMessage>& messages,
                             const nlohmann::json& tools) {
  nlohmann::json body{{"model", model.wire_model_id}, {"messages", messages_to_json(messages)}};
  if (!tools.empty()) body["tools"] = tools;

  // Provider knobs last, so a config can override anything we chose — that is
  // what makes params the escape hatch instead of a field per vendor.
  for (const auto& [key, value] : model.params.items()) body[key] = value;
  return body;
}

std::expected<ChatResponse, ProviderError> parse_response(const std::string& body) {
  const auto document = nlohmann::json::parse(body, nullptr, false);
  if (document.is_discarded()) {
    return std::unexpected(ProviderError{"response is not JSON: " + body, {}, 0});
  }
  if (!document.contains("choices") || !document["choices"].is_array() ||
      document["choices"].empty()) {
    return std::unexpected(ProviderError{"response has no choices: " + body, {}, 0});
  }

  const auto& choice = document["choices"][0];
  const auto& message = choice.at("message");

  ChatResponse response;
  response.message.role = string_or_empty(message, "role");
  if (response.message.role.empty()) response.message.role = "assistant";
  response.message.content = string_or_empty(message, "content");
  response.message.reasoning_content = string_or_empty(message, "reasoning_content");

  if (message.contains("tool_calls") && message["tool_calls"].is_array()) {
    for (const auto& call : message["tool_calls"]) {
      // Arguments arrive as a JSON *string*, and a model that emits malformed
      // ones should be told so rather than crash the run.
      const std::string raw = call.at("function").value("arguments", "{}");
      auto arguments = nlohmann::json::parse(raw, nullptr, false);
      if (arguments.is_discarded()) arguments = nlohmann::json{{"__unparsed", raw}};
      response.message.tool_calls.push_back(ToolCall{call.value("id", ""),
                                                     call.at("function").value("name", ""),
                                                     std::move(arguments)});
    }
  }

  if (document.contains("usage") && document["usage"].is_object()) {
    response.input_tokens = document["usage"].value("prompt_tokens", std::int64_t{0});
    response.output_tokens = document["usage"].value("completion_tokens", std::int64_t{0});
  }
  response.finish_reason = string_or_empty(choice, "finish_reason");
  response.raw = document;
  return response;
}

std::expected<ChatResponse, ProviderError> Provider::chat_endpoint(const ModelEndpoint& model,
                                                          const std::vector<ChatMessage>& messages,
                                                          const nlohmann::json& tools) const {
  const BaseUrl url = split_base_url(model.base_url);
  httplib::Client client(url.host.c_str());

  // A timeout here is ours to set, unlike a tool's: this is our own call, and the
  // socket is the thing being waited on.
  client.set_connection_timeout(30, 0);
  client.set_read_timeout(600, 0);

  httplib::Headers headers;
  if (const auto key = config_.environment_value(model.api_key_env)) {
    headers.emplace("Authorization", "Bearer " + *key);
  }
  for (const auto& [name, value] : model.headers) headers.emplace(name, value);

  const nlohmann::json body = build_request(model, messages, tools);
  const auto response =
      client.Post((url.path_prefix + "/chat/completions").c_str(), headers,
                  body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace),
                  "application/json");

  if (!response) {
    return std::unexpected(
        ProviderError{"request failed: " + httplib::to_string(response.error()), model.id, 0});
  }
  if (response->status < 200 || response->status >= 300) {
    ProviderError error{response->body, model.id, response->status};
    const std::string header = response->get_header_value("Retry-After");
    if (!header.empty()) error.retry_after_seconds = std::atoi(header.c_str());
    return std::unexpected(error);
  }

  auto parsed = parse_response(response->body);
  if (!parsed) {
    return std::unexpected(ProviderError{parsed.error().message, model.id, response->status});
  }
  parsed->model_id = model.id;
  return parsed;
}

bool is_retryable(int status) {
  if (status == 0) return true;  // never completed
  if (status == 408 || status == 409 || status == 429) return true;
  return status >= 500 && status < 600;
}

int retry_delay_ms(int attempt, int retry_after_seconds, const Retry& retry) {
  if (retry_after_seconds > 0) {
    return std::min(retry_after_seconds * 1000, retry.max_delay_ms);
  }
  int delay = retry.base_delay_ms;
  for (int i = 1; i < attempt; ++i) {
    if (delay > retry.max_delay_ms / 2) break;
    delay *= 2;
  }
  delay = std::min(delay, retry.max_delay_ms);

  // Full jitter: anywhere in [0, delay]. Anything narrower still leaves callers
  // clustered around the same instant.
  static thread_local std::mt19937 rng{std::random_device{}()};
  return std::uniform_int_distribution<int>(0, delay)(rng);
}

std::expected<ChatResponse, ProviderError> Provider::chat_with(
    const std::string& model_id, const std::vector<ChatMessage>& messages,
    const nlohmann::json& tools) const {
  if (model_id.empty()) return chat(messages, tools);
  for (const ModelEndpoint& model : config_.models) {
    if (model.id == model_id) return chat_endpoint(model, messages, tools);
  }
  return std::unexpected(ProviderError{"no such model: " + model_id, model_id, 0});
}

// One pass over the chain, first success wins. The list is a preference order, so
// a 429 on the preferred model should try the cheaper sibling immediately rather
// than sleep — that is what a fallback is for. Only when every endpoint failed
// transiently is there anything to wait for.
std::expected<ChatResponse, ProviderError> Provider::chat(const std::vector<ChatMessage>& messages,
                                                          const nlohmann::json& tools) const {
  const Retry& retry = config_.retry;
  ProviderError last{"no models configured", {}, 0, 1};
  int slept_ms = 0;

  for (int attempt = 1; attempt <= std::max(1, retry.attempts); ++attempt) {
    bool worth_retrying = false;
    int retry_after = 0;

    for (const ModelEndpoint& model : config_.models) {
      auto response = chat_endpoint(model, messages, tools);
      if (response) {
        response->attempts = attempt;
        return response;
      }
      last = response.error();
      last.attempts = attempt;
      if (is_retryable(last.status)) {
        worth_retrying = true;
        retry_after = std::max(retry_after, last.retry_after_seconds);
      }
    }

    // Every failure was permanent: another pass fails identically, slower.
    if (!worth_retrying || attempt == retry.attempts) break;

    const int delay = retry_delay_ms(attempt, retry_after, retry);
    if (slept_ms + delay > retry.max_total_delay_ms) break;
    slept_ms += delay;
    std::this_thread::sleep_for(std::chrono::milliseconds(delay));
  }
  return std::unexpected(last);
}

}  // namespace Harness
