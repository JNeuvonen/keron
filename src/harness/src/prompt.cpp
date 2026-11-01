#include <harness/prompt.h>

#include <chrono>
#include <format>

namespace Harness {

std::string PromptSections::joined() const {
  std::string result;
  for (const std::string* section : {&environment, &instructions, &context}) {
    if (section->empty()) continue;
    if (!result.empty()) result += "\n\n";
    result += *section;
  }
  return result;
}

// Stated by the harness rather than left to a role prompt, so an agent learns it
// has a home even when its author forgot to say so.
std::string environment_section(const Config& config) {
  const auto now = std::chrono::system_clock::now();
  const auto today = std::chrono::floor<std::chrono::days>(now);
  const std::chrono::year_month_day date{today};
  // Spelled out as well, so that no agent or document convention can misread the day.
  std::string section = std::format(
      "<environment>\n"
      "  today: {0:%Y-%m-%d} ({1}.{2}.{3}, {0:%A}, {1} {0:%B} {3})\n"
      "  time: {4:%H:%M} UTC\n"
      "  working directory: {5}\n",
      today, static_cast<unsigned>(date.day()), static_cast<unsigned>(date.month()),
      static_cast<int>(date.year()), std::chrono::floor<std::chrono::minutes>(now),
      config.working_dir().string());
  if (!config.agent_id.empty()) {
    const std::string dir = config.agent_dir().string();
    section += std::format(
        "  agent id: {}\n"
        "  persistent directory: {} (your working directory; what you write here is still "
        "there on your next run)\n"
        "  previous runs: {}/runs/<started_at_ms>/transcript.jsonl, one per run\n"
        "  run journal: {}/journal.jsonl (a start and an end line per run: the task, how it "
        "stopped, what it cost, and what it returned)\n",
        config.agent_id, dir, dir, dir);
  }
  return section + "</environment>";
}

PromptSections build_prompt(const Config& config, std::string_view context) {
  PromptSections sections;
  sections.environment = environment_section(config);
  sections.instructions = config.role_prompt;
  if (!context.empty()) sections.context = std::string(context);
  return sections;
}

}  // namespace Harness
