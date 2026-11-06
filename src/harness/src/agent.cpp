#include <harness/agent.h>
#include <harness/agentic_loop.h>
#include <harness/compaction.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <harness/prompt.h>
#include <harness/time.h>
#include <harness/tokenizer.h>

namespace Harness {

std::filesystem::path new_run_dir(const Config& config, const std::string& role) {
  return config.runs_dir() / role / std::to_string(utc_timestamp_ms());
}

Agent::Agent(const Config& config, const std::string& role, const std::string& task)
    : Agent(config, role, task, new_run_dir(config, role)) {}

Agent::Agent(const Config& config, const std::string& role, const std::string& task,
             std::filesystem::path run_dir)
    : Agent(config, role, task, run_dir,
            std::make_shared<UsageLedger>(config.home, config.agent_id, run_dir)) {}

Agent::Agent(const Config& config, const std::string& role, const std::string& task,
             std::filesystem::path run_dir, std::shared_ptr<UsageLedger> ledger)
    : config_(config),
      provider_(config),
      role_(role),
      log_(std::move(run_dir), config.logging),
      ledger_(std::move(ledger)) {
  if (!log_.ok()) {
    halted_.store(true);
    stop_reason_ = "log_failed";
    return;
  }

  if (!log_.header(role, tool_schemas(config.tools), config.model.id)) {
    halted_.store(true);
    stop_reason_ = "log_failed";
    return;
  }

  // Whatever the run needs to know that a prompt file cannot hold. It runs before
  // the first model call because its output is part of the cached prefix, and a
  // run that cannot read its own context should not start: an agent working from
  // state it failed to load is worse than one that did not run.
  std::string context;
  if (config.context.is_set()) {
    const SubprocessResult fetched = run_context(config);
    if (!fetched.ok()) {
      push_message(ChatMessage{"system", build_prompt(config, "").joined(), {}, {}, {}});
      halt("context_unavailable: " + fetched.error);
      return;
    }
    context = fetched.value.is_string() ? fetched.value.get<std::string>() : fetched.value.dump();
    if (config.context.max_tokens > 0) {
      const std::int64_t tokens = count_tokens(context);
      if (tokens > config.context.max_tokens) {
        push_message(ChatMessage{"system", build_prompt(config, "").joined(), {}, {}, {}});
        halt("context_unavailable: the context is " + std::to_string(tokens) +
             " tokens, over its max_tokens of " + std::to_string(config.context.max_tokens));
        return;
      }
    }
  }

  push_message(ChatMessage{"system", build_prompt(config, context).joined(), {}, {}, {}});
  if (halted()) return;
  push_message(ChatMessage{"user", task, {}, {}, {}});
}

Agent::~Agent() = default;

void Agent::push_message(ChatMessage message) {
  transcript_.push_back(std::move(message));
  if (!log_.message(transcript_.back())) {
    halted_.store(true);
    if (stop_reason_.empty()) stop_reason_ = "log_failed";
  }
}

// Steady-clock milliseconds. Retry deadlines cross threads, so they are a plain
// integer rather than a time_point.
std::int64_t Agent::steady_now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

int exit_code_for(std::string_view stop_reason) {
  if (stop_reason == "ends_loop") return kFinished;
  if (stop_reason == "agent_busy") return kBusy;
  // The model stopped talking without calling its terminating tool, so it did not
  // say it was done — that is unfinished work, not a completed task.
  if (stop_reason == "no_tool_calls") return kUnfinished;
  // Whoever stopped it decides whether it continues; nothing about it failed.
  if (stop_reason == "terminated") return kUnfinished;
  if (stop_reason == "max_turns" || stop_reason == "wall_clock" || stop_reason.starts_with("repeating") ||
      stop_reason == "context_exhausted" || stop_reason.starts_with("usd_budget")) {
    return kUnfinished;
  }
  return kFailed;
}

void Agent::halt(std::string_view reason) {
  stop_reason_ = std::string(reason);
  halted_.store(true);
  log_.stop(reason);
}

void Agent::record_usage(nlohmann::json call) {
  call["role"] = role_;
  call["caller_run_dir"] = run_dir().string();
  if (!ledger_->record(std::move(call))) {
    halted_.store(true);
    if (stop_reason_.empty()) stop_reason_ = "usage_ledger_failed";
  }
}

double Agent::charge(std::string_view purpose, const ChatResponse& response) {
  const ModelEndpoint& model = config_.model;
  const double cost =
      model.cost_usd(response.input_tokens, response.cached_input_tokens, response.output_tokens);
  spent_usd_ += cost;
  nlohmann::json call{{"purpose", purpose},
                      {"status", "ok"},
                      {"model_id", response.model_id},
                      {"wire_model_id", model.wire_model_id},
                      {"priced", model.priced},
                      {"input_tokens", response.input_tokens},
                      {"cached_input_tokens", response.cached_input_tokens},
                      {"output_tokens", response.output_tokens},
                      {"cost_usd", cost},
                      {"duration_ms", response.duration_ms}};
  if (response.first_token_ms >= 0) call["first_token_ms"] = response.first_token_ms;
  record_usage(std::move(call));
  return cost;
}

// Providers do not bill a refused request, but one that timed out may have run;
// the line says which happened, and costs nothing because nothing is known.
void Agent::record_failed_call(std::string_view purpose, const ProviderError& error) {
  record_usage({{"purpose", purpose},
                {"status", "error"},
                {"http_status", error.status},
                {"error", error.message.substr(0, 500)},
                {"model_id", error.model_id},
                {"input_tokens", 0},
                {"cached_input_tokens", 0},
                {"output_tokens", 0},
                {"cost_usd", 0.0}});
}

bool Agent::halt_if_over_budget() {
  if (config_.budget.max_turns > 0 && turns_ >= config_.budget.max_turns) {
    halt("max_turns");
    return true;
  }
  if (config_.budget.usd > 0.0 && spent_usd_ >= config_.budget.usd) {
    std::ostringstream spent;
    spent.setf(std::ios::fixed);
    spent.precision(4);
    spent << spent_usd_;
    halt("usd_budget: spent $" + spent.str() + " of $" + std::to_string(config_.budget.usd));
    return true;
  }
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started_)
          .count();
  if (config_.budget.wall_clock_seconds > 0 && elapsed >= config_.budget.wall_clock_seconds) {
    halt("wall_clock");
    return true;
  }
  return false;
}

// The picture contract is checked here rather than trusted: a path that does not
// resolve fails this call, where the model can see it, instead of the next request.
static std::optional<std::string> unpack_images(const nlohmann::json& value, std::string& content,
                                                std::vector<std::string>& images) {
  if (!value.is_object() || !value.contains("content") || !value.contains("images") ||
      !value["images"].is_array()) {
    return "a returns_images tool must answer {\"content\": ..., \"images\": [paths]}";
  }
  for (const auto& entry : value["images"]) {
    if (!entry.is_string()) return std::string("each image must be a path string");
    const std::filesystem::path path(entry.get<std::string>());
    if (!path.is_absolute()) return "image path is not absolute: " + path.string();
    if (!std::filesystem::is_regular_file(path)) return "image is not a file: " + path.string();
    if (image_media_type(path).empty()) return "image is not png, jpeg, webp or gif: " + path.string();
    images.push_back(path.string());
  }
  const nlohmann::json& body = value["content"];
  content = body.is_string() ? body.get<std::string>() : body.dump();
  return std::nullopt;
}

void Agent::collect_finished_tools() {
  const auto now = std::chrono::steady_clock::now();
  for (InFlightTool& tool : in_flight_tools_) {
    if (tool.finished) continue;
    if (tool.subagent) {
      // Halted is set mid-step; the step is over only once it lets go.
      const Agent& child = *tool.subagent;
      if (child.halted() && !child.step_in_progress()) {
        spent_usd_ += child.spent_usd();
        if (child.stop_reason() == "ends_loop") {
          tool.content = child.result();
        } else {
          tool.content = "subagent '" + tool.name + "' stopped without answering: " +
                         child.stop_reason() + " (transcript: " + child.run_dir().string() + ")";
          tool.failed = true;
        }
        tool.finished = true;
      }
      continue;
    }
    if (tool.child) {
      if (!tool.child->still_running(0)) {
        const SubprocessResult result = tool.child->take_result();
        tool.content = result.ok() ? result.value.dump() : result.error;
        tool.failed = !result.ok();
        const ToolSpec* spec = config_.find_tool(tool.name);
        if (result.ok() && spec != nullptr && spec->returns_images) {
          if (const auto problem = unpack_images(result.value, tool.content, tool.images)) {
            tool.content = *problem;
            tool.images.clear();
            tool.failed = true;
          }
        }
        tool.finished = true;
      }
      continue;
    }
    if (tool.sleep_until) {
      const bool background_done = std::any_of(
          in_flight_tools_.begin(), in_flight_tools_.end(),
          [](const InFlightTool& other) { return other.answered && other.finished; });
      if (now >= *tool.sleep_until) {
        tool.content = nlohmann::json{{"slept", tool.sleep_seconds}}.dump();
        tool.finished = true;
      } else if (background_done || inbox_has_new()) {
        const double left = std::chrono::duration<double>(*tool.sleep_until - now).count();
        tool.content = nlohmann::json{{"slept", tool.sleep_seconds - left},
                                      {"woken_by", background_done ? "background_result" : "message"}}.dump();
        tool.finished = true;
      }
    }
  }
}

// Someone waiting must not wait for a slow tool. A message lets every call that has
// run past the threshold be answered as still running, so the model gets a turn; the
// tool keeps running and its result follows as a message. Ending and sleeping calls
// are left alone: one finishes the run, the other already wakes on a message.
bool Agent::background_slow_tools() {
  if (config_.background_after_seconds < 0 || !inbox_has_new()) return false;
  const auto now = std::chrono::steady_clock::now();
  const auto after = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
      std::chrono::duration<double>(config_.background_after_seconds));
  bool any = false;
  for (InFlightTool& tool : in_flight_tools_) {
    if (tool.finished || tool.backgrounded || tool.ends_loop || tool.sleep_until) continue;
    if (now - tool.started >= after) {
      tool.backgrounded = true;
      any = true;
    }
  }
  return any;
}

bool Agent::has_unanswered_calls() const {
  return std::any_of(in_flight_tools_.begin(), in_flight_tools_.end(),
                     [](const InFlightTool& tool) { return !tool.answered; });
}

void Agent::deliver_background_results() {
  if (background_results_.empty()) return;
  std::string text = "Results of calls that ran in the background:";
  for (InFlightTool& tool : background_results_) {
    text += "\n\n" + tool.name + " (call_id " + tool.tool_call_id + ")" + (tool.failed ? ", failed" : "") +
            ":\n" + tool.content;
    if (!tool.images.empty()) {
      pending_image_sources_ += (pending_image_sources_.empty() ? "" : ", ") + tool.name + " (" +
                                tool.tool_call_id + "): " + std::to_string(tool.images.size());
      pending_images_.insert(pending_images_.end(), tool.images.begin(), tool.images.end());
    }
  }
  background_results_.clear();
  push_message(ChatMessage{"user", text, {}, {}, {}});
}

void Agent::dispatch_tools(const std::vector<ToolCall>& calls) {
  for (const ToolCall& call : calls) {
    InFlightTool tool;
    tool.tool_call_id = call.id;
    tool.name = call.name;

    if (call.name == "sleep") {
      if (!call.arguments.is_object() || !call.arguments.contains("seconds") ||
          !call.arguments.at("seconds").is_number()) {
        tool.content = "sleep requires a non-negative seconds number";
        tool.finished = true;
      } else {
        const double seconds = call.arguments.at("seconds").get<double>();
        const double cap = config_.budget.sleep_seconds;
        if (seconds < 0) {
          tool.content = "sleep requires a non-negative seconds number";
          tool.finished = true;
        } else if (const double most = config_.budget.sleep_call_seconds; most >= 0 && seconds > most) {
          tool.content = "sleep refused: one call may wait at most " + std::to_string(int(most)) + " seconds";
          tool.failed = true;
          tool.finished = true;
        } else if (cap >= 0 && slept_seconds_ + seconds > cap) {
          tool.content = "sleep refused: this run has used its waiting time. "
                         "Do what you can now and end the run.";
          tool.failed = true;
          tool.finished = true;
        } else {
          slept_seconds_ += seconds;
          tool.sleep_seconds = seconds;
          tool.sleep_until =
              std::chrono::steady_clock::now() +
              std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                  std::chrono::duration<double>(seconds));
        }
      }
      in_flight_tools_.push_back(std::move(tool));
      continue;
    }

    const ToolSpec* spec = config_.find_tool(call.name);
    if (spec == nullptr) {
      tool.content = "unknown tool: " + call.name;
      tool.failed = true;
      tool.finished = true;
    } else {
      tool.ends_loop = spec->ends_loop;
      if (spec->starts_agent()) {
        start_subagent(tool, *spec, call);
      } else if (spec->exec.empty()) {
        tool.content = call.arguments.dump();
        tool.finished = true;
      } else {
        tool.child = start_tool(config_, *spec, call.arguments);
      }
    }
    in_flight_tools_.push_back(std::move(tool));
  }
}

// A tool call id is the provider's string; only its safe characters reach a path.
static std::string path_safe(std::string_view text) {
  std::string safe;
  for (const char c : text) {
    safe += (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '-' || c == '_') ? c : '_';
  }
  return safe.empty() ? "call" : safe;
}

// The arguments become the child's task verbatim. The child's role prompt is what
// says how to read them; the harness does not frame them.
void Agent::start_subagent(InFlightTool& tool, const ToolSpec& spec, const ToolCall& call) {
  const Config* chosen = spec.agent_config.get();
  if (!spec.agent_argument.empty()) {
    const auto value = call.arguments.is_object() ? call.arguments.value(spec.agent_argument, nlohmann::json())
                                                  : nlohmann::json();
    const auto found = value.is_string() ? spec.agent_choices.find(value.get<std::string>())
                                         : spec.agent_choices.end();
    if (found == spec.agent_choices.end()) {
      std::string known;
      std::size_t listed = 0;
      for (const auto& [name, unused] : spec.agent_choices) {
        (void)unused;
        if (++listed > 20) {
          known += ", …";
          break;
        }
        known += (known.empty() ? "" : ", ") + name;
      }
      tool.content = "no agent for " + spec.agent_argument + " " + value.dump() + "; known: " + known;
      tool.failed = true;
      tool.finished = true;
      return;
    }
    chosen = found->second.get();
  }
  const Config& child_config = *chosen;
  std::filesystem::path child_dir =
      run_dir() / "subagents" / (spec.name + "-" + path_safe(call.id));
  subagents_.push_back(std::make_unique<Agent>(child_config, child_config.agent_role,
                                               call.arguments.dump(), std::move(child_dir),
                                               ledger_));
  tool.subagent = subagents_.back().get();
}

// Summarization sees the span at full fidelity. Truncating first and summarizing
// afterwards — which is the usual order — builds the summary from mutilated
// inputs, losing exactly what it existed to preserve.
bool Agent::summarize_span(const nlohmann::json& tools, std::size_t cut) {
  std::string instruction(kDefaultCompactorInstruction);
  if (!config_.compaction.compactor_role.empty()) {
    const std::filesystem::path prompt =
        config_.prompt_path(config_.compaction.compactor_role + ".md");
    std::ifstream stream(prompt);
    if (!stream) {
      log_.summarize_failed("cannot read compactor role: " + prompt.string(), {});
      return false;
    }
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    instruction = buffer.str();
  }

  std::vector<ChatMessage> request;
  request.push_back(ChatMessage{"system", instruction, {}, {}, {}});
  request.push_back(
      ChatMessage{"user", build_compaction_request(transcript_, cut), {}, {}, {}});

  const std::int64_t before = prompt_tokens(transcript_, tools);
  const auto response =
      provider_.chat(request, nlohmann::json::array());
  if (response) {
    charge("summarize", *response);
  } else {
    record_failed_call("summarize", response.error());
  }
  if (halted()) return false;
  if (!response || response->message.content.empty()) {
    const std::string why = response ? "compactor returned nothing" : response.error().message;
    log_.summarize_failed(why, config_.model.id);
    return false;
  }

  const std::vector<ChatMessage> span(transcript_.begin() + static_cast<std::ptrdiff_t>(kProtectedPrefixSize),
                                      transcript_.begin() + static_cast<std::ptrdiff_t>(cut));
  std::vector<ChatMessage> carried;
  for (const ChatMessage& message : span) {
    if (is_summary_message(message)) carried.push_back(message);
  }
  const std::int64_t span_tokens = prompt_tokens(span, nlohmann::json::array());
  const std::int64_t carried_tokens =
      carried.empty() ? 0 : prompt_tokens(carried, nlohmann::json::array());
  if (!summary_compresses(count_tokens(response->message.content), span_tokens, carried_tokens)) {
    log_.summarize_failed("summary of " + std::to_string(count_tokens(response->message.content)) +
                              " tokens does not compress a span of " + std::to_string(span_tokens),
                          config_.model.id);
    return false;
  }
  transcript_ = build_compacted_transcript(transcript_, cut, response->message.content);
  log_.summarize(cut, before, prompt_tokens(transcript_, tools), response->model_id,
                 response->message.content);
  return true;
}

std::int64_t Agent::measured_tokens(const nlohmann::json& tools) const {
  return static_cast<std::int64_t>(static_cast<double>(prompt_tokens(transcript_, tools)) *
                                   token_scale_);
}

// A count far from ours is a provider that does not report usage, or reports it
// some other way, rather than a different tokenizer; those differ by tens of percent.
void Agent::calibrate(std::int64_t counted, const ChatResponse& response) {
  if (counted <= 0 || response.input_tokens <= 0) return;
  const double scale =
      static_cast<double>(response.input_tokens) / static_cast<double>(counted);
  if (scale >= 0.5 && scale <= 2.0) token_scale_ = scale;
}

// Summarize first, at full fidelity, and again while still over: each pass folds
// the earlier summary in. Truncate only what summarizing could not reach, or when
// it failed. A compaction failure must never end a run that could have continued
// on less context.
bool Agent::compact_if_needed(const nlohmann::json& tools) {
  const std::int64_t window = config_.model.context_tokens;
  const std::int64_t trigger = config_.compaction.trigger(window);
  if (measured_tokens(tools) < trigger) return true;

  for (int pass = 0; pass < kMaxSummaryPasses && measured_tokens(tools) >= trigger; ++pass) {
    const std::size_t cut =
        select_compaction_cut(transcript_, tools, config_.compaction.target_compaction_rate);
    // A span holding nothing but the last summary would spend a call to say it again.
    std::size_t work = 0;
    for (std::size_t i = kProtectedPrefixSize; i < cut && i < transcript_.size(); ++i) {
      if (!is_summary_message(transcript_[i])) ++work;
    }
    if (work == 0) break;
    const bool summarized = summarize_span(tools, cut);
    if (halted()) return false;
    if (!summarized) break;
  }
  if (measured_tokens(tools) < trigger) return true;

  const CompactResult compacted =
      compact_transcript(transcript_, tools, config_.compaction, window, token_scale_);
  for (const CompactCut& cut : compacted.cuts) {
    if (!log_.compact(cut.tool_call_id, cut.chars_before, cut.chars_after)) {
      halted_.store(true);
      if (stop_reason_.empty()) stop_reason_ = "log_failed";
      return false;
    }
  }
  if (compacted.outcome == CompactOutcome::context_exhausted) {
    halt("context_exhausted");
    return false;
  }
  return true;
}

void Agent::run_step() {
  const auto done = [this] {
    turns_seen_.store(turns_);
    spent_seen_.store(spent_usd_);
    step_in_progress_.store(false);
  };
  if (termination_requested_.load()) {
    halt("terminated");
    done();
    return;
  }

  for (auto& subagent : subagents_) {
    subagent->schedule_step();
  }

  collect_finished_tools();

  bool any_finished = false;
  for (const InFlightTool& tool : in_flight_tools_) {
    if (tool.finished) any_finished = true;
  }
  const bool unanswered = has_unanswered_calls();
  const bool backgrounded = unanswered && background_slow_tools();
  if (!in_flight_tools_.empty() && !any_finished && !backgrounded && (unanswered || ending_)) {
    halt_if_over_budget();
    done();
    return;
  }

  step_agent();
  done();
}

bool Agent::inbox_has_new() {
  if (!inbox_) return false;
  const std::int64_t now = steady_now_ms();
  if (now - inbox_checked_ms_ < 500) return false;
  inbox_checked_ms_ = now;
  return inbox_->has_new();
}

// A message counts as delivered once a turn has answered it: one that reached
// the transcript of a run which then failed stays in new/ for the next run.
bool Agent::deliver_messages() {
  if (!inbox_) return true;
  std::vector<InboxMessage> fresh;
  for (InboxMessage& message : inbox_->waiting()) {
    if (std::find(delivering_.begin(), delivering_.end(), message.id) == delivering_.end()) {
      fresh.push_back(std::move(message));
    }
  }
  if (fresh.empty()) return true;
  push_message(ChatMessage{"user", Inbox::format(fresh), {}, {}, {}});
  for (const InboxMessage& message : fresh) delivering_.push_back(message.id);
  return !halted();
}

void Agent::step_agent() {
  for (std::size_t i = 0; i < in_flight_tools_.size();) {
    InFlightTool& tool = in_flight_tools_[i];
    if (!tool.finished) {
      if (tool.backgrounded && !tool.answered) {
        push_message(ChatMessage{"tool",
                                 nlohmann::json{{"running_in_background", true},
                                                {"call_id", tool.tool_call_id}}.dump(),
                                 {}, {}, tool.tool_call_id});
        tool.answered = true;
        if (halted()) return;
      }
      ++i;
      continue;
    }
    if (tool.answered) {
      background_results_.push_back(std::move(tool));
      in_flight_tools_.erase(in_flight_tools_.begin() + i);
      continue;
    }
    push_message(ChatMessage{"tool", tool.content, {}, {}, tool.tool_call_id});
    if (!tool.images.empty()) {
      pending_image_sources_ += (pending_image_sources_.empty() ? "" : ", ") + tool.name + " (" +
                                tool.tool_call_id + "): " + std::to_string(tool.images.size());
      pending_images_.insert(pending_images_.end(), tool.images.begin(), tool.images.end());
    }
    // A failed ending tool does not end the run: the model is handed the error
    // and can try again, exactly as with any other tool failure. Ending here
    // would report success while the work it was supposed to do did not happen.
    if (tool.ends_loop && !tool.failed) {
      ending_ = true;
      result_ = tool.content;
    } else if (tool.failed) {
      ending_ = false;
    }
    in_flight_tools_.erase(in_flight_tools_.begin() + i);
    if (halted()) return;
  }
  // An ending call beside other calls waits for them: halting now would drop
  // their work, and a sibling that fails hands the model its error instead.
  // Calls still running in the background are waited for too, and a result that
  // arrives after the model chose to end is shown to it before the run ends.
  const bool unanswered = has_unanswered_calls();
  if (ending_ && !unanswered) {
    if (!in_flight_tools_.empty()) return;
    if (background_results_.empty()) {
      halt("ends_loop");
      return;
    }
    ending_ = false;
  }

  // Every tool call in a group must be answered before the next request. Sending
  // one while a sibling is still running leaves an unanswered tool_call_id, and
  // the provider rejects the whole conversation rather than the missing part.
  if (unanswered) return;

  deliver_background_results();
  if (halted()) return;

  if (!pending_images_.empty()) {
    ChatMessage pictures{"user", "Images returned by " + pending_image_sources_ + ".", {}, {}, {}};
    pictures.images = std::move(pending_images_);
    pending_images_.clear();
    pending_image_sources_.clear();
    push_message(std::move(pictures));
    if (halted()) return;
  }

  if (halt_if_over_budget()) return;
  if (!deliver_messages()) return;

  const nlohmann::json tools = tool_schemas(config_.tools);
  if (!compact_if_needed(tools)) return;

  const std::int64_t counted = prompt_tokens(transcript_, tools);
  const auto response = provider_.chat(transcript_, tools);
  if (!response) {
    const ProviderError& error = response.error();
    log_.turn_error(turns_ + 1, error.message, error.model_id, error.status);
    record_failed_call("turn", error);
    if (halted()) return;

    // A transient failure ends the step, not the run. Nothing about the
    // transcript changed, so the next step retries exactly this state.
    if (is_retryable(error.status) && retry_attempt_ + 1 < config_.retry.attempts) {
      ++retry_attempt_;
      const int delay =
          retry_delay_ms(retry_attempt_, error.retry_after_seconds, config_.retry);
      retry_at_ms_.store(steady_now_ms() + delay);
      log_.retried(turns_ + 1, retry_attempt_, error.model_id, error.status);
      return;
    }

    halt("provider_error: " + std::to_string(error.status) + " from '" + error.model_id +
         "' after " + std::to_string(retry_attempt_ + 1) + " attempt(s): " + error.message);
    return;
  }
  retry_attempt_ = 0;
  ++turns_;
  calibrate(counted, *response);

  const double cost = charge("turn", *response);
  if (halted()) return;

  if (!log_.turn(turns_, *response, cost, spent_usd_)) {
    halted_.store(true);
    if (stop_reason_.empty()) stop_reason_ = "log_failed";
    return;
  }

  push_message(response->message);
  if (halted()) return;
  for (const std::string& id : delivering_) {
    if (!inbox_->mark_delivered(InboxMessage{id, {}, {}, {}})) {
      halt("inbox_failed: cannot move message " + id + " out of new/");
      return;
    }
  }
  delivering_.clear();

  if (response->message.tool_calls.empty()) {
    halt("no_tool_calls");
    return;
  }

  // A model sending the very same calls turn after turn is stuck, and every repeat
  // costs a turn. A later run starts from a fresh context, which usually frees it.
  nlohmann::json calls = nlohmann::json::array();
  for (const ToolCall& call : response->message.tool_calls) calls.push_back({call.name, call.arguments});
  const std::string signature = calls.dump();
  identical_turns_ = signature == last_calls_ ? identical_turns_ + 1 : 1;
  last_calls_ = signature;
  if (identical_turns_ >= kMaxIdenticalTurns) {
    halt("repeating: the same tool calls " + std::to_string(identical_turns_) + " turns in a row");
    return;
  }

  dispatch_tools(response->message.tool_calls);
}

void Agent::schedule_step() {
  if (step_in_progress() || halted()) {
    return;
  }
  if (retry_at_ms_.load() > steady_now_ms()) {
    return;  // backing off from a failed call; the same state is retried when due
  }

  step_in_progress_.store(true);
  AgenticLoop::instance().agent_steps().submit([this]() { run_step(); });
}

}  // namespace Harness
