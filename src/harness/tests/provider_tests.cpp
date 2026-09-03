#include <harness/provider.h>

#include <httplib.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <thread>

#include "check.h"

using namespace Harness;

namespace {

std::filesystem::path fixtures() { return std::filesystem::path(FIXTURE_DIR); }

Config load() {
  auto config = load_config(fixtures() / "config.json");
  if (!config) {
    check::expect(false, "fixture config: " + config.error().message);
    return Config{};
  }
  return *config;
}

void a_base_url_splits_into_host_and_prefix() {
  const BaseUrl versioned = split_base_url("https://api.example.com/v1");
  check::expect_eq(versioned.host, std::string("https://api.example.com"), "host");
  check::expect_eq(versioned.path_prefix, std::string("/v1"), "prefix");

  const BaseUrl bare = split_base_url("http://localhost:8000");
  check::expect_eq(bare.host, std::string("http://localhost:8000"), "host without a path");
  check::expect_eq(bare.path_prefix, std::string(""), "and no prefix");

  // A trailing slash would otherwise produce //chat/completions.
  const BaseUrl trailing = split_base_url("https://api.example.com/v1/");
  check::expect_eq(trailing.path_prefix, std::string("/v1"), "trailing slash is dropped");
}

void the_request_carries_the_wire_name_and_provider_params() {
  ModelEndpoint model;
  model.wire_model_id = "gpt-4o";
  model.params = nlohmann::json{{"reasoning_effort", "high"}, {"temperature", 0.2}};

  const std::vector<ChatMessage> messages{ChatMessage{"user", "hello", {}, {}, {}}};
  const nlohmann::json body = build_request(model, messages, nlohmann::json::array());

  check::expect_eq(body.at("model").get<std::string>(), std::string("gpt-4o"),
                   "the wire name goes on the wire, not our id");
  check::expect_eq(body.at("messages").size(), std::size_t{1}, "messages serialize");
  check::expect(!body.contains("tools"), "an empty tool list is omitted rather than sent empty");
  check::expect_eq(body.at("reasoning_effort").get<std::string>(), std::string("high"),
                   "params land at the top level, which is why no vendor field is needed");
  check::expect(body.at("temperature").get<double>() > 0.1, "and all of them, not just the first");
}

void tool_schemas_use_the_function_shape() {
  const Config config = load();
  const nlohmann::json schemas = tool_schemas(config.tools);
  check::expect(schemas.is_array() && !schemas.empty(), "one entry per tool");
  if (schemas.empty()) return;
  const auto& first = schemas[0];
  check::expect_eq(first.at("type").get<std::string>(), std::string("function"), "type");
  check::expect(first.at("function").contains("name"), "name");
  check::expect(first.at("function").contains("parameters"),
                "the schema is sent as parameters, which is what the wire calls it");
}

// The invariant, as a test rather than a paragraph: what the model is offered is
// exactly what the config declared, with nothing added. Required primitives are
// in the config, not injected.
void the_harness_offers_only_declared_tools() {
  Config empty;
  const nlohmann::json empty_schemas = tool_schemas(empty.tools);
  check::expect_eq(empty_schemas.size(), std::size_t{0}, "no tools means no schemas");

  const Config config = load();
  const nlohmann::json schemas = tool_schemas(config.tools);
  check::expect_eq(schemas.size(), config.tools.size(), "declared tools, nothing extra");

  std::vector<std::string> offered;
  for (const auto& schema : schemas) offered.push_back(schema.at("function").at("name"));
  for (const ToolSpec& tool : config.tools) {
    check::expect(std::find(offered.begin(), offered.end(), tool.name) != offered.end(),
                  "every declared tool is offered: " + tool.name);
  }

  check::expect_eq(harness_primitives().size(), std::size_t{2}, "sleep and finish_task_and_quit");
  check::expect_eq(harness_primitives()[0], std::string("sleep"), "named sleep");
  check::expect_eq(harness_primitives()[1], std::string("finish_task_and_quit"), "named finish_task_and_quit");
  for (const std::string& primitive : harness_primitives()) {
    check::expect(config.find_tool(primitive) != nullptr,
                  "every primitive is declared: " + primitive);
  }
  check::expect(std::find(offered.begin(), offered.end(), "bash") == offered.end(),
                "bash is not a primitive — a consumer could write it as a subprocess");
}

void a_response_parses_into_tool_calls_and_usage() {
  const std::string body = R"({
    "model": "gpt-4o",
    "choices": [{
      "finish_reason": "tool_calls",
      "message": {
        "role": "assistant",
        "content": null,
        "tool_calls": [{
          "id": "call_1",
          "type": "function",
          "function": {"name": "echo", "arguments": "{\"value\": 42}"}
        }]
      }
    }],
    "usage": {"prompt_tokens": 120, "completion_tokens": 8}
  })";

  const auto response = parse_response(body);
  check::expect(response.has_value(), "a well-formed response parses");
  if (!response) return;

  check::expect_eq(response->message.tool_calls.size(), std::size_t{1}, "one tool call");
  check::expect_eq(response->message.tool_calls[0].name, std::string("echo"), "its name");
  check::expect_eq(response->message.tool_calls[0].arguments.at("value").get<int>(), 42,
                   "arguments arrive as a JSON string and are parsed");
  check::expect_eq(response->input_tokens, std::int64_t{120},
                   "usage comes from the provider, which is what enforces the limit");
  check::expect_eq(response->finish_reason, std::string("tool_calls"), "finish reason");
  // content was explicitly null, not absent.
  check::expect_eq(response->message.content, std::string(""), "a null content is not a crash");
  check::expect(!response->raw.empty(), "and the whole response is kept verbatim");
}

void a_malformed_response_is_an_error_not_a_crash() {
  check::expect(!parse_response("not json").has_value(), "non-JSON");
  check::expect(!parse_response(R"({"choices": []})").has_value(), "no choices");

  // A model emitting unparseable arguments must not take the run down.
  const auto broken = parse_response(R"({"choices":[{"message":{"role":"assistant",
      "tool_calls":[{"id":"c","type":"function",
      "function":{"name":"t","arguments":"{not json"}}]}}]})");
  check::expect(broken.has_value(), "malformed tool arguments still parse the response");
  if (broken) {
    check::expect(broken->message.tool_calls[0].arguments.contains("__unparsed"),
                  "with the raw text preserved so the model can be told what it sent");
  }
}

// End to end against a real socket, so the request shape and the fallback chain
// are exercised rather than described.
void the_chain_falls_through_to_the_next_endpoint() {
  httplib::Server server;
  std::string seen_body;
  std::string seen_auth;
  server.Post("/v1/chat/completions", [&](const httplib::Request& req, httplib::Response& res) {
    seen_body = req.body;
    seen_auth = req.get_header_value("Authorization");
    res.set_content(R"({"choices":[{"message":{"role":"assistant","content":"pong"}}],
                        "usage":{"prompt_tokens":7,"completion_tokens":1}})",
                    "application/json");
  });

  const int port = server.bind_to_any_port("127.0.0.1");
  std::thread serving([&] { server.listen_after_bind(); });

  Config config = load();
  ModelEndpoint dead;
  dead.id = "dead";
  dead.base_url = "http://127.0.0.1:1";  // nothing listens here
  dead.wire_model_id = "dead-model";
  dead.api_key_env = "HARNESS_TEST_KEY";
  dead.context_tokens = 1000;

  ModelEndpoint live;
  live.id = "live";
  live.base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1";
  live.wire_model_id = "live-model";
  live.api_key_env = "HARNESS_TEST_KEY";
  live.context_tokens = 1000;

  config.models = {dead, live};
  config.retry.attempts = 1;  // this case is about the chain, not about retrying
  const Provider provider{config};
  const auto response = provider.chat({ChatMessage{"user", "ping", {}, {}, {}}},
                                      nlohmann::json::array());

  server.stop();
  serving.join();

  check::expect(response.has_value(), "the second endpoint answered after the first refused");
  if (response) {
    check::expect_eq(response->message.content, std::string("pong"), "content");
    check::expect_eq(response->model_id, std::string("live"),
                     "and the transcript records which endpoint answered");
    check::expect_eq(response->input_tokens, std::int64_t{7}, "usage");
  }
  check::expect(seen_auth.find("Bearer") != std::string::npos,
                "the key was sent, resolved from the environment rather than the config");
  check::expect(seen_body.find("live-model") != std::string::npos, "as was the wire model name");
}

void every_endpoint_failing_reports_the_last_one() {
  Config config = load();
  ModelEndpoint dead;
  dead.id = "only";
  dead.base_url = "http://127.0.0.1:1";
  dead.wire_model_id = "m";
  dead.api_key_env = "HARNESS_TEST_KEY";
  dead.context_tokens = 1000;
  config.models = {dead};
  config.retry.attempts = 1;

  const auto response = Provider{config}.chat({ChatMessage{"user", "x", {}, {}, {}}},
                                              nlohmann::json::array());
  check::expect(!response.has_value(), "a dead endpoint is an error");
  if (!response) {
    check::expect_eq(response.error().model_id, std::string("only"), "naming which one");
    check::expect(!response.error().message.empty(), "and why");
  }
}

}  // namespace

// The table, directly. A 401 is a wrong key and a 400 is a malformed request:
// another pass fails identically, only slower.
void only_transient_failures_are_retried() {
  check::expect(is_retryable(0), "a request that never completed");
  check::expect(is_retryable(429), "rate limited");
  check::expect(is_retryable(500) && is_retryable(503), "server errors");
  check::expect(is_retryable(408) && is_retryable(409), "timeout and conflict");

  check::expect(!is_retryable(400), "a malformed request is ours to fix");
  check::expect(!is_retryable(401), "a wrong key will still be wrong");
  check::expect(!is_retryable(404), "so will a wrong model id");
  check::expect(!is_retryable(200), "and success is not a failure");
}

void the_delay_grows_stays_bounded_and_is_jittered() {
  Retry retry;
  retry.base_delay_ms = 100;
  retry.max_delay_ms = 1000;

  // Jitter means asserting on the envelope, not on a value.
  for (int attempt = 1; attempt <= 6; ++attempt) {
    for (int i = 0; i < 20; ++i) {
      const int delay = retry_delay_ms(attempt, 0, retry);
      check::expect(delay >= 0 && delay <= retry.max_delay_ms, "always inside the cap");
    }
  }

  int early_max = 0, late_max = 0;
  for (int i = 0; i < 200; ++i) {
    early_max = std::max(early_max, retry_delay_ms(1, 0, retry));
    late_max = std::max(late_max, retry_delay_ms(5, 0, retry));
  }
  check::expect(late_max > early_max, "later passes wait longer");

  // Two callers must not come back at the same instant, or they collide again.
  bool differed = false;
  for (int i = 0; i < 50 && !differed; ++i) {
    differed = retry_delay_ms(4, 0, retry) != retry_delay_ms(4, 0, retry);
  }
  check::expect(differed, "and not in lockstep with each other");

  // A server that told us when to come back beats us guessing.
  check::expect_eq(retry_delay_ms(1, 2, retry), 1000, "Retry-After wins, clamped to the cap");
}

// Serves a canned sequence of statuses, so the loop is exercised rather than
// described.
struct FlakyEndpoint {
  httplib::Server server;
  std::vector<int> statuses;
  std::atomic<int> seen{0};
  int port = 0;
  std::thread thread;

  explicit FlakyEndpoint(std::vector<int> plan) : statuses(std::move(plan)) {
    server.Post("/v1/chat/completions", [this](const httplib::Request&, httplib::Response& res) {
      const int i = seen.fetch_add(1);
      const int status = i < static_cast<int>(statuses.size()) ? statuses[i] : 200;
      if (status == 200) {
        res.set_content(R"({"choices":[{"message":{"role":"assistant","content":"ok"}}]})",
                        "application/json");
        return;
      }
      res.status = status;
      res.set_content("busy", "text/plain");
    });
    port = server.bind_to_any_port("127.0.0.1");
    thread = std::thread([this] { server.listen_after_bind(); });
  }
  ~FlakyEndpoint() {
    server.stop();
    thread.join();
  }
};

Config retry_config(int port, int attempts) {
  Config config = load();
  ModelEndpoint endpoint;
  endpoint.id = "flaky";
  endpoint.base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1";
  endpoint.wire_model_id = "m";
  endpoint.api_key_env = "HARNESS_TEST_KEY";
  endpoint.context_tokens = 10000;
  config.models = {endpoint};
  config.retry.attempts = attempts;
  config.retry.base_delay_ms = 1;
  config.retry.max_delay_ms = 2;
  return config;
}

void a_rate_limit_is_survived() {
  FlakyEndpoint endpoint({429, 429, 200});
  const Config config = retry_config(endpoint.port, 5);

  const auto response = Provider{config}.chat({ChatMessage{"user", "hi", {}, {}, {}}},
                                              nlohmann::json::array());
  check::expect(response.has_value(), "two rate limits did not end the run");
  if (response) {
    check::expect_eq(response->attempts, 3, "it took three passes");
    check::expect_eq(response->message.content, std::string("ok"), "and got the answer");
  }
  check::expect_eq(endpoint.seen.load(), 3, "the endpoint saw exactly three requests");
}

void a_wrong_key_is_not_retried() {
  FlakyEndpoint endpoint({401, 401, 200});
  const Config config = retry_config(endpoint.port, 5);

  const auto response = Provider{config}.chat({ChatMessage{"user", "hi", {}, {}, {}}},
                                              nlohmann::json::array());
  check::expect(!response.has_value(), "a wrong key fails");
  if (!response) {
    check::expect_eq(response.error().status, 401, "as a 401");
    check::expect_eq(response.error().attempts, 1, "after exactly one attempt");
  }
  check::expect_eq(endpoint.seen.load(), 1, "the endpoint was asked once, not five times");
}

void attempts_are_bounded() {
  FlakyEndpoint endpoint({503, 503, 503, 503, 503, 503, 503});
  const Config config = retry_config(endpoint.port, 3);

  const auto response = Provider{config}.chat({ChatMessage{"user", "hi", {}, {}, {}}},
                                              nlohmann::json::array());
  check::expect(!response.has_value(), "a permanently sick endpoint still fails");
  check::expect_eq(endpoint.seen.load(), 3, "after exactly the configured number of passes");
  if (!response) check::expect_eq(response.error().attempts, 3, "reported as three");
}

// The list is a preference order, so a busy favourite should reach the sibling
// now rather than sleep first.
void a_busy_endpoint_falls_through_before_it_waits() {
  FlakyEndpoint busy({429, 429, 429});
  FlakyEndpoint healthy({200});

  Config config = retry_config(busy.port, 3);
  ModelEndpoint second = config.models.front();
  second.id = "healthy";
  second.base_url = "http://127.0.0.1:" + std::to_string(healthy.port) + "/v1";
  config.models.push_back(second);

  const auto response = Provider{config}.chat({ChatMessage{"user", "hi", {}, {}, {}}},
                                              nlohmann::json::array());
  check::expect(response.has_value(), "the sibling answered");
  if (response) {
    check::expect_eq(response->model_id, std::string("healthy"), "naming which one");
    check::expect_eq(response->attempts, 1, "on the first pass, without sleeping");
  }
}

int main() {
  ::setenv("HARNESS_TEST_ALLOWED", "visible", 1);
  ::setenv("HARNESS_TEST_KEY", "not-a-real-key", 1);
  ::setenv("HARNESS_HOME", (std::filesystem::path(FIXTURE_DIR) / "harness_home").c_str(), 1);

  a_base_url_splits_into_host_and_prefix();
  the_request_carries_the_wire_name_and_provider_params();
  tool_schemas_use_the_function_shape();
  the_harness_offers_only_declared_tools();
  a_response_parses_into_tool_calls_and_usage();
  a_malformed_response_is_an_error_not_a_crash();
  the_chain_falls_through_to_the_next_endpoint();
  every_endpoint_failing_reports_the_last_one();
  only_transient_failures_are_retried();
  the_delay_grows_stays_bounded_and_is_jittered();
  a_rate_limit_is_survived();
  a_wrong_key_is_not_retried();
  attempts_are_bounded();
  a_busy_endpoint_falls_through_before_it_waits();
  return check::report("provider");
}
