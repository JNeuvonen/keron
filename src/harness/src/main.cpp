#include <harness/agentic_loop.h>
#include <harness/config.h>

#include <iostream>

int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "usage: harness <run.json>\n";
    return 2;
  }

  const auto config = Harness::load_config(argv[1]);
  if (!config) {
    std::cerr << "harness: " << config.error().message << '\n';
    return 2;
  }

  std::cout << nlohmann::json(*config).dump(2) << '\n';
  Harness::AgenticLoop agentic_loop(*config);
  agentic_loop.run_agent();
  return 0;
}
