#include <harness/agentic_loop.h>
#include <harness/config.h>

#include <iostream>
#include <sstream>
#include <string>

namespace {

// The task is separate from the config on purpose: a config describes the agent,
// a task describes one invocation, and mixing them makes a config churn for
// reasons that have nothing to do with what the agent can do.
//
// stdin matters more than it looks — a scheduler generating a task that embeds a
// document or a client's answer should not have to fight shell quoting.
std::string read_task(int argc, char** argv) {
  if (argc >= 3) return argv[2];
  std::ostringstream buffer;
  buffer << std::cin.rdbuf();
  std::string task = buffer.str();
  while (!task.empty() && (task.back() == '\n' || task.back() == '\r')) task.pop_back();
  return task;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::cerr << "usage: harness <run.json> [task]\n"
              << "       echo <task> | harness <run.json>\n";
    return 2;
  }

  const auto config = Harness::load_config(argv[1]);
  if (!config) {
    std::cerr << "harness: " << config.error().message << '\n';
    return 2;
  }

  const std::string task = read_task(argc, argv);
  if (task.empty()) {
    std::cerr << "harness: no task given, as an argument or on stdin\n";
    return 2;
  }

  Harness::AgenticLoop loop(*config);
  loop.run_agent(task);

  const Harness::Agent& agent = loop.root();
  if (!agent.last_error().empty()) {
    std::cerr << "harness: " << agent.last_error() << '\n';
    std::cerr << "(" << agent.turns() << " turns)\n";
    return 1;
  }

  std::cout << agent.final_message() << '\n';
  std::cerr << "(" << agent.turns() << " turns)\n";
  return 0;
}
