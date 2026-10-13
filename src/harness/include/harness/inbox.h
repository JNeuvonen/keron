#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace Harness {

struct InboxMessage {
  std::string id;  // the file name without .json; senders make it sort by time
  std::string from;
  std::string sent_at;
  std::string body;
};

// A persistent agent's inbox: a maildir in its home that anyone may leave a
// message in. A sender writes tmp/<id>.json, then renames it into new/, so a
// reader never sees half a message. The harness delivers what is in new/ into
// the conversation and only then moves it to cur/: a crash in between delivers
// it again rather than losing it.
class Inbox {
 public:
  static constexpr std::size_t kMaxBodyChars = 32000;

  explicit Inbox(std::filesystem::path dir) : dir_(std::move(dir)) {}

  static bool create(const std::filesystem::path& dir);

  bool has_new() const;
  // Oldest first, by file name. A file that is not a message object is still
  // delivered, as text, so a sender's mistake is seen rather than lost.
  std::vector<InboxMessage> waiting() const;
  bool mark_delivered(const InboxMessage& message) const;

  // One user message holding them all, each attributed to its sender.
  static std::string format(const std::vector<InboxMessage>& messages);

 private:
  std::filesystem::path dir_;
};

}  // namespace Harness
