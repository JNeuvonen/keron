#include <harness/config.h>

#include <filesystem>

#include <iostream>
#include <string_view>

// Validates a run configuration and prints the plan it resolves to. No provider
// is wired yet, so this is the whole binary: the tool contract is exercised by
// the tests, and a config that would fail at turn forty fails here instead.
int main(int argc, char** argv) {
  std::string_view config_path;
  std::string_view home_path;
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument = argv[index];
    if (argument == "--config" && index + 1 < argc) config_path = argv[++index];
    else if (argument == "--home" && index + 1 < argc) home_path = argv[++index];
  }

  if (config_path.empty()) {
    std::cerr << "usage: harness --config <run.json> [--home <dir>]\n";
    return 2;
  }

  const std::filesystem::path home =
      home_path.empty() ? Harness::default_home() : std::filesystem::path(home_path);
  const auto config = Harness::load_config(std::filesystem::path(config_path), home);
  if (!config) {
    std::cerr << "harness: " << config.error().message << '\n';
    return 2;
  }

  const std::vector<std::string> prompts = config->available_prompts();
  if (prompts.size() > 1) {
    std::cout << "library       ";
    for (std::size_t index = 0; index < prompts.size(); ++index) {
      std::cout << (index == 0 ? "" : ", ") << prompts[index];
    }
    std::cout << '\n';
  }

  if (!config->executables.empty()) {
    std::cout << "executables\n";
    for (const auto& [name, executable] : config->executables) {
      std::cout << "  " << name << "  " << executable.path
                << (executable.check.empty() ? "" : "  (checked)") << '\n';
    }
  }

  std::cout << "models\n";
  for (const Harness::ModelEndpoint& model : config->models) {
    std::cout << "  " << model.id << "  " << model.wire_model_id << "  " << model.base_url
              << "  key " << model.api_key_env;
    if (!model.headers.empty()) std::cout << "  +" << model.headers.size() << " header(s)";
    if (!model.params.empty()) std::cout << "  " << model.params.dump();
    std::cout << '\n';
  }
  std::cout
            << "home          " << config->home.string() << '\n'
            << "cwd           "
            << (config->cwd.empty() ? std::string("(inherited)") : config->cwd.string()) << '\n'
            << "system        " << config->system_prompt_name << " ("
            << config->system_prompt.size() << " bytes)\n"
            << "budget        " << config->budget.tokens << " tokens, "
            << config->budget.wall_clock_seconds << "s, "
            << (config->budget.max_turns > 0 ? std::to_string(config->budget.max_turns) + " turns"
                                             : std::string("turns unlimited"))
            << (config->budget.usd > 0.0 ? ", $" + std::to_string(config->budget.usd) : "") << '\n'
            << "transcript    "
            << (config->transcript_path.empty() ? "(none)" : config->transcript_path.string())
            << '\n'
            << "tools\n";
  for (const Harness::ToolSpec& tool : config->tools) {
    std::cout << "  " << tool.name << "  ";
    if (tool.has_nothing_to_run()) {
      std::cout << "(no-op)";
    } else {
      std::cout << config->resolve_program(tool.exec.front());
      for (std::size_t index = 1; index < tool.exec.size(); ++index) {
        std::cout << ' ' << tool.exec[index];
      }
    }
    if (!tool.env.empty()) {
      std::cout << "  env:";
      for (const std::string& name : tool.env) std::cout << ' ' << name;
    }
    if (tool.strict) std::cout << "  strict";
    if (tool.ends_loop) std::cout << "  ends the run";
    std::cout << '\n';
  }

  return 0;
}
