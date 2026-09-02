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

std::string environment_section(const Config& config) {
  const auto today = std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now());
  return std::format(
      "<environment>\n"
      "  today: {:%Y-%m-%d}\n"
      "  working directory: {}\n"
      "</environment>",
      today, config.home.string());
}

PromptSections build_prompt(const Config& config, std::string_view context) {
  PromptSections sections;
  sections.environment = environment_section(config);
  sections.instructions = config.system_prompt;
  if (!context.empty()) sections.context = std::string(context);
  return sections;
}

}  // namespace Harness
