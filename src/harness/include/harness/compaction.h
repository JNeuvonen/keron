#pragma once

#include <harness/chat.h>
#include <harness/config.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace Harness {

inline constexpr std::string_view kTruncationMarker = "\n[truncated]";

// Tokens in the request build_request would send: message fields, tool calls,
// and the tool-schema JSON. reasoning_content is omitted — it is never sent.
std::int64_t prompt_tokens(const std::vector<ChatMessage>& messages, const nlohmann::json& tools);

struct CompactCut {
  std::string tool_call_id;
  std::size_t chars_before = 0;
  std::size_t chars_after = 0;
};

// Marks a message as a summary of work the agent has already done, so a later
// compaction can fold it into a new one rather than stacking summaries.
inline constexpr std::string_view kSummaryMarker = "[compacted-context]";

bool is_summary_message(const ChatMessage& message);

// A checkpoint carries the earlier one forward whole, so only the new material has to
// shrink: by half, or the summary is the material repeated back rather than a checkpoint.
bool summary_compresses(std::int64_t summary_tokens, std::int64_t span_tokens,
                        std::int64_t carried_summary_tokens);

// The system prompt and the task, which are never folded away.
inline constexpr std::size_t kProtectedPrefixSize = 2;

// A turn is an assistant message and the tool results answering it. Compaction
// may only cut whole turns: orphan a tool_call_id from its call and the provider
// rejects the request outright.
struct Turn {
  std::size_t begin = 0;  // index of the assistant message, or of a lone message
  std::size_t end = 0;    // one past the last message belonging to it
};

std::vector<Turn> segment_turns(const std::vector<ChatMessage>& messages);

// How many messages from the front to fold away, aligned to a turn boundary, so
// that roughly `rate` of the compactable tokens are covered. Never touches the
// system prompt or the task, which are irreplaceable: intent cannot be
// reconstructed from a summary, whereas the agent's own work is exactly what a
// summary can capture.
std::size_t select_compaction_cut(const std::vector<ChatMessage>& messages,
                                  const nlohmann::json& tools, double rate);

// The transcript after a summary replaces the folded span: the system prompt,
// then every user message that was in the span (intent is kept verbatim), then
// the summary, then the untouched tail.
std::vector<ChatMessage> build_compacted_transcript(const std::vector<ChatMessage>& messages,
                                                    std::size_t cut,
                                                    const std::string& summary);

// What the compactor model is asked. The instruction is the consumer's role
// prompt; this is only the material.
std::string build_compaction_request(const std::vector<ChatMessage>& messages, std::size_t cut);

// The instruction when a consumer names no compactor role. Generic on purpose: it
// asks for what any successor needs, and a consumer that knows better says so.
inline constexpr std::string_view kDefaultCompactorInstruction =
    "You are writing a context checkpoint. The material below is the earlier part of "
    "an agent's run; it is about to be removed from the agent's context and replaced "
    "by what you write. The agent keeps its instructions and every message it was "
    "sent, verbatim, so do not restate them. Record what it did and learned:\n\n"
    "- Facts established, with the exact numbers, identifiers, file paths, job ids, "
    "commands and error messages they rest on. Copy these verbatim; never round or "
    "paraphrase a number.\n"
    "- Decisions made, and why.\n"
    "- Work in progress: what was started and not finished, and anything it is "
    "waiting on.\n"
    "- Open questions and anything that looked wrong.\n"
    "- What it was about to do next.\n\n"
    "Be terse and specific. The agent will trust this completely and cannot check it "
    "against what you are reading.";

enum class CompactOutcome { send, context_exhausted };

struct CompactResult {
  CompactOutcome outcome = CompactOutcome::send;
  std::vector<CompactCut> cuts;
};

// Truncates oldest unprotected tool results until the request is under the
// trigger, or there is nothing left to cut. Mutates messages in place.
// context_exhausted only when the count is still past the window itself.
// `scale` converts our count into the provider's: provider tokens per counted one.
CompactResult compact_transcript(std::vector<ChatMessage>& messages, const nlohmann::json& tools,
                                 const Compaction& compaction, std::int64_t context_tokens,
                                 double scale = 1.0);

}  // namespace Harness
