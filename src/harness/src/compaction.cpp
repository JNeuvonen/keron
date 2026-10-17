#include <harness/compaction.h>
#include <harness/tokenizer.h>

#include <algorithm>

namespace Harness {
namespace {

constexpr int kMessageOverheadTokens = 4;
// Providers resize a picture to roughly this many tokens; the tokenizer cannot see it.
constexpr int kImageTokens = 1024;

constexpr std::size_t kProtectedPrefix = kProtectedPrefixSize;

bool already_truncated(const std::string& content) {
  return content.size() >= kTruncationMarker.size() &&
         content.compare(content.size() - kTruncationMarker.size(), kTruncationMarker.size(),
                         kTruncationMarker.data(), kTruncationMarker.size()) == 0;
}

void clip_utf8(std::string& s) {
  while (!s.empty()) {
    const unsigned char b = static_cast<unsigned char>(s.back());
    if ((b & 0xC0) == 0x80) {
      s.pop_back();
      continue;
    }
    if ((b & 0xC0) == 0xC0) s.pop_back();
    break;
  }
}

bool truncate_next_tool_result(std::vector<ChatMessage>& messages, const Compaction& compaction,
                               CompactCut& cut) {
  const std::size_t n = messages.size();
  const std::size_t leading =
      static_cast<std::size_t>(std::max(0, compaction.protect_leading_messages));
  const std::size_t recent =
      static_cast<std::size_t>(std::max(0, compaction.protect_recent_messages));
  const std::size_t first = std::min(leading, n);
  const std::size_t last = recent >= n ? 0 : n - recent;
  if (first >= last) return false;

  for (std::size_t i = first; i < last; ++i) {
    ChatMessage& message = messages[i];
    if (message.role != "tool") continue;
    if (already_truncated(message.content)) continue;
    if (message.content.size() <= compaction.tool_output_max_chars) continue;

    cut.tool_call_id = message.tool_call_id;
    cut.chars_before = message.content.size();
    message.content.resize(compaction.tool_output_max_chars);
    clip_utf8(message.content);
    message.content += kTruncationMarker;
    cut.chars_after = message.content.size();
    return true;
  }
  return false;
}

std::int64_t message_tokens(const ChatMessage& message) {
  std::int64_t n = kMessageOverheadTokens;
  n += count_tokens(message.role);
  n += count_tokens(message.content);
  if (!message.tool_call_id.empty()) n += count_tokens(message.tool_call_id);
  n += static_cast<std::int64_t>(message.images.size()) * kImageTokens;
  for (const ToolCall& call : message.tool_calls) {
    n += count_tokens(call.name);
    n += count_tokens(call.arguments.dump());
  }
  return n;
}

}  // namespace

std::int64_t prompt_tokens(const std::vector<ChatMessage>& messages, const nlohmann::json& tools) {
  std::int64_t n = 0;
  if (tools.is_array() && !tools.empty()) n += count_tokens(tools.dump());
  for (const ChatMessage& message : messages) n += message_tokens(message);
  return n;
}

bool is_summary_message(const ChatMessage& message) {
  return message.role == "user" && message.content.starts_with(kSummaryMarker);
}

bool summary_compresses(std::int64_t summary_tokens, std::int64_t span_tokens,
                        std::int64_t carried_summary_tokens) {
  const std::int64_t fresh = span_tokens - carried_summary_tokens;
  return summary_tokens * 2 <= carried_summary_tokens * 2 + fresh;
}

std::vector<Turn> segment_turns(const std::vector<ChatMessage>& messages) {
  std::vector<Turn> turns;
  std::size_t i = 0;
  while (i < messages.size()) {
    Turn turn{i, i + 1};
    // Tool results belong to the assistant message that asked for them, and are
    // the reason a cut has to land on a boundary rather than a message.
    if (messages[i].role == "assistant" && !messages[i].tool_calls.empty()) {
      while (turn.end < messages.size() && messages[turn.end].role == "tool") ++turn.end;
    }
    turns.push_back(turn);
    i = turn.end;
  }
  return turns;
}

std::size_t select_compaction_cut(const std::vector<ChatMessage>& messages,
                                  const nlohmann::json& tools, double rate) {
  if (rate <= 0.0 || messages.size() <= kProtectedPrefix) return kProtectedPrefix;

  const std::vector<Turn> turns = segment_turns(messages);
  std::int64_t compactable = 0;
  for (std::size_t i = kProtectedPrefix; i < messages.size(); ++i) {
    compactable += message_tokens(messages[i]);
  }
  if (compactable <= 0) return kProtectedPrefix;

  const auto wanted = static_cast<std::int64_t>(static_cast<double>(compactable) * rate);
  std::int64_t covered = 0;
  std::size_t cut = kProtectedPrefix;
  for (const Turn& turn : turns) {
    if (turn.end <= kProtectedPrefix) continue;
    for (std::size_t i = std::max(turn.begin, kProtectedPrefix); i < turn.end; ++i) {
      covered += message_tokens(messages[i]);
    }
    cut = turn.end;
    if (covered >= wanted) break;
  }

  // Leave at least one turn behind, or the summary would replace everything and
  // the model would lose the state it is mid-way through using.
  if (cut >= messages.size()) {
    const std::vector<Turn>& t = turns;
    cut = t.size() >= 2 ? t[t.size() - 1].begin : kProtectedPrefix;
  }
  (void)tools;
  return std::max(cut, kProtectedPrefix);
}

std::string build_compaction_request(const std::vector<ChatMessage>& messages, std::size_t cut) {
  // Shown bare, the material reads as a conversation to continue, and a model
  // continues it: the "summary" comes back as one more imitated turn.
  std::string material = "<transcript>\n";
  for (std::size_t i = 0; i < std::min(cut, messages.size()); ++i) {
    const ChatMessage& m = messages[i];
    material += "[" + m.role + "] ";
    if (!m.content.empty()) material += m.content;
    for (const ToolCall& call : m.tool_calls) {
      material += "\n  calls " + call.name + " " + call.arguments.dump();
    }
    material += "\n\n";
  }
  material +=
      "</transcript>\n\nWrite the checkpoint for the transcript above, as your instructions "
      "say. Do not continue the transcript and do not imitate its turns: output only the "
      "checkpoint.";
  // Without this a later pass rewrites around the new material and drops what the
  // earlier checkpoint held, so every pass erodes the start of the run.
  bool folds_a_summary = false;
  for (std::size_t i = 0; i < std::min(cut, messages.size()); ++i) {
    folds_a_summary = folds_a_summary || is_summary_message(messages[i]);
  }
  if (folds_a_summary) {
    material +=
        " The transcript contains an earlier checkpoint, marked [compacted-context]. Yours "
        "replaces it and nothing else will remain, so carry every fact, number, identifier "
        "and open question in it forward, unchanged unless the transcript shows it was wrong.";
  }
  return material;
}

std::vector<ChatMessage> build_compacted_transcript(const std::vector<ChatMessage>& messages,
                                                    std::size_t cut,
                                                    const std::string& summary) {
  std::vector<ChatMessage> out;
  const std::size_t head = std::min(kProtectedPrefix, messages.size());
  for (std::size_t i = 0; i < head; ++i) out.push_back(messages[i]);

  // Intent is kept verbatim and the agent's own work is replaced: a summary can
  // reconstruct what was done, never what was asked.
  for (std::size_t i = head; i < std::min(cut, messages.size()); ++i) {
    if (messages[i].role == "user" && !is_summary_message(messages[i])) {
      out.push_back(messages[i]);
    }
  }

  ChatMessage folded;
  folded.role = "user";
  folded.content = std::string(kSummaryMarker) +
                   " A previous model worked on this task and produced the summary below, along "
                   "with the state of the tools it used. Build on that work rather than repeating "
                   "it.\n\n" + summary;
  out.push_back(std::move(folded));

  for (std::size_t i = std::min(cut, messages.size()); i < messages.size(); ++i) {
    out.push_back(messages[i]);
  }
  return out;
}

CompactResult compact_transcript(std::vector<ChatMessage>& messages, const nlohmann::json& tools,
                                 const Compaction& compaction, std::int64_t context_tokens,
                                 double scale) {
  CompactResult result;
  const auto measured = [&] {
    return static_cast<std::int64_t>(static_cast<double>(prompt_tokens(messages, tools)) * scale);
  };
  const std::int64_t limit = compaction.trigger(context_tokens);
  while (measured() >= limit) {
    CompactCut cut;
    if (!truncate_next_tool_result(messages, compaction, cut)) {
      if (measured() >= context_tokens) {
        result.outcome = CompactOutcome::context_exhausted;
      }
      return result;
    }
    result.cuts.push_back(std::move(cut));
  }
  return result;
}

}  // namespace Harness
