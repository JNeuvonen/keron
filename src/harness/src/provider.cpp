#include <harness/provider.h>

#include <httplib.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <random>
#include <sstream>

namespace Harness {
namespace {

// value() only falls back when the key is absent; providers send explicit nulls
// for fields they have nothing to say about.
std::string string_or_empty(const nlohmann::json& node, const char* key) {
  if (!node.contains(key) || !node.at(key).is_string()) return {};
  return node.at(key).get<std::string>();
}

std::string base64(const std::string& bytes) {
  static constexpr char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((bytes.size() + 2) / 3 * 4);
  std::size_t i = 0;
  for (; i + 2 < bytes.size(); i += 3) {
    const auto n = (static_cast<unsigned char>(bytes[i]) << 16) |
                   (static_cast<unsigned char>(bytes[i + 1]) << 8) |
                   static_cast<unsigned char>(bytes[i + 2]);
    for (int shift : {18, 12, 6, 0}) out += kAlphabet[(n >> shift) & 63];
  }
  if (i < bytes.size()) {
    unsigned n = static_cast<unsigned char>(bytes[i]) << 16;
    if (i + 1 < bytes.size()) n |= static_cast<unsigned char>(bytes[i + 1]) << 8;
    out += kAlphabet[(n >> 18) & 63];
    out += kAlphabet[(n >> 12) & 63];
    out += i + 1 < bytes.size() ? kAlphabet[(n >> 6) & 63] : '=';
    out += '=';
  }
  return out;
}

// A picture that vanished since its tool answered becomes a note, not a failed
// request: the conversation stays valid and the model learns what it is missing.
nlohmann::json content_with_images(const ChatMessage& message) {
  nlohmann::json parts = nlohmann::json::array({{{"type", "text"}, {"text", message.content}}});
  for (const std::string& path : message.images) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
      parts.push_back({{"type", "text"}, {"text", "[image unavailable: " + path + "]"}});
      continue;
    }
    const std::string bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    parts.push_back({{"type", "image_url"},
                     {"image_url",
                      {{"url", "data:" + image_media_type(path) + ";base64," + base64(bytes)}}}});
  }
  return parts;
}

nlohmann::json messages_to_json(const std::vector<ChatMessage>& messages) {
  nlohmann::json payload = nlohmann::json::array();
  for (const ChatMessage& message : messages) {
    nlohmann::json item{{"role", message.role}, {"content", message.content}};
    if (!message.images.empty()) item["content"] = content_with_images(message);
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

std::string image_media_type(const std::filesystem::path& path) {
  std::string extension = path.extension().string();
  std::transform(extension.begin(), extension.end(), extension.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (extension == ".png") return "image/png";
  if (extension == ".jpg" || extension == ".jpeg") return "image/jpeg";
  if (extension == ".webp") return "image/webp";
  if (extension == ".gif") return "image/gif";
  return {};
}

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
  // Streamed only so the time to the first token can be measured; the stream is
  // folded back into one response before anything reads it.
  body["stream"] = true;
  body["stream_options"] = {{"include_usage", true}};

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
    const auto& usage = document["usage"];
    if (usage.contains("prompt_tokens_details") && usage["prompt_tokens_details"].is_object()) {
      response.cached_input_tokens =
          usage["prompt_tokens_details"].value("cached_tokens", std::int64_t{0});
    }
  }
  response.finish_reason = string_or_empty(choice, "finish_reason");
  response.raw = document;
  return response;
}

namespace {

std::optional<nlohmann::json> sse_data(std::string_view line) {
  if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
  if (!line.starts_with("data:")) return std::nullopt;
  line.remove_prefix(5);
  while (!line.empty() && line.front() == ' ') line.remove_prefix(1);
  if (line == "[DONE]") return std::nullopt;
  auto chunk = nlohmann::json::parse(line, nullptr, false);
  if (chunk.is_discarded() || !chunk.is_object()) return std::nullopt;
  return chunk;
}

bool is_stream(const std::string& body) {
  auto start = body.find_first_not_of(" \t\r\n");
  // A provider may open with SSE comments such as ": keepalive".
  while (start != std::string::npos && body[start] == ':') {
    const auto end = body.find('\n', start);
    start = end == std::string::npos ? end : body.find_first_not_of(" \t\r\n", end);
  }
  return start != std::string::npos && body.compare(start, 5, "data:") == 0;
}

}  // namespace

bool carries_first_token(std::string_view line) {
  const auto chunk = sse_data(line);
  if (!chunk || !chunk->contains("choices") || !(*chunk)["choices"].is_array()) return false;
  for (const auto& choice : (*chunk)["choices"]) {
    if (!choice.contains("delta") || !choice["delta"].is_object()) continue;
    const auto& delta = choice["delta"];
    for (const char* key : {"content", "reasoning_content", "reasoning"}) {
      if (!string_or_empty(delta, key).empty()) return true;
    }
    if (delta.contains("tool_calls") && delta["tool_calls"].is_array() && !delta["tool_calls"].empty()) {
      return true;
    }
  }
  return false;
}

std::string assemble_stream(const std::string& body) {
  if (!is_stream(body)) return body;
  std::string content;
  std::string reasoning;
  std::string finish_reason;
  std::map<int, nlohmann::json> calls;
  nlohmann::json usage;
  nlohmann::json document = nlohmann::json::object();

  std::istringstream lines(body);
  std::string line;
  while (std::getline(lines, line)) {
    const auto chunk = sse_data(line);
    if (!chunk) continue;
    for (const char* key : {"id", "model", "created"}) {
      if (chunk->contains(key) && !document.contains(key)) document[key] = (*chunk)[key];
    }
    if (chunk->contains("usage") && (*chunk)["usage"].is_object()) usage = (*chunk)["usage"];
    if (!chunk->contains("choices") || !(*chunk)["choices"].is_array()) continue;
    for (const auto& choice : (*chunk)["choices"]) {
      if (!string_or_empty(choice, "finish_reason").empty()) {
        finish_reason = string_or_empty(choice, "finish_reason");
      }
      if (!choice.contains("delta") || !choice["delta"].is_object()) continue;
      const auto& delta = choice["delta"];
      content += string_or_empty(delta, "content");
      reasoning += string_or_empty(delta, "reasoning_content");
      reasoning += string_or_empty(delta, "reasoning");
      if (!delta.contains("tool_calls") || !delta["tool_calls"].is_array()) continue;
      for (const auto& part : delta["tool_calls"]) {
        nlohmann::json& call = calls[part.value("index", 0)];
        if (call.is_null()) {
          call = {{"id", ""}, {"type", "function"}, {"function", {{"name", ""}, {"arguments", ""}}}};
        }
        if (!string_or_empty(part, "id").empty()) call["id"] = string_or_empty(part, "id");
        if (part.contains("function") && part["function"].is_object()) {
          const auto& function = part["function"];
          call["function"]["name"] =
              call["function"]["name"].get<std::string>() + string_or_empty(function, "name");
          call["function"]["arguments"] =
              call["function"]["arguments"].get<std::string>() + string_or_empty(function, "arguments");
        }
      }
    }
  }

  nlohmann::json message{{"role", "assistant"}, {"content", content}};
  if (!reasoning.empty()) message["reasoning_content"] = reasoning;
  if (!calls.empty()) {
    message["tool_calls"] = nlohmann::json::array();
    for (auto& [index, call] : calls) message["tool_calls"].push_back(std::move(call));
  }
  document["choices"] = nlohmann::json::array(
      {{{"index", 0}, {"message", std::move(message)}, {"finish_reason", finish_reason}}});
  if (!usage.is_null()) document["usage"] = usage;
  return document.dump();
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
  httplib::Request request;
  request.method = "POST";
  request.path = url.path_prefix + "/chat/completions";
  request.headers = headers;
  request.set_header("Content-Type", "application/json");
  request.body = body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);

  const auto started = std::chrono::steady_clock::now();
  const auto since_start = [&started] {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 started)
        .count();
  };
  std::string received;
  std::size_t scanned = 0;
  std::int64_t first_token_ms = -1;
  request.content_receiver = [&](const char* data, std::size_t length, std::uint64_t, std::uint64_t) {
    received.append(data, length);
    for (std::size_t end; first_token_ms < 0 && (end = received.find('\n', scanned)) != std::string::npos;
         scanned = end + 1) {
      if (carries_first_token(std::string_view(received).substr(scanned, end - scanned))) {
        first_token_ms = since_start();
      }
    }
    return true;
  };
  const auto response = client.send(request);
  const std::int64_t duration_ms = since_start();

  if (!response) {
    return std::unexpected(
        ProviderError{"request failed: " + httplib::to_string(response.error()), model.id, 0});
  }
  if (response->status < 200 || response->status >= 300) {
    ProviderError error{received, model.id, response->status};
    const std::string header = response->get_header_value("Retry-After");
    if (!header.empty()) error.retry_after_seconds = std::atoi(header.c_str());
    return std::unexpected(error);
  }

  auto parsed = parse_response(assemble_stream(received));
  if (!parsed) {
    return std::unexpected(ProviderError{parsed.error().message, model.id, response->status});
  }
  parsed->model_id = model.id;
  parsed->first_token_ms = first_token_ms;
  parsed->duration_ms = duration_ms;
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

// One call to the one model. Retrying is the agent's business: a provider that
// sleeps holds a pool worker and freezes the agent's subtree, and a call asleep is
// invisible to the run's wall-clock budget.
std::expected<ChatResponse, ProviderError> Provider::chat(const std::vector<ChatMessage>& messages,
                                                          const nlohmann::json& tools) const {
  return chat_endpoint(config_.model, messages, tools);
}


}  // namespace Harness
