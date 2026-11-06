#pragma once

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace Harness {

// One endpoint the harness may talk to, speaking the OpenAI chat-completions
// wire format. Anything that speaks it works: a hosted provider, a compatibility
// endpoint, or a local server.
//
// A model is not a name — it is a URL, a credential, and what that endpoint
// happens to call the model. Carrying only a string forces every one of those
// into the binary.
struct ModelEndpoint {
  std::string id;             // our name for it; what a transcript records
  std::string base_url;       // e.g. https://api.openai.com/v1
  std::string wire_model_id;  // what the endpoint calls it, sent as "model"

  // The variable holding the key, never the key. A config gets logged, committed
  // and diffed; the same rule as tool credentials.
  std::string api_key_env;

  // Sent with every request to this endpoint. Where a provider-specific header
  // goes, so the harness needs no field per vendor.
  std::map<std::string, std::string> headers;

  // Merged into the request body. Where reasoning_effort, temperature or any
  // other provider knob goes, for the same reason.
  nlohmann::json params;

  // The endpoint's context window in the harness tokenizer's units. Per model
  // because it varies by an order of magnitude between them, and compaction
  // measures the request against it before sending.
  std::int64_t context_tokens = 0;

  // Dollars per million tokens. Required only when budget.usd is set: a dollar
  // ceiling cannot be enforced against an endpoint whose price was never
  // declared, and guessing one would be worse than refusing.
  double input_price_per_mtok = 0.0;
  double output_price_per_mtok = 0.0;

  // What a prompt-cache hit costs. Unset means the full input price: charging a
  // hit as a miss overstates spend, which a ceiling can live with.
  std::optional<double> cached_input_price_per_mtok;

  // Absent is not the same as zero: a self-hosted endpoint is genuinely free,
  // while an unpriced one would silently contribute nothing to the ceiling.
  bool priced = false;

  // input_tokens includes the cached ones, as the wire reports it.
  double cost_usd(std::int64_t input_tokens, std::int64_t cached_input_tokens,
                  std::int64_t output_tokens) const {
    const std::int64_t cached = std::clamp<std::int64_t>(cached_input_tokens, 0, input_tokens);
    return (static_cast<double>(input_tokens - cached) * input_price_per_mtok +
            static_cast<double>(cached) *
                cached_input_price_per_mtok.value_or(input_price_per_mtok) +
            static_cast<double>(output_tokens) * output_price_per_mtok) /
           1000000.0;
  }
};

// Endpoints fail transiently all the time. Without this a single 429 ends a run
// mid-way through, having already spent the tokens that got it there.
struct Retry {
  int attempts = 3;         // consecutive failures tolerated before the run ends
  int base_delay_ms = 500;  // doubled each consecutive failure, then jittered
  int max_delay_ms = 30000;
};

// When the request the harness is about to send reaches trigger_tokens, the
// oldest work is folded into a summary, and old tool results are truncated only
// if summarizing cannot get it back under.
struct Compaction {
  // An absolute count, not a share of the window: a window of a million tokens
  // says nothing about how much context a turn should carry, and every token on
  // it is paid for and waited on each turn. 0 means half the window.
  std::int64_t trigger_tokens = 0;

  // How much of the transcript one compaction folds into a summary. A rate
  // rather than a target utilization: it is independent of window size and
  // bounds the scope of a single compaction, so one expensive call buys a
  // predictable amount of room instead of leaving the run oscillating at the
  // threshold.
  double target_compaction_rate = 0.5;

  // A role in the prompt library that writes the summary. Absent means the
  // harness's own generic instruction; a consumer knows better what is worth
  // keeping, and says so here.
  std::string compactor_role;

  // What a pruned tool result is cut down to.
  std::size_t tool_output_max_chars = 2000;

  // Recent turns are left intact: the model needs its immediate working state
  // far more than it needs the twentieth query result from an hour ago.
  int protect_recent_messages = 8;

  // So is the opening. The first tool results usually establish the working set,
  // and dropping them makes the agent fetch it all again — costing more than the
  // prune saved. The task itself is never a tool result and so is never pruned.
  int protect_leading_messages = 4;

  std::int64_t trigger(std::int64_t context_tokens) const {
    return trigger_tokens > 0 ? trigger_tokens : context_tokens / 2;
  }
};

// Fetches whatever a run needs to know that a prompt file cannot hold: this
// client's chart of accounts, the period being closed, the coding rules learned
// so far. Run once at the start, on the same subprocess protocol as a tool.
//
// Its output goes into the first user message rather than the system prompt. The
// system prompt is the cached prefix, and prefix caching is byte-exact — putting
// per-run content there would cold-start the cache on every run.
struct ContextProvider {
  std::vector<std::string> exec;
  std::vector<std::string> env;
  std::size_t max_output_bytes = 256 * 1024;

  // The context's size in the harness tokenizer's units. Handed to the provider on
  // stdin so it can choose what to leave out; a context over it stops the run,
  // because silently cutting it would drop whatever happened to come last.
  // Zero means unset.
  std::int64_t max_tokens = 0;

  bool is_set() const { return !exec.empty(); }
};

// A program a tool may run, declared once and referred to by name.
//
// There is deliberately no PATH lookup anywhere: PATH is how a tool silently
// runs a different interpreter than the one you tested against.
struct Executable {
  std::string path;

  // Optional arguments to run at load, requiring exit 0. Exists-and-executable
  // already catches a dangling venv symlink; this catches the interpreter that
  // stats fine and still will not start.
  std::vector<std::string> check;
};

// One tool the model may call.
//
// `ends_loop` marks a tool whose call terminates the run. It is orthogonal to
// having something to execute: a bare `finish_task_and_quit` ends without running anything,
// while a `submit_filing` could run and then end. A tool with nothing to execute
// and no `ends_loop` would do nothing at all, so it is rejected — except `sleep`,
// which the harness implements as a timer.
struct Config;

struct ToolSpec {
  std::string name;
  std::string description;
  nlohmann::json input_schema;

  // argv. The first element is either an absolute path or a name declared in
  // Config::executables. Any element containing a '/' or ${HARNESS_HOME} is a
  // path: it must be absolute after expansion, and required to exist.
  std::vector<std::string> exec;

  // Names pulled from the harness's own environment, for this tool only. The
  // config's `env` arrives regardless; this is how a credential reaches one tool
  // without reaching the others.
  std::vector<std::string> env;

  std::size_t max_output_bytes = 1024 * 1024;

  // With additionalProperties:false and a required list, the API guarantees the
  // arguments validate exactly. Worth insisting on when a tool's input ends up
  // in a ledger.
  bool strict = false;

  // Calling this tool stops the run. The consumer decides what it means.
  bool ends_loop = false;

  // The result is {"content": ..., "images": [absolute paths]}. Providers accept
  // pictures only from the user, so they follow the group's tool results as one
  // user message.
  bool returns_images = false;

  // A subagent: the spec of the agent a call to this tool starts, instead of a
  // subprocess. The call's arguments are the child's task, and what the child
  // passes to the tool that ends it is this call's result. Its own spec, so its
  // own model, tools and credentials — a child never inherits what its parent
  // may do.
  std::string agent;
  std::shared_ptr<Config> agent_config;  // loaded and validated with the parent

  // When the agent's file name holds `{argument}`, the call picks the child by
  // that argument's value, out of every spec the pattern matched at load. The
  // choices are fixed before the first token: a value matching none fails the call.
  std::string agent_argument;
  std::map<std::string, std::shared_ptr<Config>> agent_choices;

  bool starts_agent() const { return agent_config != nullptr || !agent_choices.empty(); }
  bool has_nothing_to_run() const { return exec.empty() && agent.empty(); }
};

struct Budget {
  std::int64_t tokens = 0;
  std::int64_t wall_clock_seconds = 0;
  // Zero means no turn cap: the run ends when the model calls a tool marked
  // `ends_loop`, or a budget is exhausted. Allowed only when such a tool exists,
  // otherwise nothing could ever stop the run.
  int max_turns = 0;

  // Optional, and the unit that actually matters. Zero means unset.
  double usd = 0.0;

  // Total seconds the sleep tool may wait in one run. Negative means no cap. A run
  // that serves someone waiting sets this, so a model can never sit out its budget.
  double sleep_seconds = -1.0;
  // The longest one sleep call may ask for. Negative means no cap.
  double sleep_call_seconds = -1.0;
};

struct Config {
  // The one endpoint every call goes to: turns, subagents' own specs aside, and
  // compaction summaries. There is no fallback: a run that silently moved to
  // another model would change its price and behavior without anyone seeing.
  ModelEndpoint model;

  // Everything for one installation: prompts, runs, and the directory tools work
  // in. From HARNESS_HOME, else ~/.harness. Never a config field — a config gets
  // committed, and a home is a property of the machine it runs on, not of the run.
  //
  // One home per customer is the intended shape, which is also why it is the
  // tools' working directory: whatever a tool writes relatively lands inside that
  // customer's directory rather than wherever the scheduler happened to start us.
  std::filesystem::path home;

  // Which role this agent plays. Resolved to <role>.md in the prompt library, so
  // a config names a role and the library holds them — the shape subagents will
  // need, where each names its own role against the same set.
  std::string agent_role;
  std::string role_prompt;  // the role file's contents, verbatim

  // Which persistent agent this config is. Present means the run owns a home
  // that outlives it: tools work there, runs and the journal are kept there, and
  // only one run of the agent may hold it at a time. Absent means a run leaves
  // nothing behind but its transcript.
  std::string agent_id;

  ContextProvider context;
  Compaction compaction;
  Retry retry;

  // Every program any tool may run. All of them are validated at load, whether
  // referenced or not: a stale entry pointing at a missing binary is a config
  // error worth surfacing.
  std::map<std::string, Executable> executables;

  // Run parameters — a client id, a period — handed to every tool and to the
  // context provider automatically. Not for secrets: a config file gets logged,
  // committed and diffed, and everything here reaches every child.
  //
  // A secret takes the other path: set in the harness's own environment and named
  // in one tool's `env`, so it never appears in a file and never reaches a tool
  // that did not ask for it.
  std::map<std::string, std::string> env;

  Budget budget;
  std::vector<ToolSpec> tools;

  // Whether the run writes transcript.jsonl under runs/. On by default: omitting
  // the field keeps the audit trail. false skips creating the directory at all.
  bool logging = true;

  // When a message arrives and a tool has been running this long, its call is answered
  // as running in the background and the model gets a turn. Negative means never.
  double background_after_seconds = -1.0;

  std::filesystem::path base_dir;  // directory holding the config file

  const ToolSpec* find_tool(std::string_view name) const;

  // Whether any declared tool can end the run.
  bool has_terminating_tool() const;

  std::filesystem::path prompt_library() const { return home / "prompts_library"; }
  std::filesystem::path runs_dir() const { return home / "runs"; }

  std::filesystem::path agent_dir() const {
    return agent_id.empty() ? std::filesystem::path{} : home / "agent_homes" / agent_id;
  }

  // Where tools and the context provider start: the agent's home when it has one.
  std::filesystem::path working_dir() const { return agent_id.empty() ? home : agent_dir(); }

  // Absolute path for a prompt inside the library, or empty when the name is
  // missing or escapes it.
  std::filesystem::path prompt_path(std::string_view name) const;

  // Every prompt the library holds, for a subagent to be checked against later.
  std::vector<std::string> available_prompts() const;

  // The value a tool would receive for `name`: the config's value if it declares
  // one, otherwise the harness's own environment. Nullopt when neither has it.
  std::optional<std::string> environment_value(const std::string& name) const;

  // Absolute path for a tool's argv[0], or empty if it names nothing declared.
  // Validation guarantees this never comes back empty at run time.
  std::string resolve_program(const std::string& program) const;
};

// Malformed JSON, a missing field and a broken interpreter are the same thing to
// a caller: the run cannot start.
struct ConfigError {
  std::string message;
};

// Parses, resolves paths, reads the system prompt, then validates everything it
// can reach — including running the interpreter. Nothing starts until this
// returns a value.
// Home is HARNESS_HOME, else ~/.harness. Tests pass a fixture directory.
std::filesystem::path default_home();

std::expected<Config, ConfigError> load_config(
    const std::filesystem::path& path, const std::filesystem::path& home = default_home());

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(ModelEndpoint, id, base_url, wire_model_id,
                                                  api_key_env, headers, params, context_tokens);
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(Compaction, trigger_tokens, tool_output_max_chars,
                                                  protect_recent_messages,
                                                  protect_leading_messages);
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(ContextProvider, exec, env, max_output_bytes,
                                                  max_tokens);
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(Executable, path, check);
inline void to_json(nlohmann::json& j, const ToolSpec& tool) {
  j = {{"name", tool.name},           {"description", tool.description},
       {"input_schema", tool.input_schema}, {"exec", tool.exec},
       {"env", tool.env},             {"max_output_bytes", tool.max_output_bytes},
       {"strict", tool.strict},       {"ends_loop", tool.ends_loop}};
  if (!tool.agent.empty()) j["agent"] = tool.agent;
  if (!tool.agent_choices.empty()) {
    j["agent_choices"] = nlohmann::json::array();
    for (const auto& [value, unused] : tool.agent_choices) j["agent_choices"].push_back(value);
  }
}
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(Budget, tokens, wall_clock_seconds, max_turns,
                                                  usd, sleep_seconds, sleep_call_seconds);

inline void to_json(nlohmann::json& j, const Config& config) {
  j = {{"model", config.model},
       {"home", config.home.string()},
       {"agent_role", config.agent_role},
       {"role_prompt", config.role_prompt},
       {"context", config.context},
       {"compaction", config.compaction},
       {"executables", config.executables},
       {"env", config.env},
       {"budget", config.budget},
       {"tools", config.tools},
       {"logging", config.logging},
       {"background_after_seconds", config.background_after_seconds},
       {"base_dir", config.base_dir.string()}};
}

}  // namespace Harness
