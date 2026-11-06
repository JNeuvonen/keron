#include <harness/agent.h>
#include <harness/agentic_loop.h>
#include <harness/inbox.h>
#include <harness/provider.h>
#include <harness/time.h>
#include <harness/usage_ledger.h>

#include <httplib.h>

#include <algorithm>
#include <atomic>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include "check.h"

using namespace Harness;

namespace {

std::filesystem::path fixtures() { return std::filesystem::path(FIXTURE_DIR); }

Config load_into_temp_home() {
  auto loaded = load_config(fixtures() / "config.json", fixtures() / "harness_home");
  if (!loaded) {
    check::expect(false, "fixture config: " + loaded.error().message);
    return Config{};
  }
  static int n = 0;
  loaded->home = std::filesystem::temp_directory_path() / "genericharness_agent_tests" /
                 std::to_string(++n);
  std::filesystem::remove_all(loaded->home);
  std::filesystem::create_directories(loaded->home);
  return *loaded;
}

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::vector<nlohmann::json> read_jsonl(const std::filesystem::path& path) {
  std::ifstream in(path);
  std::vector<nlohmann::json> records;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    records.push_back(nlohmann::json::parse(line));
  }
  return records;
}

std::vector<nlohmann::json> ledger_lines(const std::filesystem::path& home) {
  std::vector<nlohmann::json> lines;
  if (!std::filesystem::exists(home / "usage")) return lines;
  for (const auto& file : std::filesystem::directory_iterator(home / "usage")) {
    for (auto& line : read_jsonl(file.path())) lines.push_back(std::move(line));
  }
  return lines;
}

std::filesystem::path transcript_path(const Agent& agent) {
  return agent.run_dir() / "transcript.jsonl";
}

void wait_until_idle(const Agent& agent) {
  for (int i = 0; i < 200; ++i) {
    if (!agent.step_in_progress()) {
      AgenticLoop::instance().wait_log_writes();
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check::expect(false, "agent did not finish");
}

void run_until_stop(Agent& agent) {
  for (int i = 0; i < 400; ++i) {
    if (agent.halted()) {
      AgenticLoop::instance().wait_log_writes();
      return;
    }
    agent.schedule_step();
    wait_until_idle(agent);
  }
  check::expect(false, "agent did not stop");
}

std::string tool_reply(const std::string& calls_json) {
  return std::string(R"({"choices":[{"finish_reason":"tool_calls","message":{"role":"assistant",)") +
         R"("content":null,"tool_calls":)" + calls_json +
         R"(}}],"usage":{"prompt_tokens":1,"completion_tokens":1}})";
}

std::string echo_call(const std::string& id, int x) {
  return R"({"id":")" + id +
         R"(","type":"function","function":{"name":"echo","arguments":"{\"x\":)" +
         std::to_string(x) + R"(}"}})";
}

std::string call(const std::string& id, const std::string& name) {
  return R"({"id":")" + id + R"(","type":"function","function":{"name":")" + name +
         R"(","arguments":"{}"}})";
}

std::string text_reply(const std::string& text) {
  return std::string(R"({"choices":[{"finish_reason":"stop","message":{"role":"assistant",)") +
         R"("content":")" + text + R"("}}],"usage":{"prompt_tokens":1,"completion_tokens":1}})";
}

std::string finish_task_and_quit_reply() {
  return tool_reply(
      R"([{"id":"done","type":"function","function":{"name":"finish_task_and_quit","arguments":"{}"}}])");
}

struct ScriptedModel {
  httplib::Server server;
  std::vector<std::string> replies;
  std::vector<std::string> requests;
  std::size_t next = 0;
  std::atomic<std::size_t> served{0};
  std::thread serving;
  int port = 0;

  explicit ScriptedModel(std::vector<std::string> bodies) : replies(std::move(bodies)) {
    server.Post("/v1/chat/completions", [this](const httplib::Request& req, httplib::Response& res) {
      requests.push_back(req.body);
      ++served;
      const std::string body = next < replies.size() ? replies[next++] : finish_task_and_quit_reply();
      res.set_content(body, "application/json");
    });
    port = server.bind_to_any_port("127.0.0.1");
    serving = std::thread([this] { server.listen_after_bind(); });
  }

  ~ScriptedModel() {
    server.stop();
    if (serving.joinable()) serving.join();
  }

  void point(Config& config) const {
    config.model.base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1";
  }
};

void flush_logs() { AgenticLoop::instance().wait_log_writes(); }

void the_constructor_writes_header_system_and_user_once() {
  const Config config = load_into_temp_home();
  const Agent agent(config, config.agent_role, "do the thing");
  flush_logs();

  check::expect_eq(agent.run_dir().parent_path().filename().string(), config.agent_role,
                   "runs are grouped by role");
  check::expect_eq(agent.run_dir().parent_path().parent_path().filename().string(), std::string("runs"),
                   "under the home's runs directory");
  check::expect(std::filesystem::is_regular_file(transcript_path(agent)),
                "transcript.jsonl is created before any model call");

  const auto records = read_jsonl(transcript_path(agent));
  check::expect_eq(records.size(), std::size_t{3}, "header, system, user");
  if (records.size() < 3) return;

  check::expect_eq(records[0].at("type").get<std::string>(), std::string("header"), "header first");
  check::expect_eq(records[0].at("role").get<std::string>(), config.agent_role, "role in header");
  check::expect_eq(records[1].at("type").get<std::string>(), std::string("message"), "system");
  check::expect_eq(records[1].at("role").get<std::string>(), std::string("system"), "system role");
  check::expect_eq(records[2].at("type").get<std::string>(), std::string("message"), "user");
  check::expect_eq(records[2].at("role").get<std::string>(), std::string("user"), "user role");
  check::expect_eq(records[2].at("content").get<std::string>(), std::string("do the thing"),
                   "the task is the first user message");

  std::int64_t previous_ts = 0;
  for (const auto& record : records) {
    check::expect(record.contains("ts"), "every record is stamped");
    if (!record.contains("ts")) continue;
    const auto ts = record.at("ts").get<std::int64_t>();
    check::expect(ts > 1'700'000'000'000, "ts is unix milliseconds UTC");
    check::expect(ts >= previous_ts, "records are stamped in order");
    previous_ts = ts;
  }

  int systems = 0;
  for (const auto& record : records) {
    if (record.value("type", "") == "message" && record.value("role", "") == "system") ++systems;
  }
  check::expect_eq(systems, 1, "system content appears once");
}

void a_failed_step_appends_without_rewriting_the_prefix() {
  const Config config = load_into_temp_home();
  Agent agent(config, config.agent_role, "do the thing");
  flush_logs();
  const std::string prefix = read_file(transcript_path(agent));
  check::expect(!prefix.empty(), "constructor wrote a prefix");

  agent.schedule_step();
  wait_until_idle(agent);

  const std::string after = read_file(transcript_path(agent));
  check::expect(after.size() > prefix.size(), "the step appended");
  check::expect(after.compare(0, prefix.size(), prefix) == 0,
                "the original lines are byte-identical");

  const auto records = read_jsonl(transcript_path(agent));
  check::expect(records.size() >= 5, "prefix plus turn and stop");
  bool saw_error_turn = false;
  bool saw_stop = false;
  std::int64_t previous_ts = 0;
  for (const auto& record : records) {
    check::expect(record.contains("ts"), "every record is stamped");
    if (record.contains("ts")) {
      const auto ts = record.at("ts").get<std::int64_t>();
      check::expect(ts >= previous_ts, "records are stamped in order");
      previous_ts = ts;
    }
    if (record.value("type", "") == "turn" && record.contains("error")) saw_error_turn = true;
    if (record.value("type", "") == "stop" &&
        record.value("reason", "").starts_with("provider_error")) {
      saw_stop = true;
      // The reason is what main prints and what a scheduler reads, so it has to
      // say which endpoint failed and how, not just that something did.
      check::expect(record.value("reason", "").find("attempt") != std::string::npos,
                    "the stop reason says how many attempts were made");
    }
  }
  check::expect(saw_error_turn, "a failed call is a turn with error");
  check::expect(saw_stop, "and a provider_error stop");
  check::expect(agent.halted(), "the agent stops once its attempts are spent");
}

void the_prefix_reconstructs_what_the_model_would_see() {
  const Config config = load_into_temp_home();
  Agent agent(config, config.agent_role, "do the thing");
  flush_logs();

  agent.schedule_step();
  wait_until_idle(agent);

  const auto records = read_jsonl(transcript_path(agent));
  check::expect(!records.empty(), "the transcript has records");
  if (records.empty()) return;

  check::expect_eq(records[0].at("type").get<std::string>(), std::string("header"),
                   "header is first");
  const nlohmann::json tools = records[0].at("tools");

  nlohmann::json messages = nlohmann::json::array();
  bool found_turn = false;
  for (std::size_t i = 1; i < records.size(); ++i) {
    if (records[i].value("type", "") == "turn") {
      found_turn = true;
      break;
    }
    if (records[i].value("type", "") != "message") continue;
    nlohmann::json message = records[i];
    message.erase("type");
    message.erase("ts");
    messages.push_back(std::move(message));
  }
  check::expect(found_turn, "a turn marks what had been sent");

  const ModelEndpoint* model = &config.model;
  check::expect(model != nullptr, "the fixture has a model");
  if (model == nullptr) return;

  const nlohmann::json body = build_request(*model, agent.transcript(), tool_schemas(config.tools));
  check::expect_eq(body.at("messages"), messages,
                   "messages above the turn are what build_request would send");
  check::expect_eq(body.at("tools"), tools, "and the header tools are the same envelope");
}

void logging_off_creates_no_run_directory() {
  Config config = load_into_temp_home();
  config.logging = false;
  Agent agent(config, config.agent_role, "do the thing");
  flush_logs();

  check::expect(!agent.halted(), "turning logging off is not a failure");
  check::expect(!std::filesystem::exists(transcript_path(agent)),
                "no transcript.jsonl is written");
  check::expect(!std::filesystem::exists(agent.run_dir()),
                "and the run directory is not created");
  check::expect_eq(agent.transcript().size(), std::size_t{2},
                   "the in-memory transcript is still built");

  agent.schedule_step();
  wait_until_idle(agent);

  check::expect(agent.halted(), "the dead endpoint still stops the run");
  check::expect(!std::filesystem::exists(agent.run_dir()),
                "a step still writes nothing");
}

void an_echo_tool_call_runs_the_fixture_script() {
  ScriptedModel model({tool_reply("[" + echo_call("c1", 1) + "]"), finish_task_and_quit_reply()});
  Config config = load_into_temp_home();
  model.point(config);

  Agent agent(config, config.agent_role, "do the thing");
  run_until_stop(agent);

  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "stops on finish_task_and_quit");
  bool saw_echo = false;
  for (const ChatMessage& message : agent.transcript()) {
    if (message.role == "tool" && message.tool_call_id == "c1") {
      saw_echo = true;
      check::expect(message.content.find("\"x\":1") != std::string::npos,
                    "echoed arguments reach the transcript");
    }
  }
  check::expect(saw_echo, "the echo tool result is on the transcript");
}

void finish_task_and_quit_stops_without_a_child() {
  ScriptedModel model({finish_task_and_quit_reply()});
  Config config = load_into_temp_home();
  model.point(config);

  Agent agent(config, config.agent_role, "do the thing");
  agent.schedule_step();
  wait_until_idle(agent);
  check::expect_eq(agent.in_flight_count(), std::size_t{1},
                   "the signal sits on the vector until the next step wakes");

  agent.schedule_step();
  wait_until_idle(agent);

  check::expect_eq(agent.in_flight_count(), std::size_t{0}, "then it is dropped");
  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "calling it ends the run");
  bool saw_signal = false;
  for (const ChatMessage& message : agent.transcript()) {
    if (message.role == "tool" && message.tool_call_id == "done") saw_signal = true;
  }
  check::expect(saw_signal, "the call is still recorded");
}

void exec_and_ends_loop_runs_then_stops() {
  ScriptedModel model({tool_reply("[" + echo_call("c1", 7) + "]")});
  Config config = load_into_temp_home();
  model.point(config);
  for (ToolSpec& tool : config.tools) {
    if (tool.name == "echo") tool.ends_loop = true;
  }

  Agent agent(config, config.agent_role, "do the thing");
  run_until_stop(agent);

  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "stops after the child runs");
  bool saw_echo = false;
  for (const ChatMessage& message : agent.transcript()) {
    if (message.role == "tool" && message.tool_call_id == "c1") {
      saw_echo = true;
      check::expect(message.content.find("\"x\":7") != std::string::npos, "the child ran");
    }
  }
  check::expect(saw_echo, "result is on the transcript before the stop");
}

void finish_beside_a_running_tool_waits_for_it() {
  ScriptedModel model({tool_reply("[" + echo_call("c1", 5) +
                                  R"(,{"id":"done","type":"function","function":{"name":"finish_task_and_quit","arguments":"{}"}}])")});
  Config config = load_into_temp_home();
  model.point(config);

  Agent agent(config, config.agent_role, "do the thing");
  run_until_stop(agent);

  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "the run still ends");
  bool saw_echo = false;
  for (const ChatMessage& message : agent.transcript()) {
    if (message.role == "tool" && message.tool_call_id == "c1") saw_echo = true;
  }
  check::expect(saw_echo, "the sibling ran to completion before the stop");
}

void parallel_calls_sit_on_the_agent_together() {
  ScriptedModel model({tool_reply("[" + echo_call("c1", 1) + "," + echo_call("c2", 2) + "]"),
                       finish_task_and_quit_reply()});
  Config config = load_into_temp_home();
  model.point(config);

  Agent agent(config, config.agent_role, "do the thing");
  agent.schedule_step();
  wait_until_idle(agent);
  check::expect_eq(agent.in_flight_count(), std::size_t{2},
                   "both children live on the agent before the next step reaps them");

  run_until_stop(agent);

  std::vector<std::string> ids;
  for (const ChatMessage& message : agent.transcript()) {
    if (message.role == "tool" &&
        (message.tool_call_id == "c1" || message.tool_call_id == "c2")) {
      ids.push_back(message.tool_call_id);
    }
  }
  check::expect_eq(ids.size(), std::size_t{2}, "both results are appended");
  if (ids.size() == 2) {
    check::expect_eq(ids[0], std::string("c1"), "in tool_calls order");
    check::expect_eq(ids[1], std::string("c2"), "not completion order");
  }
}

std::string sleep_call(const std::string& id, double seconds) {
  return R"({"id":")" + id +
         R"(","type":"function","function":{"name":"sleep","arguments":"{\"seconds\":)" +
         std::to_string(seconds) + R"(}"}})";
}

void the_sleep_budget_refuses_a_wait() {
  ScriptedModel model({tool_reply("[" + sleep_call("s1", 3600) + "]"), finish_task_and_quit_reply()});
  Config config = load_into_temp_home();
  model.point(config);
  config.budget.sleep_seconds = 0;

  Agent agent(config, config.agent_role, "do the thing");
  run_until_stop(agent);
  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "the run ended instead of waiting an hour");
}

void one_sleep_call_cannot_exceed_its_cap() {
  ScriptedModel model({tool_reply("[" + sleep_call("s1", 3600) + "]"), finish_task_and_quit_reply()});
  Config config = load_into_temp_home();
  model.point(config);
  config.budget.sleep_call_seconds = 60;

  Agent agent(config, config.agent_role, "do the thing");
  run_until_stop(agent);
  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "the long sleep was refused");
}

void echo_and_sleep_sit_together() {
  ScriptedModel model({tool_reply("[" + echo_call("c1", 1) + "," + sleep_call("s1", 0) + "]"),
                       finish_task_and_quit_reply()});
  Config config = load_into_temp_home();
  model.point(config);

  Agent agent(config, config.agent_role, "do the thing");
  agent.schedule_step();
  wait_until_idle(agent);
  check::expect_eq(agent.in_flight_count(), std::size_t{2}, "echo and sleep are both on the vector");

  run_until_stop(agent);
  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "then the model is woken");

  bool saw_echo = false;
  bool saw_sleep = false;
  for (const ChatMessage& message : agent.transcript()) {
    if (message.role == "tool" && message.tool_call_id == "c1") {
      saw_echo = true;
      check::expect(message.content.find("\"x\":1") != std::string::npos, "echo JSON is the tool result");
    }
    if (message.role == "tool" && message.tool_call_id == "s1") {
      saw_sleep = true;
      check::expect(message.content.find("slept") != std::string::npos, "sleep reports the duration");
    }
  }
  check::expect(saw_echo, "echo result");
  check::expect(saw_sleep, "sleep result");
}

void sleep_waits_the_requested_duration() {
  ScriptedModel model({tool_reply("[" + sleep_call("s1", 0.2) + "]"), finish_task_and_quit_reply()});
  Config config = load_into_temp_home();
  model.point(config);

  Agent agent(config, config.agent_role, "do the thing");
  const auto started = std::chrono::steady_clock::now();
  run_until_stop(agent);
  const auto elapsed = std::chrono::steady_clock::now() - started;

  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "then finish_task_and_quit stops the run");
  check::expect(elapsed >= std::chrono::milliseconds(200), "the harness waited the requested seconds");
  bool saw_sleep = false;
  for (const ChatMessage& message : agent.transcript()) {
    if (message.role == "tool" && message.tool_call_id == "s1") {
      saw_sleep = true;
      check::expect(message.content.find("slept") != std::string::npos, "sleep result is on the transcript");
    }
  }
  check::expect(saw_sleep, "sleep result");
}

void sleep_rejects_a_bad_seconds() {
  ScriptedModel model({tool_reply("[" +
                                 std::string(R"({"id":"s1","type":"function","function":{"name":"sleep","arguments":"{}"}})") +
                                 "]"),
                       finish_task_and_quit_reply()});
  Config config = load_into_temp_home();
  model.point(config);

  Agent agent(config, config.agent_role, "do the thing");
  run_until_stop(agent);

  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "the run continues after a bad sleep");
  bool saw_error = false;
  for (const ChatMessage& message : agent.transcript()) {
    if (message.role == "tool" && message.tool_call_id == "s1") {
      saw_error = true;
      check::expect(message.content.find("seconds") != std::string::npos, "the error names seconds");
    }
  }
  check::expect(saw_error, "bad sleep is posted as a tool result");
}

void a_large_tool_result_is_truncated_on_the_next_request() {
  ScriptedModel model({tool_reply(
                           R"([{"id":"c1","type":"function","function":{"name":"big","arguments":"{}"}}])"),
                       finish_task_and_quit_reply()});
  Config config = load_into_temp_home();
  model.point(config);
  config.compaction.trigger_tokens = 4000;
  config.compaction.tool_output_max_chars = 80;
  config.compaction.protect_leading_messages = 0;
  config.compaction.protect_recent_messages = 0;
  config.model.context_tokens = 8000;
  for (ToolSpec& tool : config.tools) {
    if (tool.name == "big") tool.max_output_bytes = 500000;
  }

  Agent agent(config, config.agent_role, "do the thing");
  run_until_stop(agent);

  check::expect(model.requests.size() >= 2, "two chats: before and after the tool");
  if (model.requests.size() < 2) return;

  const auto second = nlohmann::json::parse(model.requests[1]);
  bool saw_truncated = false;
  bool saw_full_blob = false;
  for (const auto& message : second.at("messages")) {
    if (message.value("role", "") != "tool") continue;
    const std::string content = message.value("content", "");
    if (content.find("[truncated]") != std::string::npos) saw_truncated = true;
    if (content.find(std::string(1000, 'x')) != std::string::npos) saw_full_blob = true;
  }
  check::expect(saw_truncated, "the second request carries the truncated tool result");
  check::expect(!saw_full_blob, "the original blob is not on the wire");

  bool logged = false;
  for (const auto& record : read_jsonl(transcript_path(agent))) {
    if (record.value("type", "") == "compact") logged = true;
  }
  check::expect(logged, "a compact record is appended");
}

std::string summary_reply(const std::string& text) {
  return R"({"choices":[{"finish_reason":"stop","message":{"role":"assistant","content":")" + text +
         R"("}}],"usage":{"prompt_tokens":1,"completion_tokens":1}})";
}

// No compactor role configured: the harness still summarizes, with its own
// instruction, rather than letting the run grow until the window ends it.
void over_the_trigger_the_oldest_work_is_summarized() {
  ScriptedModel model({tool_reply("[" + echo_call("c1", 1) + "]"),
                       tool_reply("[" + echo_call("c2", 2) + "]"), summary_reply("CHECKPOINT-ONE"),
                       finish_task_and_quit_reply()});
  Config config = load_into_temp_home();
  model.point(config);
  config.compaction.trigger_tokens = 1;
  config.compaction.compactor_role.clear();

  Agent agent(config, config.agent_role, "do the thing");
  run_until_stop(agent);

  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "the run finishes normally");
  check::expect_eq(model.requests.size(), std::size_t{4}, "two turns, one summary, the last turn");
  if (model.requests.size() < 4) return;

  const auto summary_request = nlohmann::json::parse(model.requests[2]);
  check::expect(!summary_request.contains("tools"), "the summary call offers no tools");
  check::expect(summary_request.dump().find("context checkpoint") != std::string::npos,
                "and carries the harness's own instruction");

  const std::string after = model.requests[3];
  check::expect(after.find("[compacted-context]") != std::string::npos &&
                    after.find("CHECKPOINT-ONE") != std::string::npos,
                "the next turn carries the summary");
  check::expect(after.find("\"c1\"") == std::string::npos, "the folded turn is gone from the wire");
  check::expect(after.find("\"c2\"") != std::string::npos, "the newest turn is kept as it was");
  check::expect(after.find("do the thing") != std::string::npos, "the task is kept verbatim");

  bool logged = false;
  for (const auto& record : read_jsonl(transcript_path(agent))) {
    if (record.value("type", "") == "summarize") logged = true;
  }
  check::expect(logged, "a summarize record is appended");
}

// A model that echoes the material back has written no checkpoint. Keeping it would
// spend the call and buy no room, so the run carries on unsummarized instead.
void a_summary_that_does_not_compress_is_refused() {
  std::string echoed;
  for (int i = 0; i < 300; ++i) echoed += "calls echo again and again ";
  ScriptedModel model({tool_reply("[" + echo_call("c1", 1) + "]"),
                       tool_reply("[" + echo_call("c2", 2) + "]"), summary_reply(echoed),
                       finish_task_and_quit_reply()});
  Config config = load_into_temp_home();
  model.point(config);
  config.compaction.trigger_tokens = 1;

  Agent agent(config, config.agent_role, "do the thing");
  run_until_stop(agent);

  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "the run still finishes");
  if (model.requests.size() < 4) {
    check::expect(false, "two turns, the refused summary, the last turn");
    return;
  }
  check::expect(model.requests[3].find("[compacted-context]") == std::string::npos,
                "the echo never reaches the transcript");
  bool refused = false;
  for (const auto& record : read_jsonl(transcript_path(agent))) {
    if (record.value("type", "") == "summarize_failed") refused = true;
  }
  check::expect(refused, "and the refusal is logged");
}

}  // namespace

// Serves a canned sequence of statuses, so the retry path is exercised rather
// than described.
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
        res.set_content(R"({"choices":[{"finish_reason":"stop","message":)"
                        R"({"role":"assistant","content":"ok"}}]})",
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

Config agent_config(int port) {
  Config config = load_into_temp_home();
  ModelEndpoint endpoint;
  endpoint.id = "flaky";
  endpoint.base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1";
  endpoint.wire_model_id = "m";
  endpoint.api_key_env = "HARNESS_TEST_KEY";
  endpoint.context_tokens = 100000;
  config.model = endpoint;
  return config;
}

// The point of the design: a failed call ends the step, not the run. Nothing
// about the transcript changed, so the next step retries exactly this state.
void a_transient_failure_ends_the_step_not_the_run() {
  FlakyEndpoint endpoint({503, 503, 200});
  Config config = agent_config(endpoint.port);
  config.retry.attempts = 5;
  config.retry.base_delay_ms = 1;
  config.retry.max_delay_ms = 2;

  Agent agent(config, config.agent_role, "go");
  for (int tick = 0; tick < 400 && !agent.halted(); ++tick) {
    agent.schedule_step();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (!agent.step_in_progress() && agent.turns() > 0) break;
  }
  while (agent.step_in_progress()) std::this_thread::sleep_for(std::chrono::milliseconds(5));

  // It does stop — on the answer, which carried no tool calls. What matters is
  // that the two server errors were not what stopped it.
  check::expect(agent.stop_reason().find("provider_error") == std::string::npos,
                "two server errors did not end the run");
  check::expect_eq(agent.turns(), 1, "and only the answered call counted as a turn");
  check::expect_eq(endpoint.seen.load(), 3, "the endpoint was asked three times");

  const auto lines = ledger_lines(config.home);
  check::expect_eq(lines.size(), std::size_t{3}, "every call is in the ledger, failed ones too");
  if (lines.size() == 3) {
    check::expect_eq(lines[0].at("status").get<std::string>(), std::string("error"), "first failed");
    check::expect_eq(lines[0].at("http_status").get<int>(), 503, "with its status");
    check::expect_eq(lines[2].at("status").get<std::string>(), std::string("ok"), "the last answered");
  }
}

// And when they keep failing, it stops saying exactly why.
void repeated_failure_stops_loudly() {
  FlakyEndpoint endpoint({503, 503, 503, 503, 503, 503});
  Config config = agent_config(endpoint.port);
  config.retry.attempts = 3;
  config.retry.base_delay_ms = 1;
  config.retry.max_delay_ms = 2;

  Agent agent(config, config.agent_role, "go");
  for (int tick = 0; tick < 400 && !agent.halted(); ++tick) {
    agent.schedule_step();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  while (agent.step_in_progress()) std::this_thread::sleep_for(std::chrono::milliseconds(5));

  check::expect(agent.halted(), "it gives up eventually");
  check::expect(agent.stop_reason().find("503") != std::string::npos, "naming the status");
  check::expect(agent.stop_reason().find("3 attempt") != std::string::npos, "and the attempts");
  check::expect_eq(endpoint.seen.load(), 3, "having asked exactly the configured number of times");
  check::expect_eq(agent.turns(), 0, "a failed call never counted as a turn");
}

// The context provider was configured, validated and never invoked for several
// commits, and nothing caught it because no test asserted its output reached the
// prompt. This is that test.
void the_context_provider_reaches_the_system_prompt() {
  Config config = load_into_temp_home();
  config.context.exec = {config.executables.at("python").path,
                         (std::filesystem::path(FIXTURE_DIR) / "harness_home" / "tools" /
                          "context_tool.py").string()};

  Agent agent(config, config.agent_role, "go");
  check::expect(!agent.halted(), "a working context provider does not stop the run");
  check::expect(agent.transcript().size() >= 2, "system and task were pushed");
  if (agent.transcript().empty()) return;

  const std::string& system = agent.transcript().front().content;
  check::expect(system.find("CHART:") != std::string::npos,
                "what the provider returned is in the system prompt");
  check::expect(system.find("<environment>") != std::string::npos, "alongside the environment");
}

// A run working from state it failed to load is worse than one that did not run.
void a_failing_context_provider_stops_the_run() {
  Config config = load_into_temp_home();
  config.context.exec = {config.executables.at("python").path,
                         (std::filesystem::path(FIXTURE_DIR) / "harness_home" / "tools" /
                          "fail_tool.py").string()};

  Agent agent(config, config.agent_role, "go");
  check::expect(agent.halted(), "the run does not start");
  check::expect(agent.stop_reason().starts_with("context_unavailable"),
                "and says why: " + agent.stop_reason());
  check::expect_eq(agent.turns(), 0, "without spending a turn");
}

// The provider is told its budget so it can choose what to leave out; one that
// ignores it stops the run rather than having its tail cut off unseen.
void the_context_budget_reaches_the_provider_and_binds() {
  const std::string tool =
      (std::filesystem::path(FIXTURE_DIR) / "harness_home" / "tools" / "budget_context_tool.py").string();
  Config config = load_into_temp_home();
  config.context.exec = {config.executables.at("python").path, tool};
  config.context.max_tokens = 5000;
  Agent fits(config, config.agent_role, "go");
  check::expect(!fits.halted(), "a context within budget starts the run: " + fits.stop_reason());
  if (!fits.transcript().empty()) {
    check::expect(fits.transcript().front().content.find("max_tokens=5000") != std::string::npos,
                  "the provider was handed its budget");
  }

  Config tight = load_into_temp_home();
  tight.context.exec = {tight.executables.at("python").path, tool};
  tight.context.max_tokens = 100;
  Agent over(tight, tight.agent_role, "go");
  check::expect(over.halted(), "a context over budget stops the run");
  check::expect(over.stop_reason().starts_with("context_unavailable") &&
                    over.stop_reason().find("over its max_tokens of 100") != std::string::npos,
                "and says by how much: " + over.stop_reason());
}

// ends_loop means "this tool ended the run", which a failed tool did not do.
void a_failing_ending_tool_does_not_end_the_run() {
  // The model asks for it twice: if a failed ending tool wrongly stopped the run,
  // the second call would never happen.
  ScriptedModel model({tool_reply("[" + call("c1", "checkpoint_and_finish") + "]"),
                       tool_reply("[" + call("c2", "checkpoint_and_finish") + "]"),
                       text_reply("giving up")});
  Config config = load_into_temp_home();
  model.point(config);

  ToolSpec ending;
  ending.name = "checkpoint_and_finish";
  ending.description = "writes state then finishes";
  ending.ends_loop = true;
  ending.input_schema = nlohmann::json{{"type", "object"}};
  ending.exec = {config.executables.at("python").path,
                 (std::filesystem::path(FIXTURE_DIR) / "harness_home" / "tools" /
                  "fail_tool.py").string()};
  config.tools.push_back(ending);

  Agent agent(config, config.agent_role, "checkpoint");
  run_until_stop(agent);

  check::expect(agent.stop_reason() != "ends_loop",
                "a checkpoint that failed did not report the run as finished");
  int attempts = 0;
  for (const ChatMessage& message : agent.transcript()) {
    if (message.role == "tool" &&
        (message.tool_call_id == "c1" || message.tool_call_id == "c2")) {
      ++attempts;
      check::expect(!message.content.empty(), "the failure came back as text, not silence");
    }
  }
  check::expect_eq(attempts, 2, "the model was handed the error and could try again");
}

// A scheduler has to tell "come back later" from "someone needs to look at
// this", and those are different actions on a leased tenant.
void exit_codes_separate_finished_unfinished_and_failed() {
  check::expect_eq(exit_code_for("ends_loop"), static_cast<int>(kFinished),
                   "the agent called its terminating tool");

  check::expect_eq(exit_code_for("max_turns"), static_cast<int>(kUnfinished), "a limit");
  check::expect_eq(exit_code_for("wall_clock"), static_cast<int>(kUnfinished), "another limit");
  check::expect_eq(exit_code_for("context_exhausted"), static_cast<int>(kUnfinished), "and another");
  check::expect_eq(exit_code_for("usd_budget: spent $2.5 of $2.0"),
                   static_cast<int>(kUnfinished), "the dollar ceiling, with its detail");

  // It answered but never said it was done, which is unfinished work.
  check::expect_eq(exit_code_for("no_tool_calls"), static_cast<int>(kUnfinished),
                   "stopping without signalling completion is not completion");

  check::expect_eq(exit_code_for("provider_error: 401 from 'x' after 1 attempt(s): bad key"),
                   static_cast<int>(kFailed), "a failure needs attention");
  check::expect_eq(exit_code_for("context_unavailable: no such file"),
                   static_cast<int>(kFailed), "so does an unreadable context");
  check::expect_eq(exit_code_for("log_failed"), static_cast<int>(kFailed), "and a broken log");
}

// The ceiling has to bind on what was actually spent, not on turns as a proxy.
void the_dollar_budget_stops_the_run() {
  ScriptedModel model({tool_reply("[" + echo_call("c1", 1) + "]"),
                       tool_reply("[" + echo_call("c2", 2) + "]"),
                       tool_reply("[" + echo_call("c3", 3) + "]"),
                       text_reply("still going")});
  Config config = load_into_temp_home();
  model.point(config);
  config.model.input_price_per_mtok = 1000000.0;  // a dollar per input token
  config.model.priced = true;
  config.budget.usd = 2.0;
  config.budget.max_turns = 50;

  Agent agent(config, config.agent_role, "spend");
  run_until_stop(agent);

  check::expect(agent.stop_reason().starts_with("usd_budget"),
                "the dollar ceiling stopped it: " + agent.stop_reason());
  check::expect(agent.spent_usd() >= 2.0, "having actually spent the money");
  check::expect(agent.turns() < 50, "well before the turn cap would have");
  check::expect(agent.stop_reason().find("$") != std::string::npos,
                "and the reason names the amount");
}

// A request carrying a tool_call with no matching result is rejected outright by
// the provider -- not the missing part, the whole conversation. So no request may
// go out while a sibling tool is still running.
void every_request_answers_all_of_its_tool_calls() {
  // An echo that returns at once beside a sleep that does not: a request sent
  // between them would be malformed.
  ScriptedModel model({tool_reply("[" + echo_call("c1", 1) + "," + sleep_call("s1", 0.4) + "]"),
                       finish_task_and_quit_reply()});
  Config config = load_into_temp_home();
  model.point(config);

  Agent agent(config, config.agent_role, "do both");
  run_until_stop(agent);
  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "the run completes");

  // Replay the transcript the way a provider reads it.
  std::vector<std::string> awaiting;
  int answered = 0;
  for (const ChatMessage& message : agent.transcript()) {
    if (message.role == "assistant") {
      check::expect(awaiting.empty(), "no assistant turn follows an unanswered tool call");
      for (const ToolCall& call : message.tool_calls) awaiting.push_back(call.id);
      continue;
    }
    if (message.role != "tool") continue;
    const auto found = std::find(awaiting.begin(), awaiting.end(), message.tool_call_id);
    check::expect(found != awaiting.end(), "a result answers a call that was made");
    if (found != awaiting.end()) {
      awaiting.erase(found);
      ++answered;
    }
  }
  check::expect_eq(awaiting.size(), std::size_t{0}, "and nothing is left unanswered");
  check::expect_eq(answered, 3, "both group members and the finish call were answered");
}

// A parent whose one extra tool starts a child agent, both on the scripted model.
// The child's spec carries only the primitives: what it may do is its own file.
Config load_parent_with_helper(const ScriptedModel& model) {
  const auto directory = std::filesystem::temp_directory_path() / "genericharness_agent_tests";
  std::filesystem::create_directories(directory);
  const std::string endpoint =
      R"({"id":"test","base_url":"http://localhost:1/v1","wire_model_id":"m",)"
      R"("api_key_env":"HARNESS_TEST_KEY","context_tokens":100000})";
  const std::string primitives =
      R"({"name":"sleep","description":"pause"},)"
      R"({"name":"finish_task_and_quit","description":"answer","ends_loop":true})";
  const auto child = directory / "helper_spec.json";
  std::ofstream(child) << R"({"model":)" << endpoint
                       << R"(,"agent_role":"test","max_turns":5,)"
                       << R"("budget":{"tokens":1000,"wall_clock_seconds":10},"tools":[)"
                       << primitives << "]}";
  const auto parent = directory / "parent_spec.json";
  std::ofstream(parent) << R"({"model":)" << endpoint
                        << R"(,"agent_role":"test","max_turns":5,)"
                        << R"("budget":{"tokens":1000,"wall_clock_seconds":10},"tools":[)"
                        << R"({"name":"ask_helper","description":"ask","agent":")"
                        << child.string() << R"("},)" << primitives << "]}";

  auto loaded = load_config(parent, fixtures() / "harness_home");
  if (!loaded) {
    check::expect(false, "parent spec: " + loaded.error().message);
    return Config{};
  }
  static int n = 0;
  loaded->home = directory / ("helper-" + std::to_string(++n));
  std::filesystem::remove_all(loaded->home);
  std::filesystem::create_directories(loaded->home);
  model.point(*loaded);
  for (ToolSpec& tool : loaded->tools) {
    if (tool.agent_config) model.point(*tool.agent_config);
  }
  return *loaded;
}

Config load_with_picture_tool(const ScriptedModel& model) {
  const auto directory = std::filesystem::temp_directory_path() / "genericharness_agent_tests";
  std::filesystem::create_directories(directory);
  const auto spec = directory / "picture_spec.json";
  std::ofstream(spec)
      << R"({"model":{"id":"test","base_url":"http://localhost:1/v1","wire_model_id":"m",)"
      << R"("api_key_env":"HARNESS_TEST_KEY","context_tokens":100000},"agent_role":"test",)"
      << R"("executables":{"python":{"path":"/usr/bin/python3","check":["-c","pass"]}},)"
      << R"("max_turns":5,"budget":{"tokens":100000,"wall_clock_seconds":30},"tools":[)"
      << R"({"name":"picture","description":"draw","returns_images":true,)"
      << R"("exec":["python","${HARNESS_HOME}/tools/picture_tool.py"]},)"
      << R"({"name":"echo","description":"echo","exec":["python","${HARNESS_HOME}/tools/echo_tool.py"]},)"
      << R"({"name":"sleep","description":"pause"},)"
      << R"({"name":"finish_task_and_quit","description":"answer","ends_loop":true}]})";
  auto loaded = load_config(spec, fixtures() / "harness_home");
  if (!loaded) {
    check::expect(false, "picture spec: " + loaded.error().message);
    return Config{};
  }
  static int n = 0;
  loaded->home = directory / ("picture-" + std::to_string(++n));
  std::filesystem::remove_all(loaded->home);
  std::filesystem::create_directories(loaded->home);
  model.point(*loaded);
  return *loaded;
}

void a_picture_follows_the_whole_tool_group() {
  ScriptedModel model({tool_reply("[" + call("p1", "picture") + "," + echo_call("c1", 1) + "]"),
                       finish_task_and_quit_reply()});
  Config config = load_with_picture_tool(model);
  Agent agent(config, config.agent_role, "draw");
  run_until_stop(agent);
  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "the run completes");

  const auto& transcript = agent.transcript();
  std::size_t last_tool = 0;
  std::size_t picture_at = 0;
  for (std::size_t i = 0; i < transcript.size(); ++i) {
    if (transcript[i].role == "tool" && (transcript[i].tool_call_id == "p1" || transcript[i].tool_call_id == "c1")) {
      last_tool = i;
      if (transcript[i].tool_call_id == "p1") {
        check::expect_eq(transcript[i].content, std::string(R"({"drew":1})"),
                         "the tool result carries only the content");
      }
    }
    if (!transcript[i].images.empty()) picture_at = i;
  }
  check::expect(picture_at > last_tool, "the picture comes after both results of the group");
  check::expect_eq(transcript[picture_at].role, std::string("user"), "as a user message");

  check::expect(model.requests.size() >= 2, "a second request was made");
  if (model.requests.size() < 2) return;
  const auto sent = nlohmann::json::parse(model.requests[1])["messages"].back();
  check::expect(sent["content"].is_array(), "the picture is sent as content parts");
  const std::string url = sent["content"][1]["image_url"]["url"].get<std::string>();
  check::expect(url.starts_with("data:image/png;base64,iVBORw0KGgo"), "encoded from the file");

  const std::string logged = read_file(transcript_path(agent));
  check::expect(logged.find("base64") == std::string::npos, "the transcript keeps the path, not the bytes");
}

void a_picture_that_is_not_there_fails_the_call() {
  ScriptedModel model({tool_reply(
                           R"([{"id":"p1","type":"function","function":{"name":"picture","arguments":"{\"missing\":true}"}}])"),
                       finish_task_and_quit_reply()});
  Config config = load_with_picture_tool(model);
  Agent agent(config, config.agent_role, "draw");
  run_until_stop(agent);
  for (const ChatMessage& message : agent.transcript()) {
    check::expect(message.images.empty(), "no picture message is sent");
    if (message.role == "tool" && message.tool_call_id == "p1") {
      check::expect(message.content.find("image is not a file") != std::string::npos,
                    "the model is told which path failed");
    }
  }
}

void a_subagent_answers_with_its_ending_call() {
  ScriptedModel model({
      tool_reply(R"([{"id":"h1","type":"function","function":{"name":"ask_helper",)"
                 R"("arguments":"{\"question\":\"six times seven\"}"}}])"),
      tool_reply(R"([{"id":"a1","type":"function","function":{"name":"finish_task_and_quit",)"
                 R"("arguments":"{\"answer\":42}"}}])"),
      finish_task_and_quit_reply(),
  });
  Config config = load_parent_with_helper(model);
  if (config.tools.empty()) return;

  Agent agent(config, config.agent_role, "use the helper");
  run_until_stop(agent);

  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "the parent finishes");
  bool answered = false;
  for (const ChatMessage& message : agent.transcript()) {
    if (message.role == "tool" && message.tool_call_id == "h1") {
      answered = true;
      check::expect(message.content.find("\"answer\":42") != std::string::npos,
                    "the child's ending arguments are the parent's result: " + message.content);
    }
  }
  check::expect(answered, "the call that started the child is answered");

  const auto child_dir = agent.run_dir() / "subagents" / "ask_helper-h1";
  const auto records = read_jsonl(child_dir / "transcript.jsonl");
  bool saw_task = false;
  for (const auto& record : records) {
    if (record.value("role", "") == "user" &&
        record.value("content", "").find("six times seven") != std::string::npos) {
      saw_task = true;
    }
  }
  check::expect(saw_task, "the child's transcript sits under the parent's run, task and all");

  const auto lines = ledger_lines(config.home);
  check::expect_eq(lines.size(), std::size_t{3}, "the parent's two calls and the child's one");
  std::set<std::int64_t> seqs;
  int child_calls = 0;
  for (const auto& line : lines) {
    seqs.insert(line.at("seq").get<std::int64_t>());
    check::expect_eq(line.at("run_dir").get<std::string>(), agent.run_dir().string(),
                     "every line belongs to the root run");
    if (line.at("caller_run_dir").get<std::string>() == child_dir.string()) ++child_calls;
  }
  check::expect_eq(child_calls, 1, "the child's call is recorded as it happens, as the child's");
  check::expect_eq(seqs.size(), lines.size(), "and no two lines share a sequence number");
}

// A call naming no loaded choice is told which exist; one naming a choice runs it.
void a_call_picks_its_subagent_by_value() {
  ScriptedModel model({
      tool_reply(R"([{"id":"x1","type":"function","function":{"name":"ask","arguments":"{\"repo\":\"missing\"}"}},)"
                 R"({"id":"x2","type":"function","function":{"name":"ask","arguments":"{\"repo\":\"../b\"}"}}])"),
      tool_reply(R"([{"id":"k1","type":"function","function":{"name":"ask","arguments":"{\"repo\":\"b\"}"}}])"),
      tool_reply(R"([{"id":"c1","type":"function","function":{"name":"finish_task_and_quit",)"
                 R"("arguments":"{\"answer\":\"from b\"}"}}])"),
      finish_task_and_quit_reply(),
  });
  const auto directory = std::filesystem::temp_directory_path() / "genericharness_agent_tests" / "picked";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  const std::string endpoint =
      R"({"id":"test","base_url":"http://localhost:1/v1","wire_model_id":"m",)"
      R"("api_key_env":"HARNESS_TEST_KEY","context_tokens":100000})";
  const std::string primitives =
      R"({"name":"sleep","description":"pause"},)"
      R"({"name":"finish_task_and_quit","description":"answer","ends_loop":true})";
  for (const std::string name : {"a", "b"}) {
    std::ofstream(directory / (name + ".json"))
        << R"({"model":)" << endpoint << R"(,"agent_role":"test","max_turns":5,)"
        << R"("budget":{"tokens":1000,"wall_clock_seconds":10},"tools":[)" << primitives << "]}";
  }
  const auto parent = directory.parent_path() / "picking_parent.json";
  std::ofstream(parent) << R"({"model":)" << endpoint << R"(,"agent_role":"test","max_turns":5,)"
                        << R"("budget":{"tokens":1000,"wall_clock_seconds":10},"tools":[)"
                        << R"({"name":"ask","description":"ask","agent":")" << (directory / "{repo}.json").string()
                        << R"(","input_schema":{"type":"object","properties":{"repo":{"type":"string"}},"required":["repo"]}},)"
                        << primitives << "]}";
  auto config = load_config(parent, fixtures() / "harness_home");
  check::expect(config.has_value(), "parent spec: " + (config ? "" : config.error().message));
  if (!config) return;
  config->home = directory.parent_path() / "picking-home";
  std::filesystem::remove_all(config->home);
  std::filesystem::create_directories(config->home);
  model.point(*config);
  for (ToolSpec& tool : config->tools) {
    for (auto& [value, child] : tool.agent_choices) model.point(*child);
  }

  Agent agent(*config, config->agent_role, "ask b");
  run_until_stop(agent);
  check::expect_eq(agent.stop_reason(), std::string("ends_loop"), "the parent finishes");
  std::map<std::string, std::string> answers;
  for (const ChatMessage& message : agent.transcript()) {
    if (message.role == "tool") answers[message.tool_call_id] = message.content;
  }
  check::expect(answers["x1"].find("known: a, b") != std::string::npos, "an unknown value lists the choices: " + answers["x1"]);
  check::expect(answers["x2"].find("no agent for repo") != std::string::npos, "a path is not a value: " + answers["x2"]);
  check::expect(answers["k1"].find("from b") != std::string::npos, "a known value runs that child: " + answers["k1"]);
  check::expect(std::filesystem::exists(agent.run_dir() / "subagents" / "ask-k1" / "transcript.jsonl"),
                "under the parent's run");
}

// Together bills a prompt-cache hit at a fifth of a miss; charging hits as misses
// overstated a cached run's cost several times over.
void cached_input_is_priced_as_a_cache_hit() {
  ScriptedModel model({std::string(
      R"({"choices":[{"finish_reason":"tool_calls","message":{"role":"assistant","content":null,)"
      R"("tool_calls":[{"id":"done","type":"function","function":{"name":"finish_task_and_quit","arguments":"{}"}}]}}],)"
      R"("usage":{"prompt_tokens":1000000,"completion_tokens":1000000,"prompt_tokens_details":{"cached_tokens":800000}}})")});
  Config config = load_into_temp_home();
  model.point(config);
  ModelEndpoint& endpoint = config.model;
  endpoint.input_price_per_mtok = 0.30;
  endpoint.cached_input_price_per_mtok = 0.06;
  endpoint.output_price_per_mtok = 1.20;
  endpoint.priced = true;

  Agent agent(config, config.agent_role, "go");
  run_until_stop(agent);

  const double expected = 0.2 * 0.30 + 0.8 * 0.06 + 1.20;
  check::expect(std::abs(agent.spent_usd() - expected) < 1e-9,
                "200k misses, 800k hits and a million out: " + std::to_string(agent.spent_usd()));
  const auto lines = ledger_lines(config.home);
  check::expect_eq(lines.size(), std::size_t{1}, "one call");
  if (lines.size() == 1) {
    check::expect_eq(lines[0].at("cached_input_tokens").get<std::int64_t>(), std::int64_t{800000},
                     "the hits are recorded");
    check::expect(std::abs(lines[0].at("cost_usd").get<double>() - expected) < 1e-9,
                  "at the price the run was charged");
  }
}

// Threads of one process and separate processes append to the same day's file.
// Lines far over PIPE_BUF would interleave without the lock.
void concurrent_writers_never_interleave() {
  const std::filesystem::path home =
      std::filesystem::temp_directory_path() / "genericharness_ledger_concurrency";
  std::filesystem::remove_all(home);
  const std::string padding(64 * 1024, 'x');
  constexpr int kProcesses = 4;
  constexpr int kThreads = 4;
  constexpr int kLines = 50;

  auto write_lines = [&](int process) {
    UsageLedger ledger(home, "agent-" + std::to_string(process), "/runs/" + std::to_string(process));
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&ledger, &padding] {
        for (int i = 0; i < kLines; ++i) ledger.record({{"padding", padding}});
      });
    }
    for (auto& thread : threads) thread.join();
  };

  std::vector<pid_t> children;
  for (int p = 1; p < kProcesses; ++p) {
    const pid_t pid = ::fork();
    if (pid == 0) {
      write_lines(p);
      std::_Exit(0);
    }
    children.push_back(pid);
  }
  write_lines(0);
  for (const pid_t pid : children) ::waitpid(pid, nullptr, 0);

  std::size_t total = 0;
  bool all_parse = true;
  std::set<std::string> keys;
  for (const auto& file : std::filesystem::directory_iterator(home / "usage")) {
    std::ifstream in(file.path());
    std::string line;
    while (std::getline(in, line)) {
      ++total;
      const auto record = nlohmann::json::parse(line, nullptr, false);
      if (record.is_discarded() || record.value("padding", "") != padding) {
        all_parse = false;
        continue;
      }
      keys.insert(record.at("run_dir").get<std::string>() + "#" +
                  std::to_string(record.at("seq").get<std::int64_t>()));
    }
  }
  check::expect(all_parse, "every line is whole");
  check::expect_eq(total, std::size_t{kProcesses * kThreads * kLines}, "and none was lost");
  check::expect_eq(keys.size(), total, "and every line has its own key");
}

// A writer killed mid-line must cost that line, not the next one.
void a_torn_line_does_not_take_the_next_with_it() {
  const std::filesystem::path home =
      std::filesystem::temp_directory_path() / "genericharness_ledger_torn";
  std::filesystem::remove_all(home);
  UsageLedger ledger(home, "a", "/runs/1");
  check::expect(ledger.record({{"n", 1}}), "first line");
  const auto file = UsageLedger::file_for(home, utc_timestamp_ms());
  { std::ofstream(file, std::ios::app) << R"({"n":2,"cut sho)"; }
  check::expect(ledger.record({{"n", 3}}), "a line after the fragment");

  std::ifstream in(file);
  std::vector<int> parsed;
  std::string line;
  while (std::getline(in, line)) {
    const auto record = nlohmann::json::parse(line, nullptr, false);
    if (!record.is_discarded()) parsed.push_back(record.at("n").get<int>());
  }
  check::expect(parsed == std::vector<int>{1, 3}, "the fragment alone is lost");
}

void a_subagent_that_does_not_answer_fails_the_call() {
  ScriptedModel model({
      tool_reply(R"([{"id":"h1","type":"function","function":{"name":"ask_helper",)"
                 R"("arguments":"{}"}}])"),
      text_reply("I would rather chat"),
      finish_task_and_quit_reply(),
  });
  Config config = load_parent_with_helper(model);
  if (config.tools.empty()) return;

  Agent agent(config, config.agent_role, "use the helper");
  run_until_stop(agent);

  check::expect_eq(agent.stop_reason(), std::string("ends_loop"),
                   "the parent is told, and carries on");
  bool reported = false;
  for (const ChatMessage& message : agent.transcript()) {
    if (message.role == "tool" && message.tool_call_id == "h1") {
      reported = message.content.find("stopped without answering: no_tool_calls") !=
                 std::string::npos;
    }
  }
  check::expect(reported, "the stop reason reaches the parent");
}

std::string tool_content(const std::vector<ChatMessage>& transcript, const std::string& id) {
  for (const ChatMessage& message : transcript) {
    if (message.role == "tool" && message.tool_call_id == id) return message.content;
  }
  return {};
}

Config persistent_agent(const ScriptedModel& model, const std::string& id) {
  Config config = load_into_temp_home();
  model.point(config);
  config.agent_id = id;
  return config;
}

void a_persistent_agent_works_and_keeps_its_runs_at_home() {
  ScriptedModel model({
      tool_reply("[" + call("w1", "where") + "," + call("e1", "env_probe") + "]"),
      tool_reply(R"([{"id":"done","type":"function","function":{"name":"finish_task_and_quit",)"
                 R"("arguments":"{\"handoff\":\"look at BTC next\"}"}}])"),
  });
  Config config = persistent_agent(model, "keeper");

  const RunOutcome outcome = AgenticLoop::instance().run_agent(config, "first task");
  check::expect_eq(outcome.stop_reason, std::string("ends_loop"), "the run finishes");
  check::expect_eq(outcome.exit_code, static_cast<int>(kFinished), "as finished");
  check::expect_eq(outcome.run_dir.parent_path(), config.agent_dir() / "runs",
                   "its transcript is kept in the agent's home");
  check::expect(std::filesystem::exists(outcome.run_dir / "transcript.jsonl"), "and written");
  check::expect_eq(outcome.to_json()["result"].value("handoff", ""), std::string("look at BTC next"),
                   "the ending tool's arguments are the result, as JSON");

  const auto& transcript = AgenticLoop::instance().root().transcript();
  const auto where = nlohmann::json::parse(tool_content(transcript, "w1"), nullptr, false);
  check::expect(!where.is_discarded() &&
                    std::filesystem::equivalent(where.value("cwd", "/nonexistent-dir"),
                                                config.agent_dir()),
                "tools start in the home: " + tool_content(transcript, "w1"));
  check::expect(tool_content(transcript, "e1").find("HARNESS_AGENT_DIR") != std::string::npos,
                "and are told where it is");
  const std::string& system = transcript.front().content;
  check::expect(system.find("persistent directory: " + config.agent_dir().string()) !=
                    std::string::npos,
                "the model is told it has a home");

  const auto journal = read_jsonl(config.agent_dir() / "journal.jsonl");
  check::expect_eq(journal.size(), std::size_t{2}, "one start and one end");
  if (journal.size() != 2) return;
  check::expect_eq(journal[0].value("type", ""), std::string("start"), "start first");
  check::expect_eq(journal[0].value("task", ""), std::string("first task"), "with the task");
  check::expect_eq(journal[1].value("type", ""), std::string("end"), "then the end");
  check::expect_eq(journal[1].value("stop_reason", ""), std::string("ends_loop"), "with how it stopped");
  check::expect_eq(journal[1]["result"].value("handoff", ""), std::string("look at BTC next"),
                   "and what it handed over");

  ScriptedModel again({finish_task_and_quit_reply()});
  again.point(config);
  const RunOutcome second = AgenticLoop::instance().run_agent(config, "second task");
  check::expect(second.run_dir != outcome.run_dir, "a later run gets its own directory");
  check::expect_eq(read_jsonl(config.agent_dir() / "journal.jsonl").size(), std::size_t{4},
                   "and appends to the same journal");
}

void a_second_run_of_the_same_agent_is_refused() {
  ScriptedModel model({});
  Config config = persistent_agent(model, "single");
  auto held = AgentHome::claim(config);
  check::expect(held.has_value(), "the first claim succeeds");

  const RunOutcome refused = AgenticLoop::instance().run_agent(config, "overlap");
  check::expect_eq(refused.stop_reason, std::string("agent_busy"), "the second is refused");
  check::expect_eq(refused.exit_code, static_cast<int>(kBusy), "with its own exit code");
  check::expect(model.requests.empty(), "without calling the model");
  check::expect(!std::filesystem::exists(config.agent_dir() / "journal.jsonl"),
                "and without touching the journal");
}

// The journal is only useful if it records the runs that went wrong.
void a_run_that_fails_still_records_its_end() {
  ScriptedModel model({});
  Config config = persistent_agent(model, "unlucky");
  config.context.exec = {config.executables.at("python").path,
                         (std::filesystem::path(FIXTURE_DIR) / "harness_home" / "tools" /
                          "fail_tool.py").string()};

  const RunOutcome outcome = AgenticLoop::instance().run_agent(config, "doomed");
  check::expect(outcome.stop_reason.starts_with("context_unavailable"), "the run fails");
  check::expect_eq(outcome.exit_code, static_cast<int>(kFailed), "loudly");
  const auto journal = read_jsonl(config.agent_dir() / "journal.jsonl");
  check::expect(journal.size() == 2 && journal[1].value("stop_reason", "").starts_with("context_unavailable"),
                "and the journal says so");
}

void leave_message(const Config& config, const std::string& id, const std::string& from,
                   const std::string& body) {
  const std::filesystem::path inbox = config.agent_dir() / "inbox";
  std::filesystem::create_directories(inbox / "tmp");
  std::filesystem::create_directories(inbox / "new");
  std::ofstream(inbox / "tmp" / (id + ".json")) << nlohmann::json{{"from", from}, {"body", body}}.dump();
  std::filesystem::rename(inbox / "tmp" / (id + ".json"), inbox / "new" / (id + ".json"));
}

void a_waiting_message_reaches_the_model_before_its_first_turn() {
  ScriptedModel model({finish_task_and_quit_reply()});
  Config config = persistent_agent(model, "reader");
  leave_message(config, "0001-lead", "research_lead", "use one month, not one year");

  const RunOutcome outcome = AgenticLoop::instance().run_agent(config, "study reversal");
  check::expect_eq(outcome.stop_reason, std::string("ends_loop"), "the run finishes");
  check::expect(!model.requests.empty(), "the model was asked");
  if (model.requests.empty()) return;
  const auto request = nlohmann::json::parse(model.requests.front());
  const auto& messages = request["messages"];
  const std::string last = messages.back().value("content", "");
  check::expect(last.find("from=\"research_lead\"") != std::string::npos &&
                    last.find("use one month, not one year") != std::string::npos,
                "the message follows the task, attributed: " + last);
  check::expect(std::filesystem::exists(config.agent_dir() / "inbox" / "cur" / "0001-lead.json") &&
                    !std::filesystem::exists(config.agent_dir() / "inbox" / "new" / "0001-lead.json"),
                "and is moved to cur/ once a turn answered it");
}

void a_message_cuts_a_sleep_short_and_is_delivered() {
  ScriptedModel model({tool_reply("[" + sleep_call("s1", 30) + "]"), finish_task_and_quit_reply()});
  Config config = persistent_agent(model, "sleeper");
  Inbox::create(config.agent_dir() / "inbox");

  const auto started = std::chrono::steady_clock::now();
  std::thread sender([&config] {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    leave_message(config, "0002-lead", "research_lead", "the job you wait on was cancelled");
  });
  const RunOutcome outcome = AgenticLoop::instance().run_agent(config, "wait for the job");
  sender.join();
  const auto elapsed = std::chrono::steady_clock::now() - started;

  check::expect_eq(outcome.stop_reason, std::string("ends_loop"), "the run finishes");
  check::expect(elapsed < std::chrono::seconds(5), "long before the 30 second sleep would have");
  const auto& transcript = AgenticLoop::instance().root().transcript();
  check::expect(tool_content(transcript, "s1").find("\"woken_by\":\"message\"") != std::string::npos,
                "the sleep says what woke it: " + tool_content(transcript, "s1"));
  check::expect(model.requests.size() == 2 &&
                    model.requests[1].find("the job you wait on was cancelled") != std::string::npos,
                "and the next request carries the message");
}

void a_message_no_turn_answered_waits_for_the_next_run() {
  FlakyEndpoint endpoint({400});
  Config config = agent_config(endpoint.port);
  config.agent_id = "unanswered";
  config.retry.attempts = 1;
  leave_message(config, "0003-lead", "research_lead", "are you there?");

  const RunOutcome outcome = AgenticLoop::instance().run_agent(config, "go");
  check::expect(outcome.stop_reason.starts_with("provider_error"), "the only call fails");
  check::expect(std::filesystem::exists(config.agent_dir() / "inbox" / "new" / "0003-lead.json"),
                "so the message is still new, for the run that will answer it");
}

std::string slow_call(const std::string& id, double seconds) {
  return R"({"id":")" + id +
         R"(","type":"function","function":{"name":"slow","arguments":"{\"seconds\":)" +
         std::to_string(seconds) + R"(}"}})";
}

void a_message_gets_a_turn_while_a_slow_tool_runs() {
  ScriptedModel model({tool_reply("[" + slow_call("slow1", 4) + "]"),
                       tool_reply("[" + echo_call("reply1", 1) + "]"),
                       finish_task_and_quit_reply(), finish_task_and_quit_reply()});
  Config config = persistent_agent(model, "background");
  config.background_after_seconds = 0.5;
  Inbox::create(config.agent_dir() / "inbox");

  const auto started = std::chrono::steady_clock::now();
  std::chrono::steady_clock::duration answered{};
  std::thread sender([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    leave_message(config, "0004-owner", "owner", "are you still there?");
    while (model.served.load() < 2) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    answered = std::chrono::steady_clock::now() - started;
  });
  const RunOutcome outcome = AgenticLoop::instance().run_agent(config, "book the quarter");
  sender.join();

  check::expect_eq(outcome.stop_reason, std::string("ends_loop"), "the run finishes");
  check::expect(answered < std::chrono::seconds(3), "the message gets a turn long before the tool ends");
  const auto& transcript = AgenticLoop::instance().root().transcript();
  check::expect(tool_content(transcript, "slow1").find("\"running_in_background\":true") != std::string::npos,
                "the slow call is answered as running: " + tool_content(transcript, "slow1"));
  check::expect(model.requests.size() == 4, "the ending waits for the tool and shows its result first");
  if (model.requests.size() < 4) return;
  check::expect(model.requests[1].find("are you still there?") != std::string::npos,
                "the second request carries the message");
  const std::string late = model.requests[3];
  check::expect(late.find("ran in the background") != std::string::npos &&
                    late.find("slow1") != std::string::npos && late.find("done_after") != std::string::npos,
                "the result arrives later under its call id");
}

void without_a_message_a_slow_tool_is_waited_for() {
  ScriptedModel model({tool_reply("[" + slow_call("slow2", 1) + "]"), finish_task_and_quit_reply()});
  Config config = persistent_agent(model, "patient");
  config.background_after_seconds = 0.2;
  const RunOutcome outcome = AgenticLoop::instance().run_agent(config, "book");
  check::expect_eq(outcome.stop_reason, std::string("ends_loop"), "the run finishes");
  const auto& transcript = AgenticLoop::instance().root().transcript();
  check::expect(tool_content(transcript, "slow2").find("done_after") != std::string::npos,
                "nobody waiting, so the call is answered by its result");
}

void termination_stops_a_run_as_resumable() {
  ScriptedModel model({tool_reply("[" + sleep_call("s1", 30) + "]")});
  Config config = persistent_agent(model, "stopped");

  std::thread stopper([] {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    AgenticLoop::request_termination();
  });
  const auto started = std::chrono::steady_clock::now();
  const RunOutcome outcome = AgenticLoop::instance().run_agent(config, "long work");
  stopper.join();

  check::expect_eq(outcome.stop_reason, std::string("terminated"), "the run says it was stopped");
  check::expect_eq(outcome.exit_code, static_cast<int>(kUnfinished), "as resumable, not failed");
  check::expect(!outcome.steps_abandoned, "its step ended in time");
  check::expect(std::chrono::steady_clock::now() - started < std::chrono::seconds(5), "promptly");
  const auto journal = read_jsonl(config.agent_dir() / "journal.jsonl");
  check::expect(journal.size() == 2 && journal[1].value("stop_reason", "") == "terminated",
                "and the journal records it");

  ScriptedModel again({finish_task_and_quit_reply()});
  again.point(config);
  check::expect_eq(AgenticLoop::instance().run_agent(config, "next").stop_reason,
                   std::string("ends_loop"), "the request does not stop the next run");
}

void a_model_repeating_the_same_calls_is_stopped() {
  std::vector<std::string> same(10, tool_reply("[" + echo_call("c", 7) + "]"));
  ScriptedModel model(same);
  Config config = load_into_temp_home();
  model.point(config);
  Agent agent(config, config.agent_role, "go");
  run_until_stop(agent);
  check::expect(agent.stop_reason().starts_with("repeating"), "stopped as repeating: " + agent.stop_reason());
  check::expect_eq(agent.turns(), 6, "on the sixth identical turn");
  check::expect_eq(exit_code_for(agent.stop_reason()), static_cast<int>(kUnfinished), "as resumable");

  std::vector<std::string> varied;
  for (int i = 0; i < 8; ++i) varied.push_back(tool_reply("[" + echo_call("c", i) + "]"));
  ScriptedModel model2(varied);
  model2.point(config);
  Agent agent2(config, config.agent_role, "go");
  run_until_stop(agent2);
  check::expect_eq(agent2.stop_reason(), std::string("ends_loop"), "different calls each turn are not a loop");
}

void a_text_result_stays_text() {
  RunOutcome outcome{"ends_loop", kFinished, 1, 0.0, {}, "plain words"};
  check::expect_eq(outcome.to_json()["result"].get<std::string>(), std::string("plain words"),
                   "a non-JSON result is not mangled");
  check::expect(outcome.to_json()["run_dir"].is_null(), "and a run that wrote nothing has no directory");
}

int main() {
  ::setenv("HARNESS_TEST_ALLOWED", "visible", 1);
  ::setenv("HARNESS_TEST_KEY", "not-a-real-key", 1);

  the_constructor_writes_header_system_and_user_once();
  a_failed_step_appends_without_rewriting_the_prefix();
  the_prefix_reconstructs_what_the_model_would_see();
  logging_off_creates_no_run_directory();
  an_echo_tool_call_runs_the_fixture_script();
  finish_task_and_quit_stops_without_a_child();
  exec_and_ends_loop_runs_then_stops();
  finish_beside_a_running_tool_waits_for_it();
  parallel_calls_sit_on_the_agent_together();
  the_sleep_budget_refuses_a_wait();
  one_sleep_call_cannot_exceed_its_cap();
  echo_and_sleep_sit_together();
  sleep_waits_the_requested_duration();
  sleep_rejects_a_bad_seconds();
  a_large_tool_result_is_truncated_on_the_next_request();
  over_the_trigger_the_oldest_work_is_summarized();
  a_summary_that_does_not_compress_is_refused();
  every_request_answers_all_of_its_tool_calls();
  exit_codes_separate_finished_unfinished_and_failed();
  the_dollar_budget_stops_the_run();
  the_context_provider_reaches_the_system_prompt();
  a_failing_context_provider_stops_the_run();
  the_context_budget_reaches_the_provider_and_binds();
  a_failing_ending_tool_does_not_end_the_run();
  a_transient_failure_ends_the_step_not_the_run();
  repeated_failure_stops_loudly();
  a_subagent_answers_with_its_ending_call();
  a_subagent_that_does_not_answer_fails_the_call();
  a_call_picks_its_subagent_by_value();
  cached_input_is_priced_as_a_cache_hit();
  concurrent_writers_never_interleave();
  a_torn_line_does_not_take_the_next_with_it();
  a_persistent_agent_works_and_keeps_its_runs_at_home();
  a_second_run_of_the_same_agent_is_refused();
  a_run_that_fails_still_records_its_end();
  a_text_result_stays_text();
  a_waiting_message_reaches_the_model_before_its_first_turn();
  a_message_cuts_a_sleep_short_and_is_delivered();
  a_message_no_turn_answered_waits_for_the_next_run();
  a_message_gets_a_turn_while_a_slow_tool_runs();
  without_a_message_a_slow_tool_is_waited_for();
  termination_stops_a_run_as_resumable();
  a_model_repeating_the_same_calls_is_stopped();
  a_picture_follows_the_whole_tool_group();
  a_picture_that_is_not_there_fails_the_call();
  return check::report("agent");
}
