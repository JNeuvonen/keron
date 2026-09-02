#include <harness/config.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

namespace Harness {
namespace {

std::unexpected<ConfigError> fail(std::string message) {
  return std::unexpected(ConfigError{std::move(message)});
}

bool is_safe_tool_name(std::string_view name) {
  if (name.empty() || name.size() > 64) return false;
  return std::all_of(name.begin(), name.end(), [](unsigned char c) {
    return std::isalnum(c) != 0 || c == '_' || c == '-';
  });
}

bool is_executable(const std::filesystem::path& path) {
  std::error_code code;
  if (!std::filesystem::is_regular_file(path, code)) return false;
  return ::access(path.c_str(), X_OK) == 0;
}

// Existence is not enough: a venv whose interpreter is a dangling symlink, or
// built against a missing libpython, passes a stat and fails on first use.
bool interpreter_runs(const std::filesystem::path& python) {
  const pid_t pid = ::fork();
  if (pid < 0) return false;
  if (pid == 0) {
    ::close(STDOUT_FILENO);
    ::close(STDERR_FILENO);
    const char* argv[] = {python.c_str(), "-c", "pass", nullptr};
    ::execv(python.c_str(), const_cast<char* const*>(argv));
    ::_exit(127);
  }
  int status = 0;
  if (::waitpid(pid, &status, 0) != pid) return false;
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

std::filesystem::path resolve(const std::filesystem::path& base, const std::string& value) {
  const std::filesystem::path path{value};
  return path.is_absolute() ? path : base / path;
}

}  // namespace

const ToolSpec* Config::find_tool(std::string_view name) const {
  const auto found = std::find_if(tools.begin(), tools.end(),
                                  [&](const ToolSpec& tool) { return tool.name == name; });
  return found == tools.end() ? nullptr : &*found;
}

std::expected<Config, ConfigError> load_config(const std::filesystem::path& path) {
  std::ifstream stream(path);
  if (!stream) return fail("cannot open config: " + path.string());

  nlohmann::json document;
  try {
    stream >> document;
  } catch (const nlohmann::json::exception& error) {
    return fail(std::string("config is not valid JSON: ") + error.what());
  }
  if (!document.is_object()) return fail("config must be a JSON object");

  Config config;
  config.base_dir = std::filesystem::absolute(path).parent_path();

  config.model = document.value("model", "");
  if (config.model.empty()) return fail("model is required");

  const std::string prompt_file = document.value("system_prompt_file", "");
  if (prompt_file.empty()) return fail("system_prompt_file is required");
  config.system_prompt_file = resolve(config.base_dir, prompt_file);
  {
    std::ifstream prompt(config.system_prompt_file);
    if (!prompt) return fail("cannot read system_prompt_file: " + config.system_prompt_file.string());
    std::ostringstream buffer;
    buffer << prompt.rdbuf();
    config.system_prompt = buffer.str();
  }
  if (config.system_prompt.empty()) return fail("system_prompt_file is empty");

  const auto budget = document.value("budget", nlohmann::json::object());
  config.budget.tokens = budget.value("tokens", std::int64_t{0});
  config.budget.wall_clock_seconds = budget.value("wall_clock_seconds", std::int64_t{0});
  config.budget.max_turns = document.value("max_turns", 0);
  if (config.budget.tokens <= 0) return fail("budget.tokens must be positive");
  if (config.budget.wall_clock_seconds <= 0) return fail("budget.wall_clock_seconds must be positive");
  if (config.budget.max_turns <= 0) return fail("max_turns must be positive");

  if (!document.contains("tools") || !document["tools"].is_array()) {
    return fail("tools must be an array");
  }
  if (document["tools"].empty()) return fail("at least one tool is required");

  std::set<std::string> seen;
  bool needs_python = false;
  for (const auto& entry : document["tools"]) {
    if (!entry.is_object()) return fail("each tool must be an object");

    ToolSpec tool;
    tool.name = entry.value("name", "");
    if (!is_safe_tool_name(tool.name)) {
      return fail("tool name must be 1-64 characters of [A-Za-z0-9_-]: '" + tool.name + "'");
    }
    if (!seen.insert(tool.name).second) return fail("duplicate tool name: " + tool.name);

    tool.description = entry.value("description", "");
    if (tool.description.empty()) return fail("tool '" + tool.name + "' needs a description");

    tool.input_schema = entry.value("input_schema", nlohmann::json::object());
    tool.script = entry.value("script", "");
    if (entry.contains("exec")) tool.exec = entry["exec"].get<std::vector<std::string>>();
    if (entry.contains("env")) tool.env = entry["env"].get<std::vector<std::string>>();
    tool.timeout_ms = entry.value("timeout_ms", 30000);
    tool.max_output_bytes = entry.value("max_output_bytes", std::size_t{1024 * 1024});

    if (!tool.script.empty() && !tool.exec.empty()) {
      return fail("tool '" + tool.name + "' sets both script and exec; pick one");
    }
    if (tool.timeout_ms <= 0) return fail("tool '" + tool.name + "' needs a positive timeout_ms");
    if (tool.max_output_bytes == 0) {
      return fail("tool '" + tool.name + "' needs a positive max_output_bytes");
    }

    if (!tool.script.empty()) {
      needs_python = true;
      const auto resolved = resolve(config.base_dir, tool.script);
      std::error_code code;
      if (!std::filesystem::is_regular_file(resolved, code)) {
        return fail("tool '" + tool.name + "' script not found: " + resolved.string());
      }
      tool.script = resolved.string();
    } else if (!tool.exec.empty()) {
      const auto resolved = resolve(config.base_dir, tool.exec.front());
      if (!is_executable(resolved)) {
        return fail("tool '" + tool.name + "' exec is not an executable file: " + resolved.string());
      }
      tool.exec.front() = resolved.string();
    }

    config.tools.push_back(std::move(tool));
  }

  const std::string python = document.value("python", "");
  if (needs_python) {
    if (python.empty()) return fail("python is required when a tool uses script");
    config.python = resolve(config.base_dir, python);
    if (!is_executable(config.python)) {
      return fail("python is not an executable file: " + config.python.string());
    }
    if (!interpreter_runs(config.python)) {
      return fail("python failed to run: " + config.python.string());
    }
  } else if (!python.empty()) {
    config.python = resolve(config.base_dir, python);
  }

  return config;
}

}  // namespace Harness
