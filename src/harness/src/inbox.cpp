#include <harness/inbox.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <sstream>

#include <nlohmann/json.hpp>

namespace Harness {

bool Inbox::create(const std::filesystem::path& dir) {
  std::error_code code;
  for (const char* sub : {"tmp", "new", "cur"}) {
    std::filesystem::create_directories(dir / sub, code);
    if (code) return false;
  }
  return true;
}

static std::vector<std::filesystem::path> new_files(const std::filesystem::path& dir) {
  std::vector<std::filesystem::path> files;
  std::error_code code;
  for (std::filesystem::directory_iterator it(dir / "new", code), end; !code && it != end;
       it.increment(code)) {
    if (it->path().extension() == ".json" && it->is_regular_file(code)) files.push_back(it->path());
  }
  std::sort(files.begin(), files.end());
  return files;
}

bool Inbox::has_new() const { return !new_files(dir_).empty(); }

static std::string clip(std::string text) {
  if (text.size() > Inbox::kMaxBodyChars) {
    const std::size_t dropped = text.size() - Inbox::kMaxBodyChars;
    text.resize(Inbox::kMaxBodyChars);
    text += "\n…[" + std::to_string(dropped) + " more characters not shown]";
  }
  return text;
}

std::vector<InboxMessage> Inbox::waiting() const {
  std::vector<InboxMessage> messages;
  for (const std::filesystem::path& path : new_files(dir_)) {
    std::ifstream in(path);
    const std::string raw{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    InboxMessage message;
    message.id = path.stem().string();
    const auto parsed = nlohmann::json::parse(raw, nullptr, false);
    if (parsed.is_object() && parsed.contains("body") && parsed["body"].is_string()) {
      message.from = parsed.value("from", "unknown");
      message.sent_at = parsed.value("sent_at", "");
      message.body = clip(parsed["body"].get<std::string>());
    } else {
      message.from = "unknown";
      message.body = clip("(not a message object; its file reads:)\n" + raw);
    }
    messages.push_back(std::move(message));
  }
  return messages;
}

bool Inbox::mark_delivered(const InboxMessage& message) const {
  std::error_code code;
  std::filesystem::rename(dir_ / "new" / (message.id + ".json"),
                          dir_ / "cur" / (message.id + ".json"), code);
  return !code;
}

std::string Inbox::format(const std::vector<InboxMessage>& messages) {
  std::ostringstream text;
  text << (messages.size() == 1 ? "A message arrived:" : "Messages arrived:");
  for (const InboxMessage& message : messages) {
    text << "\n\n<message id=\"" << message.id << "\" from=\"" << message.from << "\"";
    if (!message.sent_at.empty()) text << " sent=\"" << message.sent_at << "\"";
    text << ">\n" << message.body << "\n</message>";
  }
  return text.str();
}

}  // namespace Harness
