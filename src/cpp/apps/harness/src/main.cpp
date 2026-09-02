#include <harness/config.h>

#include <filesystem>

#include <iostream>
#include <string_view>

// Validates a run configuration and prints the plan it resolves to. No provider
// is wired yet, so this is the whole binary: the tool contract is exercised by
// the tests, and a config that would fail at turn forty fails here instead.
int main(int argc, char** argv) {
  std::string_view config_path;
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument = argv[index];
    if (argument == "--config" && index + 1 < argc) config_path = argv[++index];
  }

  if (config_path.empty()) {
    std::cerr << "usage: harness --config <run.json>\n";
    return 2;
  }

  const auto config = Harness::load_config(std::filesystem::path(config_path));
  if (!config) {
    std::cerr << "harness: " << config.error().message << '\n';
    return 2;
  }

  std::cout << "model         " << config->model
            << (config->fallback_model.empty() ? "" : "  fallback " + config->fallback_model)
            << (config->effort.empty() ? "" : "  effort " + config->effort) << '\n'
            << "prompt        " << config->system_prompt_file.string() << " ("
            << config->system_prompt.size() << " bytes)\n"
            << "python        " << (config->python.empty() ? "(not needed)" : config->python.string())
            << '\n'
            << "budget        " << config->budget.tokens << " tokens, "
            << config->budget.wall_clock_seconds << "s, " << config->budget.max_turns << " turns"
            << (config->budget.usd > 0.0 ? ", $" + std::to_string(config->budget.usd) : "") << '\n'
            << "transcript    "
            << (config->transcript_path.empty() ? "(none)" : config->transcript_path.string())
            << '\n'
            << "tools\n";
  for (const Harness::ToolSpec& tool : config->tools) {
    std::cout << "  " << tool.name << "  ";
    if (tool.is_signal()) {
      std::cout << "(signal: stops the run)";
    } else if (!tool.exec.empty()) {
      std::cout << tool.exec.front();
    } else {
      std::cout << config->python.string() << ' ' << tool.script;
    }
    if (!tool.env.empty()) {
      std::cout << "  env:";
      for (const std::string& name : tool.env) std::cout << ' ' << name;
    }
    if (tool.strict) std::cout << "  strict";
    if (!config->tool_is_allowed(tool.name)) std::cout << "  [not allowed this run]";
    std::cout << '\n';
  }

  if (!config->hooks.empty()) {
    std::cout << "hooks\n";
    const auto print_hooks = [](const char* event, const std::vector<Harness::HookSpec>& hooks) {
      for (const Harness::HookSpec& hook : hooks) {
        std::cout << "  " << event << "  match " << hook.match << "  "
                  << (hook.exec.empty() ? hook.script : hook.exec.front()) << '\n';
      }
    };
    print_hooks("pre_tool_use ", config->hooks.pre_tool_use);
    print_hooks("post_tool_use", config->hooks.post_tool_use);
  }
  return 0;
}
