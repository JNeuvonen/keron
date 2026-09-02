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

// An unknown key is almost always a typo, and silently ignoring one means a
// budget or an allowlist the author believes is set simply is not. Rejecting is
// the whole point of validating at start.
std::optional<std::string> unknown_key(const nlohmann::json& object,
                                       const std::set<std::string>& known,
                                       std::string_view where) {
  for (const auto& [key, value] : object.items()) {
    if (known.count(key) == 0) {
      return std::string(where) + ": unknown field '" + key + "'";
    }
  }
  return std::nullopt;
}

bool is_object_schema(const nlohmann::json& schema) {
  return schema.is_object() && schema.contains("type") && schema["type"] == "object";
}

const std::set<std::string> kEffortLevels{"low", "medium", "high", "xhigh", "max"};

}  // namespace

const ToolSpec* Config::find_tool(std::string_view name) const {
  const auto found = std::find_if(tools.begin(), tools.end(),
                                  [&](const ToolSpec& tool) { return tool.name == name; });
  return found == tools.end() ? nullptr : &*found;
}

bool Config::tool_is_allowed(std::string_view name) const {
  if (allowed_tools.empty()) return find_tool(name) != nullptr;
  return std::find(allowed_tools.begin(), allowed_tools.end(), name) != allowed_tools.end();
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

  static const std::set<std::string> kTopLevel{
      "model", "fallback_model", "effort", "betas", "system_prompt_file",
      "system_prompt_append", "python", "cwd", "budget", "max_turns",
      "transcript_path", "allowed_tools", "tools", "hooks"};
  if (const auto problem = unknown_key(document, kTopLevel, "config")) return fail(*problem);

  Config config;
  config.base_dir = std::filesystem::absolute(path).parent_path();

  config.model = document.value("model", "");
  if (config.model.empty()) return fail("model is required");
  config.fallback_model = document.value("fallback_model", "");

  config.effort = document.value("effort", "");
  if (!config.effort.empty() && kEffortLevels.count(config.effort) == 0) {
    return fail("effort must be one of low, medium, high, xhigh, max; got '" + config.effort + "'");
  }
  if (document.contains("betas")) config.betas = document["betas"].get<std::vector<std::string>>();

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
  if (document.contains("system_prompt_append") && !document["system_prompt_append"].is_null()) {
    const std::string append = document["system_prompt_append"].get<std::string>();
    if (!append.empty()) config.system_prompt += "\n\n" + append;
  }

  if (document.contains("cwd")) config.cwd = resolve(config.base_dir, document["cwd"]);
  if (document.contains("transcript_path")) {
    config.transcript_path = resolve(config.base_dir, document["transcript_path"]);
  }

  const auto budget = document.value("budget", nlohmann::json::object());
  static const std::set<std::string> kBudgetKeys{"tokens", "usd", "wall_clock_seconds", "max_turns"};
  if (const auto problem = unknown_key(budget, kBudgetKeys, "budget")) return fail(*problem);
  config.budget.usd = budget.value("usd", 0.0);
  if (config.budget.usd < 0.0) return fail("budget.usd cannot be negative");
  config.budget.max_turns = budget.value("max_turns", 0);
  config.budget.tokens = budget.value("tokens", std::int64_t{0});
  config.budget.wall_clock_seconds = budget.value("wall_clock_seconds", std::int64_t{0});
  if (config.budget.max_turns == 0) config.budget.max_turns = document.value("max_turns", 0);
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

    static const std::set<std::string> kToolKeys{
        "name", "description", "input_schema", "strict", "script", "exec",
        "env", "timeout_ms", "max_output_bytes"};
    if (const auto problem = unknown_key(entry, kToolKeys, "tool")) return fail(*problem);

    ToolSpec tool;
    tool.name = entry.value("name", "");
    if (!is_safe_tool_name(tool.name)) {
      return fail("tool name must be 1-64 characters of [A-Za-z0-9_-]: '" + tool.name + "'");
    }
    if (!seen.insert(tool.name).second) return fail("duplicate tool name: " + tool.name);

    tool.description = entry.value("description", "");
    if (tool.description.empty()) return fail("tool '" + tool.name + "' needs a description");

    // The API requires every tool to carry an object schema. A tool that takes no
    // arguments still needs one, so synthesize it rather than make the author
    // write the boilerplate.
    tool.input_schema = entry.value(
        "input_schema", nlohmann::json{{"type", "object"}, {"properties", nlohmann::json::object()}});
    if (!is_object_schema(tool.input_schema)) {
      return fail("tool '" + tool.name + "' needs an input_schema with \"type\": \"object\"");
    }
    tool.strict = entry.value("strict", false);
    if (tool.strict) {
      const bool closed = tool.input_schema.contains("additionalProperties") &&
                          tool.input_schema["additionalProperties"] == false;
      const bool has_required = tool.input_schema.contains("required") &&
                                tool.input_schema["required"].is_array();
      if (!closed || !has_required) {
        return fail("tool '" + tool.name +
                    "' is strict, so its input_schema needs additionalProperties:false and required");
      }
    }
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

  if (document.contains("allowed_tools")) {
    config.allowed_tools = document["allowed_tools"].get<std::vector<std::string>>();
    for (const std::string& name : config.allowed_tools) {
      if (config.find_tool(name) == nullptr) {
        return fail("allowed_tools names a tool that is not declared: '" + name + "'");
      }
    }
  }

  if (document.contains("hooks")) {
    const auto& hooks = document["hooks"];
    static const std::set<std::string> kHookEvents{"pre_tool_use", "post_tool_use"};
    if (const auto problem = unknown_key(hooks, kHookEvents, "hooks")) return fail(*problem);

    const auto parse_hooks = [&](const char* event,
                                 std::vector<HookSpec>& into) -> std::optional<std::string> {
      if (!hooks.contains(event)) return std::nullopt;
      if (!hooks[event].is_array()) return std::string("hooks.") + event + " must be an array";
      for (const auto& entry : hooks[event]) {
        static const std::set<std::string> kHookKeys{"match", "script", "exec", "env",
                                                     "timeout_ms", "max_output_bytes"};
        if (const auto problem = unknown_key(entry, kHookKeys, "hook")) return *problem;

        HookSpec hook;
        hook.match = entry.value("match", "*");
        if (hook.match != "*" && config.find_tool(hook.match) == nullptr) {
          return std::string("hook matches a tool that is not declared: '") + hook.match + "'";
        }
        hook.script = entry.value("script", "");
        if (entry.contains("exec")) hook.exec = entry["exec"].get<std::vector<std::string>>();
        if (entry.contains("env")) hook.env = entry["env"].get<std::vector<std::string>>();
        hook.timeout_ms = entry.value("timeout_ms", 5000);
        hook.max_output_bytes = entry.value("max_output_bytes", std::size_t{64 * 1024});

        // Unlike a tool, a hook with nothing to run is meaningless — there is no
        // signal-hook concept to fall back on.
        if (hook.script.empty() == hook.exec.empty()) {
          return std::string("hook on '") + hook.match + "' needs exactly one of script or exec";
        }
        if (hook.timeout_ms <= 0) return std::string("hook on '") + hook.match +
                                          "' needs a positive timeout_ms";
        if (!hook.script.empty()) {
          needs_python = true;
          const auto resolved = resolve(config.base_dir, hook.script);
          std::error_code code;
          if (!std::filesystem::is_regular_file(resolved, code)) {
            return std::string("hook script not found: ") + resolved.string();
          }
          hook.script = resolved.string();
        } else {
          const auto resolved = resolve(config.base_dir, hook.exec.front());
          if (!is_executable(resolved)) {
            return std::string("hook exec is not an executable file: ") + resolved.string();
          }
          hook.exec.front() = resolved.string();
        }
        into.push_back(std::move(hook));
      }
      return std::nullopt;
    };

    if (const auto problem = parse_hooks("pre_tool_use", config.hooks.pre_tool_use)) {
      return fail(*problem);
    }
    if (const auto problem = parse_hooks("post_tool_use", config.hooks.post_tool_use)) {
      return fail(*problem);
    }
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
