#include <harness/chat.h>
#include <harness/compaction.h>
#include <harness/config.h>
#include <harness/tokenizer.h>

#include <algorithm>
#include <string>
#include <vector>

#include "check.h"

using namespace Harness;

namespace {

ChatMessage msg(std::string role, std::string content, std::string tool_call_id = {}) {
  return ChatMessage{std::move(role), std::move(content), {}, {}, std::move(tool_call_id)};
}

std::string long_text(int lines) {
  std::string s;
  for (int i = 0; i < lines; ++i) {
    s += "row-";
    s += std::to_string(i);
    s += " unique payload line that should not merge away\n";
  }
  return s;
}

void cl100k_pins_known_strings() {
  check::expect_eq(count_tokens(""), std::int64_t{0}, "empty");
  check::expect_eq(count_tokens("hello world"), std::int64_t{2}, "hello world");
  check::expect_eq(count_tokens("hello"), std::int64_t{1}, "hello");
  check::expect_eq(count_tokens("a"), std::int64_t{1}, "a");
  check::expect_eq(count_tokens("Hello World"), std::int64_t{2}, "Hello World");
  check::expect_eq(count_tokens("don't"), std::int64_t{2}, "don't");
}

void prompt_tokens_grows_with_a_tool_result_and_includes_schemas() {
  std::vector<ChatMessage> messages = {msg("system", "be brief"), msg("user", "do it")};
  const nlohmann::json empty = nlohmann::json::array();
  const std::int64_t without_tools = prompt_tokens(messages, empty);

  nlohmann::json tools = nlohmann::json::array();
  tools.push_back({{"type", "function"},
                   {"function",
                    {{"name", "echo"},
                     {"description", "a deliberately wordy tool description for counting"},
                     {"parameters", {{"type", "object"}}}}}});
  const std::int64_t with_tools = prompt_tokens(messages, tools);
  check::expect(with_tools > without_tools, "tool schemas are counted");

  messages.push_back(msg("assistant", "calling"));
  messages.push_back(msg("tool", long_text(200), "c1"));
  const std::int64_t with_result = prompt_tokens(messages, tools);
  check::expect(with_result > with_tools, "a large tool result grows the count");
}

void oldest_middle_tool_result_is_cut() {
  std::vector<ChatMessage> messages = {
      msg("system", "sys"),
      msg("user", "the original task must survive"),
      msg("assistant", "go"),
      msg("tool", long_text(80), "old"),
      msg("assistant", "again"),
      msg("tool", long_text(80), "mid"),
      msg("assistant", "still"),
      msg("tool", long_text(80), "new"),
  };
  Compaction compaction;
  compaction.trigger_tokens = 1;
  compaction.tool_output_max_chars = 40;
  compaction.protect_leading_messages = 2;
  compaction.protect_recent_messages = 2;

  const auto result = compact_transcript(messages, nlohmann::json::array(), compaction, 50);
  check::expect(!result.cuts.empty(), "something was cut");
  check::expect_eq(messages[1].content, std::string("the original task must survive"),
                   "the user task is never cut");
  check::expect(messages[3].content.find(std::string(kTruncationMarker)) != std::string::npos,
                "the oldest eligible tool result is cut");
  check::expect(messages[5].content.find(std::string(kTruncationMarker)) != std::string::npos ||
                    messages[3].tool_call_id == result.cuts.front().tool_call_id,
                "cuts start at the oldest eligible");
  check::expect(messages[7].content.find(std::string(kTruncationMarker)) == std::string::npos,
                "the recent tool result is protected");
}

void a_cut_message_is_not_cut_again() {
  std::vector<ChatMessage> messages = {msg("tool", long_text(80), "t1")};
  Compaction compaction;
  compaction.trigger_tokens = 40;
  compaction.tool_output_max_chars = 30;
  compaction.protect_leading_messages = 0;
  compaction.protect_recent_messages = 0;

  const auto first = compact_transcript(messages, nlohmann::json::array(), compaction, 80);
  check::expect_eq(first.cuts.size(), std::size_t{1}, "one cut");
  const std::string after_first = messages[0].content;
  check::expect(after_first.ends_with(std::string(kTruncationMarker)), "marker present");
  check::expect_eq(after_first.size(), 30 + kTruncationMarker.size(),
                   "kept prefix plus marker");

  const auto second = compact_transcript(messages, nlohmann::json::array(), compaction, 80);
  check::expect(second.cuts.empty(), "already-truncated messages are skipped");
  check::expect_eq(messages[0].content, after_first, "content is unchanged on the second pass");
}

void exhausted_when_nothing_left_to_cut_past_the_window() {
  std::vector<ChatMessage> messages = {
      msg("tool", std::string("already short") + std::string(kTruncationMarker), "t1"),
      msg("tool", std::string("also short") + std::string(kTruncationMarker), "t2"),
  };
  Compaction compaction;
  compaction.trigger_tokens = 2;
  compaction.tool_output_max_chars = 20;
  compaction.protect_leading_messages = 0;
  compaction.protect_recent_messages = 0;

  const auto result = compact_transcript(messages, nlohmann::json::array(), compaction, 5);
  check::expect(result.outcome == CompactOutcome::context_exhausted,
                "past the window with nothing left to cut");
  check::expect(result.cuts.empty(), "no further cuts");
}

void over_trigger_but_under_window_still_sends() {
  std::vector<ChatMessage> messages = {
      msg("user", "task"),
      msg("tool", std::string("short") + std::string(kTruncationMarker), "t1"),
  };
  Compaction compaction;
  compaction.trigger_tokens = 1;
  compaction.tool_output_max_chars = 10;
  compaction.protect_leading_messages = 0;
  compaction.protect_recent_messages = 0;

  const std::int64_t tokens = prompt_tokens(messages, nlohmann::json::array());
  check::expect(tokens > 2, "there are some tokens");
  const auto result = compact_transcript(messages, nlohmann::json::array(), compaction, tokens + 50);
  check::expect(result.outcome == CompactOutcome::send,
                "over the trigger, under window, nothing to cut: send");
}

void leading_and_recent_windows_are_left_intact() {
  std::vector<ChatMessage> messages = {
      msg("tool", long_text(40), "lead"),
      msg("tool", long_text(40), "mid"),
      msg("tool", long_text(40), "tail"),
  };
  Compaction compaction;
  compaction.trigger_tokens = 1;
  compaction.tool_output_max_chars = 25;
  compaction.protect_leading_messages = 1;
  compaction.protect_recent_messages = 1;

  compact_transcript(messages, nlohmann::json::array(), compaction, 40);
  check::expect(messages[0].content.find(std::string(kTruncationMarker)) == std::string::npos,
                "leading tool result is protected");
  check::expect(messages[1].content.find(std::string(kTruncationMarker)) != std::string::npos,
                "the middle tool result is cut");
  check::expect(messages[2].content.find(std::string(kTruncationMarker)) == std::string::npos,
                "recent tool result is protected");
}

}  // namespace

// A cut that splits an assistant message from its tool results is rejected by
// the provider outright, so this is the property everything else rests on.
void every_tool_result_still_answers_a_call(const std::vector<ChatMessage>& messages,
                                            const std::string& where) {
  std::vector<std::string> open;
  for (const ChatMessage& m : messages) {
    if (m.role == "assistant") {
      open.clear();
      for (const ToolCall& call : m.tool_calls) open.push_back(call.id);
      continue;
    }
    if (m.role != "tool") continue;
    const auto found = std::find(open.begin(), open.end(), m.tool_call_id);
    check::expect(found != open.end(),
                  where + ": tool result '" + m.tool_call_id + "' answers a call that is present");
  }
}

ChatMessage assistant_calling(const std::string& id, const std::string& name) {
  ChatMessage m;
  m.role = "assistant";
  m.tool_calls.push_back(ToolCall{id, name, nlohmann::json::object()});
  return m;
}

std::vector<ChatMessage> conversation(int turn_count) {
  std::vector<ChatMessage> messages{msg("system", "role prompt"), msg("user", "the task")};
  for (int i = 0; i < turn_count; ++i) {
    const std::string id = "call-" + std::to_string(i);
    messages.push_back(assistant_calling(id, "query"));
    messages.push_back(msg("tool", long_text(20), id));
  }
  return messages;
}

void turns_group_an_assistant_with_its_results() {
  std::vector<ChatMessage> messages{msg("system", "s"), msg("user", "t")};
  messages.push_back(assistant_calling("a", "one"));
  messages.push_back(msg("tool", "r1", "a"));
  messages.push_back(msg("tool", "r2", "a"));
  messages.push_back(msg("assistant", "just talking"));

  const std::vector<Turn> turns = segment_turns(messages);
  check::expect_eq(turns.size(), std::size_t{4}, "system, task, one tool turn, one plain reply");
  check::expect_eq(turns[2].begin, std::size_t{2}, "the turn starts at the assistant message");
  check::expect_eq(turns[2].end, std::size_t{5}, "and swallows both of its results");
  check::expect_eq(turns[3].begin, std::size_t{5}, "a reply with no calls stands alone");
}

void the_cut_covers_about_the_requested_share() {
  const std::vector<ChatMessage> messages = conversation(10);
  const nlohmann::json tools = nlohmann::json::array();

  const std::size_t half = select_compaction_cut(messages, tools, 0.5);
  std::int64_t before = 0, after = 0;
  for (std::size_t i = 2; i < half; ++i) before += prompt_tokens({messages[i]}, tools);
  for (std::size_t i = half; i < messages.size(); ++i) after += prompt_tokens({messages[i]}, tools);

  const double share = static_cast<double>(before) / static_cast<double>(before + after);
  check::expect(share > 0.35 && share < 0.70, "about half the compactable text is folded away");
  check::expect(half < messages.size(), "and something is always left behind");
  check::expect((half - 2) % 2 == 0, "the cut lands on a turn boundary, never inside one");
}

void the_rate_moves_the_cut() {
  const std::vector<ChatMessage> messages = conversation(10);
  const nlohmann::json tools = nlohmann::json::array();
  const std::size_t small = select_compaction_cut(messages, tools, 0.2);
  const std::size_t large = select_compaction_cut(messages, tools, 0.9);
  check::expect(small < large, "a higher rate folds away more");
  check::expect(small >= 2, "and never reaches into the system prompt or the task");
}

void the_system_prompt_and_task_are_never_folded() {
  const std::vector<ChatMessage> messages = conversation(6);
  const std::size_t cut = select_compaction_cut(messages, nlohmann::json::array(), 1.0);
  const std::vector<ChatMessage> out = build_compacted_transcript(messages, cut, "a summary");

  check::expect_eq(out[0].content, std::string("role prompt"), "the cached prefix is untouched");
  check::expect_eq(out[1].content, std::string("the task"),
                   "intent survives verbatim: a summary cannot reconstruct what was asked");
  check::expect(is_summary_message(out[2]), "the summary follows it");
  check::expect(out[2].content.find("a summary") != std::string::npos, "carrying the text");
  check::expect(out[2].content.find("previous model") != std::string::npos,
                "with provenance, so it is not read as an instruction");
}

void folding_leaves_a_valid_transcript() {
  const std::vector<ChatMessage> messages = conversation(8);
  every_tool_result_still_answers_a_call(messages, "before");

  const std::size_t cut = select_compaction_cut(messages, nlohmann::json::array(), 0.5);
  const std::vector<ChatMessage> out = build_compacted_transcript(messages, cut, "summary");
  every_tool_result_still_answers_a_call(out, "after");

  check::expect(out.size() < messages.size(), "the transcript shrank");
  check::expect_eq(out.back().tool_call_id, messages.back().tool_call_id,
                   "and the newest turn is exactly as it was");
}

void a_second_pass_folds_the_first_summary_in() {
  const std::vector<ChatMessage> messages = conversation(8);
  const std::size_t first_cut = select_compaction_cut(messages, nlohmann::json::array(), 0.5);
  std::vector<ChatMessage> once = build_compacted_transcript(messages, first_cut, "first");

  const std::size_t second_cut = select_compaction_cut(once, nlohmann::json::array(), 0.9);
  const std::vector<ChatMessage> twice = build_compacted_transcript(once, second_cut, "second");

  int summaries = 0;
  for (const ChatMessage& m : twice) summaries += is_summary_message(m) ? 1 : 0;
  check::expect_eq(summaries, 1, "summaries are folded into one another, never stacked");
  check::expect(build_compaction_request(once, second_cut).find("carry every fact") != std::string::npos,
                "and a pass that folds an earlier summary is told to carry it forward");
  check::expect(build_compaction_request(messages, first_cut).find("carry every fact") == std::string::npos,
                "a first pass has nothing to carry");
  every_tool_result_still_answers_a_call(twice, "twice");
}

// The numbers are the research lead's: a 13k-token checkpoint carried forward through
// a 22k span was refused on every turn under a flat half-the-span rule.
void a_carried_checkpoint_does_not_count_against_compression() {
  check::expect(!summary_compresses(12000, 22000, 0), "a first pass must halve its span");
  check::expect(summary_compresses(11000, 22000, 0), "and passes when it does");
  check::expect(summary_compresses(13000, 22000, 12000),
                "a carried checkpoint is kept whole; only the new 10k must halve");
  check::expect(!summary_compresses(18000, 22000, 12000),
                "a summary that repeats the new material back is still refused");
}

void the_request_carries_the_material_not_the_instruction() {
  const std::vector<ChatMessage> messages = conversation(3);
  const std::string request = build_compaction_request(messages, messages.size());
  check::expect(request.find("the task") != std::string::npos, "the material includes the task");
  check::expect(request.find("calls query") != std::string::npos, "and what the agent did");
  check::expect(request.starts_with("<transcript>") &&
                    request.find("</transcript>") != std::string::npos,
                "fenced, so it reads as material rather than a conversation to continue");
  check::expect(request.find("Do not continue the transcript") != std::string::npos,
                "and closed with what to do with it");
  check::expect(request.find("CHECKPOINT") == std::string::npos,
                "but no instruction: that is the consumer's role prompt, not ours");
}

void the_provider_scale_moves_the_trigger() {
  const std::vector<ChatMessage> base = {
      msg("system", "sys"), msg("user", "task"), msg("assistant", "go"),
      msg("tool", long_text(80), "t1"), msg("assistant", "again"), msg("tool", "short", "t2")};
  Compaction compaction;
  compaction.tool_output_max_chars = 40;
  compaction.protect_leading_messages = 0;
  compaction.protect_recent_messages = 1;
  const std::int64_t counted = prompt_tokens(base, nlohmann::json::array());
  compaction.trigger_tokens = counted * 3 / 2;

  std::vector<ChatMessage> ours = base;
  check::expect(compact_transcript(ours, nlohmann::json::array(), compaction, counted * 10).cuts.empty(),
                "under the trigger by our own count: nothing cut");
  std::vector<ChatMessage> theirs = base;
  check::expect(!compact_transcript(theirs, nlohmann::json::array(), compaction, counted * 10, 2.0)
                     .cuts.empty(),
                "a provider counting twice as many tokens is over it, and gets cut");
}

int main() {
  cl100k_pins_known_strings();
  prompt_tokens_grows_with_a_tool_result_and_includes_schemas();
  oldest_middle_tool_result_is_cut();
  a_cut_message_is_not_cut_again();
  exhausted_when_nothing_left_to_cut_past_the_window();
  over_trigger_but_under_window_still_sends();
  the_provider_scale_moves_the_trigger();
  leading_and_recent_windows_are_left_intact();
  turns_group_an_assistant_with_its_results();
  the_cut_covers_about_the_requested_share();
  the_rate_moves_the_cut();
  the_system_prompt_and_task_are_never_folded();
  folding_leaves_a_valid_transcript();
  a_second_pass_folds_the_first_summary_in();
  a_carried_checkpoint_does_not_count_against_compression();
  the_request_carries_the_material_not_the_instruction();
  return check::report("compaction");
}
