#include <harness/agentic_loop.h>
#include <harness/config.h>

#include <csignal>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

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
              << "       echo <task> | harness <run.json>\n"
              << "       harness --check <run.json>\n";
    return 2;
  }

  if (std::string_view(argv[1]) == "--check") {
    if (argc != 3) {
      std::cerr << "usage: harness --check <run.json>\n";
      return 2;
    }
    const auto checked = Harness::load_config(argv[2]);
    if (checked) return 0;
    std::cerr << "harness: " << checked.error().message << '\n';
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

  // Whoever stops us gets a run that says it was stopped, in the journal and the
  // outcome, instead of one that simply ends.
  struct sigaction stop {};
  stop.sa_handler = [](int) { Harness::AgenticLoop::request_termination(); };
  sigemptyset(&stop.sa_mask);
  ::sigaction(SIGTERM, &stop, nullptr);
  ::sigaction(SIGINT, &stop, nullptr);

  const Harness::RunOutcome outcome = Harness::AgenticLoop::instance().run_agent(*config, task);
  std::cerr << outcome.stop_reason << " (" << outcome.turns << " turns, $" << outcome.spent_usd
            << ")\n";
  // The one line a caller parses; stderr stays a log.
  std::cout << outcome.to_json().dump() << std::endl;
  if (outcome.steps_abandoned) std::_Exit(outcome.exit_code);
  return outcome.exit_code;
}
