#include <harness/config.h>
#include <harness/provider.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

namespace Harness {
namespace {

std::unexpected<ConfigError> fail(std::string message) {
  return std::unexpected(ConfigError{std::move(message)});
}

bool is_safe_name(std::string_view name) {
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

// Existence is not enough: an interpreter built against a missing shared library
// passes a stat and fails on first use.
bool program_runs(const std::string& path, const std::vector<std::string>& args) {
  const pid_t pid = ::fork();
  if (pid < 0) return false;
  if (pid == 0) {
    ::close(STDOUT_FILENO);
    ::close(STDERR_FILENO);
    std::vector<std::string> storage{path};
    storage.insert(storage.end(), args.begin(), args.end());
    std::vector<char*> argv;
    for (std::string& value : storage) argv.push_back(value.data());
    argv.push_back(nullptr);
    ::execv(path.c_str(), argv.data());
    ::_exit(127);
  }
  int status = 0;
  if (::waitpid(pid, &status, 0) != pid) return false;
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool is_path_argument(const std::string& value) {
  return value.find('/') != std::string::npos ||
         value.find("${HARNESS_HOME}") != std::string::npos;
}

// Config paths are absolute. ${HARNESS_HOME} is the only interpolation: it
// becomes this run's canonical home so a committed spec can name files inside
// it without a machine-specific prefix.
std::expected<std::string, std::string> expand_path(const std::string& value,
                                                    const std::filesystem::path& home) {
  static constexpr std::string_view kHomeToken = "${HARNESS_HOME}";
  std::string expanded = value;
  const std::string home_text = home.string();
  for (;;) {
    const auto pos = expanded.find(kHomeToken);
    if (pos == std::string::npos) break;
    expanded.replace(pos, kHomeToken.size(), home_text);
  }
  if (expanded.find("${") != std::string::npos) {
    return std::unexpected("unknown interpolation in '" + value + "'");
  }
  if (!std::filesystem::path(expanded).is_absolute()) {
    return std::unexpected("must be an absolute path (got '" + value +
                           "'); use ${HARNESS_HOME}/… for files in the home");
  }
  return expanded;
}

std::optional<std::string> expand_exec_paths(std::vector<std::string>& exec,
                                             const std::filesystem::path& home,
                                             const std::string& where) {
  for (std::string& argument : exec) {
    if (!is_path_argument(argument)) continue;
    auto expanded = expand_path(argument, home);
    if (!expanded) return where + " " + expanded.error();
    argument = std::move(*expanded);
  }
  return std::nullopt;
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

// An '=' or a NUL in a name would corrupt the envp array rather than fail, so the
// shape is checked rather than trusted.
bool is_valid_environment_name(std::string_view name) {
  if (name.empty()) return false;
  if (std::isdigit(static_cast<unsigned char>(name.front())) != 0) return false;
  return std::all_of(name.begin(), name.end(), [](unsigned char c) {
    return std::isalnum(c) != 0 || c == '_';
  });
}

std::expected<ModelEndpoint, std::string> parse_model(const nlohmann::json& entry) {
  if (!entry.is_object()) return std::unexpected(std::string("each model must be an object"));

  static const std::set<std::string> kKeys{"id",      "base_url", "wire_model_id", "api_key_env",
                                           "headers", "params",   "context_tokens",
                                           "input_price_per_mtok",
                                           "cached_input_price_per_mtok",
                                           "output_price_per_mtok"};
  if (const auto problem = unknown_key(entry, kKeys, "model")) return std::unexpected(*problem);

  ModelEndpoint model;
  try {
    model.id = entry.value("id", "");
    model.base_url = entry.value("base_url", "");
    model.wire_model_id = entry.value("wire_model_id", "");
    model.api_key_env = entry.value("api_key_env", "");
    if (entry.contains("headers")) {
      model.headers = entry["headers"].get<std::map<std::string, std::string>>();
    }
    model.params = entry.value("params", nlohmann::json::object());
    model.context_tokens = entry.value("context_tokens", std::int64_t{0});
    model.input_price_per_mtok = entry.value("input_price_per_mtok", 0.0);
    model.output_price_per_mtok = entry.value("output_price_per_mtok", 0.0);
    if (entry.contains("cached_input_price_per_mtok")) {
      model.cached_input_price_per_mtok = entry["cached_input_price_per_mtok"].get<double>();
    }
    model.priced = entry.contains("input_price_per_mtok") || entry.contains("output_price_per_mtok");
  } catch (const nlohmann::json::exception& error) {
    return std::unexpected(std::string("model '") + model.id + "': " + error.what());
  }
  return model;
}

std::optional<std::string> validate_model(const ModelEndpoint& model, const Config& config) {
  if (model.id.empty()) return "every model needs an id";
  const std::string where = "model '" + model.id + "'";

  if (model.base_url.empty()) return where + " needs a base_url";
  if (!model.base_url.starts_with("http://") && !model.base_url.starts_with("https://")) {
    return where + " base_url must start with http:// or https://: " + model.base_url;
  }
  if (model.wire_model_id.empty()) {
    return where + " needs a wire_model_id, the name this endpoint knows it by";
  }
  if (!model.params.is_object()) return where + " params must be an object";
  // Without it there is nothing to measure compaction against, and a run would
  // simply fail when it outgrew the window.
  if (model.context_tokens <= 0) return where + " needs a positive context_tokens";
  if (model.input_price_per_mtok < 0.0 || model.output_price_per_mtok < 0.0 ||
      model.cached_input_price_per_mtok.value_or(0.0) < 0.0) {
    return where + " prices cannot be negative";
  }

  if (model.api_key_env.empty()) return where + " needs an api_key_env";
  if (!is_valid_environment_name(model.api_key_env)) {
    return where + " api_key_env must be [A-Za-z_][A-Za-z0-9_]*: '" + model.api_key_env + "'";
  }
  // Same rule as a tool's environment: a credential that resolves nowhere is a
  // failed request at turn one rather than a failed load.
  if (!config.environment_value(model.api_key_env)) {
    return where + " api_key_env '" + model.api_key_env + "' is set neither in the config's env " +
           "nor in this process";
  }
  return std::nullopt;
}

std::expected<std::map<std::string, Executable>, std::string> parse_executables(
    const nlohmann::json& document, const std::filesystem::path& home) {
  std::map<std::string, Executable> executables;
  if (!document.contains("executables")) return executables;
  if (!document["executables"].is_object()) {
    return std::unexpected(std::string("executables must be an object"));
  }

  for (const auto& [name, value] : document["executables"].items()) {
    Executable executable;
    if (value.is_string()) {
      executable.path = value.get<std::string>();
    } else if (value.is_object()) {
      static const std::set<std::string> kKeys{"path", "check"};
      if (const auto problem = unknown_key(value, kKeys, "executable '" + name + "'")) {
        return std::unexpected(*problem);
      }
      executable.path = value.value("path", "");
      if (value.contains("check")) {
        executable.check = value["check"].get<std::vector<std::string>>();
      }
    } else {
      return std::unexpected("executable '" + name + "' must be a string or an object");
    }
    if (executable.path.empty()) return std::unexpected("executable '" + name + "' needs a path");
    auto expanded = expand_path(executable.path, home);
    if (!expanded) return std::unexpected("executable '" + name + "' " + expanded.error());
    executable.path = std::move(*expanded);
    executables.emplace(name, std::move(executable));
  }
  return executables;
}

std::optional<std::string> validate_executable(const std::string& name,
                                               const Executable& executable) {
  const std::string where = "executable '" + name + "'";
  if (!is_executable(executable.path)) {
    return where + " is not an executable file: " + executable.path;
  }
  if (!executable.check.empty() && !program_runs(executable.path, executable.check)) {
    return where + " failed its check: " + executable.path;
  }
  return std::nullopt;
}

// Shape only: JSON to struct, with defaults filled and paths resolved. Fails on
// what cannot be read at all; whether the result makes sense is validate_tool's
// job, so neither function has to do both badly.
std::expected<ToolSpec, std::string> parse_tool(const nlohmann::json& entry,
                                                const std::filesystem::path& home) {
  if (!entry.is_object()) return std::unexpected(std::string("each tool must be an object"));

  static const std::set<std::string> kToolKeys{
      "name", "description", "input_schema", "strict", "ends_loop",
      "exec", "env", "max_output_bytes", "agent", "returns_images"};
  if (const auto problem = unknown_key(entry, kToolKeys, "tool")) return std::unexpected(*problem);

  ToolSpec tool;
  try {
    tool.name = entry.value("name", "");
    tool.description = entry.value("description", "");
    // The API requires every tool to carry an object schema. A tool that takes no
    // arguments still needs one, so synthesize it rather than make the author
    // write the boilerplate.
    tool.input_schema = entry.value(
        "input_schema",
        nlohmann::json{{"type", "object"}, {"properties", nlohmann::json::object()}});
    tool.strict = entry.value("strict", false);
    tool.ends_loop = entry.value("ends_loop", false);
    tool.returns_images = entry.value("returns_images", false);
    if (entry.contains("exec")) tool.exec = entry["exec"].get<std::vector<std::string>>();
    if (entry.contains("env")) tool.env = entry["env"].get<std::vector<std::string>>();
    tool.max_output_bytes = entry.value("max_output_bytes", std::size_t{1024 * 1024});
    tool.agent = entry.value("agent", "");
  } catch (const nlohmann::json::exception& error) {
    return std::unexpected(std::string("tool '") + tool.name + "': " + error.what());
  }

  // An element containing a '/' or ${HARNESS_HOME} is a path; anything else is a
  // name or a flag and is passed through untouched. One rule, no extension sniffing.
  if (const auto problem = expand_exec_paths(tool.exec, home, "tool '" + tool.name + "'")) {
    return std::unexpected(*problem);
  }
  if (!tool.agent.empty()) {
    auto expanded = expand_path(tool.agent, home);
    if (!expanded) return std::unexpected("tool '" + tool.name + "' agent " + expanded.error());
    tool.agent = std::move(*expanded);
    const std::string file = std::filesystem::path(tool.agent).filename().string();
    const auto open = file.find('{');
    const auto close = file.find('}');
    if (open != std::string::npos || close != std::string::npos) {
      if (open == std::string::npos || close == std::string::npos || close < open ||
          file.find_first_of("{}", close + 1) != std::string::npos) {
        return std::unexpected("tool '" + tool.name + "' agent file name may hold one {argument}: " + file);
      }
      tool.agent_argument = file.substr(open + 1, close - open - 1);
    }
    if (std::filesystem::path(tool.agent).parent_path().string().find_first_of("{}") != std::string::npos) {
      return std::unexpected("tool '" + tool.name + "' agent may pick by argument only in its file name");
    }
  }
  return tool;
}

// Everything checkable without leaving this tool: field rules, the schema
// contract the API will enforce later, and that whatever it names is on disk.
// Shared by tools and the context provider: argv[0] resolves, and every argument
// the parser treated as a path is really there.
std::optional<std::string> validate_exec(const std::vector<std::string>& exec,
                                         const std::map<std::string, Executable>& executables,
                                         const std::string& where) {
  const std::string& program = exec.front();
  if (program.find('/') == std::string::npos) {
    if (executables.find(program) == executables.end()) {
      std::string declared;
      for (const auto& [name, unused] : executables) {
        (void)unused;
        declared += (declared.empty() ? "" : ", ") + name;
      }
      return where + " names an executable that is not declared: '" + program + "'" +
             (declared.empty() ? "" : "; declared: " + declared);
    }
  } else if (!is_executable(program)) {
    return where + " exec is not an executable file: " + program;
  }

  std::error_code code;
  for (std::size_t index = 1; index < exec.size(); ++index) {
    const std::string& argument = exec[index];
    if (argument.find('/') == std::string::npos) continue;
    if (!std::filesystem::exists(argument, code)) {
      return where + " argument is a path that does not exist: " + argument;
    }
  }
  return std::nullopt;
}

std::optional<std::string> validate_tool(const ToolSpec& tool,
                                        const std::map<std::string, Executable>& executables) {
  const std::string where = "tool '" + tool.name + "'";

  if (!is_safe_name(tool.name)) {
    return "tool name must be 1-64 characters of [A-Za-z0-9_-]: '" + tool.name + "'";
  }
  if (tool.description.empty()) return where + " needs a description";

  if (!is_object_schema(tool.input_schema)) {
    return where + " needs an input_schema with \"type\": \"object\"";
  }
  if (tool.strict) {
    const bool closed = tool.input_schema.contains("additionalProperties") &&
                        tool.input_schema["additionalProperties"] == false;
    const bool has_required = tool.input_schema.contains("required") &&
                              tool.input_schema["required"].is_array();
    if (!closed || !has_required) {
      return where + " is strict, so its input_schema needs additionalProperties:false and required";
    }
  }

  if (!tool.agent.empty()) {
    // A call is answered by exactly one thing: a subprocess or a child agent.
    if (!tool.exec.empty()) return where + " cannot have both exec and agent";
    if (tool.name == "sleep" || tool.name == "finish_task_and_quit") {
      return where + " is a harness primitive and cannot start an agent";
    }
    // Starting a child that ends the parent would throw the child's answer away.
    if (tool.ends_loop) return where + " starts an agent, so it cannot set ends_loop";
    if (!tool.env.empty()) return where + " starts an agent; the agent's own spec names its env";
    if (!tool.agent_argument.empty()) {
      const auto& schema = tool.input_schema;
      const bool required = schema.contains("required") && schema["required"].is_array() &&
                            std::find(schema["required"].begin(), schema["required"].end(),
                                      tool.agent_argument) != schema["required"].end();
      const bool text = schema.contains("properties") && schema["properties"].contains(tool.agent_argument) &&
                        schema["properties"][tool.agent_argument].value("type", "") == "string";
      if (!is_safe_name(tool.agent_argument) || !required || !text) {
        return where + " picks its agent by '{" + tool.agent_argument +
               "}', which must be a required string property of input_schema";
      }
    }
  }

  if (tool.name == "sleep") {
    if (!tool.exec.empty()) return where + " cannot have exec; the harness implements it";
    if (tool.ends_loop) return where + " cannot set ends_loop";
  } else if (tool.name == "finish_task_and_quit") {
    if (!tool.ends_loop) return where + " must set ends_loop";
    if (!tool.exec.empty()) return where + " cannot have exec";
  } else if (tool.has_nothing_to_run() && !tool.ends_loop) {
    // A tool that runs nothing and ends nothing is inert, and almost certainly a
    // forgotten script path rather than an intention.
    return where + " has neither script nor exec, so it must set ends_loop";
  }

  if (tool.max_output_bytes == 0) return where + " needs a positive max_output_bytes";
  if (tool.returns_images && tool.exec.empty()) return where + " sets returns_images but runs nothing";

  if (tool.exec.empty()) return std::nullopt;
  return validate_exec(tool.exec, executables, where);
}

std::expected<Config, ConfigError> load_config_within(
    const std::filesystem::path& path, const std::filesystem::path& home,
    std::vector<std::filesystem::path>& loading);

// A child spec is validated as fully as the root, before the root spends anything:
// a subagent that cannot start is the same failure as a tool that cannot, found
// later and after paying for the turns that led to it.
std::expected<std::shared_ptr<Config>, std::string> load_child(const std::string& path,
                                                               const std::string& where,
                                                               const std::filesystem::path& home,
                                                               std::vector<std::filesystem::path>& loading) {
  std::error_code code;
  const std::filesystem::path spec = std::filesystem::canonical(path, code);
  if (code) return std::unexpected(where + " spec does not exist: " + path);
  if (std::find(loading.begin(), loading.end(), spec) != loading.end()) {
    return std::unexpected(where + " " + spec.string() + " is already being loaded; agents cannot start "
                           "themselves, directly or through another agent");
  }
  auto child = load_config_within(spec, home, loading);
  if (!child) return std::unexpected(where + " " + spec.string() + ": " + child.error().message);
  if (!child->agent_id.empty()) {
    return std::unexpected(where + " " + spec.string() + " declares agent_id; a subagent lives inside its "
                           "parent's run and has no home of its own");
  }
  return std::make_shared<Config>(std::move(*child));
}

// A pattern loads every spec it matches now, so a call can only ever pick one
// that was checked; a pattern matching nothing is a tool that could never work.
std::optional<std::string> load_agent(ToolSpec& tool, const std::filesystem::path& home,
                                      std::vector<std::filesystem::path>& loading) {
  const std::string where = "tool '" + tool.name + "' agent";
  if (tool.agent_argument.empty()) {
    auto child = load_child(tool.agent, where, home, loading);
    if (!child) return child.error();
    tool.agent = std::filesystem::canonical(tool.agent).string();
    tool.agent_config = std::move(*child);
    return std::nullopt;
  }
  const std::filesystem::path pattern(tool.agent);
  const std::string file = pattern.filename().string();
  const std::string prefix = file.substr(0, file.find('{'));
  const std::string suffix = file.substr(file.find('}') + 1);
  std::error_code code;
  for (const auto& entry : std::filesystem::directory_iterator(pattern.parent_path(), code)) {
    const std::string name = entry.path().filename().string();
    if (name.size() <= prefix.size() + suffix.size() || !name.starts_with(prefix) || !name.ends_with(suffix)) {
      continue;
    }
    const std::string value = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    if (!is_safe_name(value)) continue;
    auto child = load_child(entry.path().string(), where, home, loading);
    if (!child) return child.error();
    tool.agent_choices.emplace(value, std::move(*child));
  }
  if (code) return where + " directory cannot be read: " + pattern.parent_path().string();
  if (tool.agent_choices.empty()) return where + " pattern matches no spec: " + tool.agent;
  return std::nullopt;
}

}  // namespace

const ToolSpec* Config::find_tool(std::string_view name) const {
  const auto found = std::find_if(tools.begin(), tools.end(),
                                  [&](const ToolSpec& tool) { return tool.name == name; });
  return found == tools.end() ? nullptr : &*found;
}

std::filesystem::path default_home() {
  if (const char* override_path = ::getenv("HARNESS_HOME"); override_path != nullptr) {
    return std::filesystem::path(override_path);
  }
  const char* home = ::getenv("HOME");
  return std::filesystem::path(home == nullptr ? "." : home) / ".harness";
}

std::filesystem::path Config::prompt_path(std::string_view name) const {
  if (name.empty() || home.empty()) return {};

  std::error_code code;
  const auto root = std::filesystem::canonical(prompt_library(), code);
  if (code) return {};
  const auto candidate = std::filesystem::weakly_canonical(root / name, code);
  if (code) return {};

  // Containment, checked on the canonical path so that "../" cannot walk out.
  const std::string root_text = root.string() + std::filesystem::path::preferred_separator;
  if (!candidate.string().starts_with(root_text)) return {};
  if (!std::filesystem::is_regular_file(candidate, code)) return {};
  return candidate;
}

std::vector<std::string> Config::available_prompts() const {
  std::vector<std::string> names;
  std::error_code code;
  for (const auto& entry : std::filesystem::directory_iterator(prompt_library(), code)) {
    // Roles, not filenames: a config names "close", the library holds close.md.
    if (entry.is_regular_file(code) && entry.path().extension() == ".md") {
      names.push_back(entry.path().stem().string());
    }
  }
  std::sort(names.begin(), names.end());
  return names;
}

std::optional<std::string> Config::environment_value(const std::string& name) const {
  const auto declared = env.find(name);
  if (declared != env.end()) return declared->second;
  const char* inherited = ::getenv(name.c_str());
  if (inherited != nullptr) return std::string(inherited);
  return std::nullopt;
}

std::string Config::resolve_program(const std::string& program) const {
  if (program.find('/') != std::string::npos) return program;
  const auto found = executables.find(program);
  return found == executables.end() ? std::string{} : found->second.path;
}

bool Config::has_terminating_tool() const {
  return std::any_of(tools.begin(), tools.end(),
                     [](const ToolSpec& tool) { return tool.ends_loop; });
}

std::expected<Config, ConfigError> load_config(const std::filesystem::path& path,
                                               const std::filesystem::path& home) {
  std::vector<std::filesystem::path> loading;
  return load_config_within(path, home, loading);
}

namespace {

// `loading` is the chain of specs from the root to this one, so a cycle is caught
// by path rather than by running out of stack.
std::expected<Config, ConfigError> load_config_within(
    const std::filesystem::path& path, const std::filesystem::path& home,
    std::vector<std::filesystem::path>& loading) {
  std::error_code canonical_code;
  const std::filesystem::path self = std::filesystem::canonical(path, canonical_code);
  if (!canonical_code) loading.push_back(self);
  struct PopOnReturn {
    std::vector<std::filesystem::path>& chain;
    bool pushed;
    ~PopOnReturn() { if (pushed) chain.pop_back(); }
  } pop{loading, !canonical_code};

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
      "model", "agent_role", "agent_id",
      "context", "compaction", "retry", "executables", "env", "budget", "max_turns",
      "tools", "logging", "background_after_seconds"};
  if (const auto problem = unknown_key(document, kTopLevel, "config")) return fail(*problem);

  Config config;
  config.base_dir = std::filesystem::absolute(path).parent_path();

  if (!home.is_absolute()) {
    return fail("harness home must be an absolute path: " + home.string() +
                " (got a relative path; set HARNESS_HOME to an absolute directory)");
  }
  std::error_code code;
  if (!std::filesystem::is_directory(home, code)) {
    return fail("harness home is not a directory: " + home.string() +
                " (create it, or set HARNESS_HOME)");
  }
  config.home = std::filesystem::canonical(home, code);
  if (code) {
    return fail("harness home is not a directory: " + home.string() +
                " (create it, or set HARNESS_HOME)");
  }
  if (!std::filesystem::is_directory(config.prompt_library(), code)) {
    return fail("no prompt library at " + config.prompt_library().string());
  }

  config.agent_role = document.value("agent_role", "");
  if (config.agent_role.empty()) {
    return fail("agent_role is required: a role held by the prompt library");
  }
  const auto prompt_file = config.prompt_path(config.agent_role + ".md");
  if (prompt_file.empty()) {
    std::string available;
    for (const std::string& role : config.available_prompts()) {
      available += (available.empty() ? "" : ", ") + role;
    }
    return fail("no role '" + config.agent_role + "' in the prompt library" +
                (available.empty() ? "" : "; available: " + available));
  }
  {
    std::ifstream prompt(prompt_file);
    if (!prompt) return fail("cannot read prompt: " + prompt_file.string());
    std::ostringstream buffer;
    buffer << prompt.rdbuf();
    config.role_prompt = buffer.str();
  }
  if (config.role_prompt.empty()) return fail("role prompt is empty: " + prompt_file.string());

  if (document.contains("agent_id")) {
    const auto& entry = document["agent_id"];
    if (!entry.is_string() || !is_safe_name(entry.get<std::string>())) {
      return fail("agent_id must be 1-64 characters of [A-Za-z0-9_-]: it names a directory");
    }
    config.agent_id = entry.get<std::string>();
  }

  if (document.contains("logging")) {
    if (!document["logging"].is_boolean()) return fail("logging must be a boolean");
    config.logging = document["logging"].get<bool>();
  }

  if (document.contains("background_after_seconds")) {
    const auto& value = document["background_after_seconds"];
    if (!value.is_number() || value.get<double>() < 0) {
      return fail("background_after_seconds must be a non-negative number");
    }
    config.background_after_seconds = value.get<double>();
  }

  if (document.contains("env")) {
    if (!document["env"].is_object()) return fail("env must be an object of name to value");
    for (const auto& [name, value] : document["env"].items()) {
      if (!is_valid_environment_name(name)) {
        return fail("env name must be [A-Za-z_][A-Za-z0-9_]*: '" + name + "'");
      }
      if (!value.is_string()) return fail("env value for '" + name + "' must be a string");
      config.env.emplace(name, value.get<std::string>());
    }
  }

  if (document.contains("env")) {
    if (!document["env"].is_object()) return fail("env must be an object of name to value");
    for (const auto& [name, value] : document["env"].items()) {
      if (!is_valid_environment_name(name)) {
        return fail("env name must be [A-Za-z_][A-Za-z0-9_]*: '" + name + "'");
      }
      if (!value.is_string()) return fail("env value for '" + name + "' must be a string");
      config.env.emplace(name, value.get<std::string>());
    }
  }

  const auto budget = document.value("budget", nlohmann::json::object());
  static const std::set<std::string> kBudgetKeys{"tokens", "usd", "wall_clock_seconds", "max_turns",
                                                 "sleep_seconds", "sleep_call_seconds"};
  if (const auto problem = unknown_key(budget, kBudgetKeys, "budget")) return fail(*problem);
  config.budget.usd = budget.value("usd", 0.0);
  if (config.budget.usd < 0.0) return fail("budget.usd cannot be negative");
  config.budget.max_turns = budget.value("max_turns", 0);
  config.budget.tokens = budget.value("tokens", std::int64_t{0});
  config.budget.wall_clock_seconds = budget.value("wall_clock_seconds", std::int64_t{0});
  config.budget.sleep_seconds = budget.value("sleep_seconds", -1.0);
  config.budget.sleep_call_seconds = budget.value("sleep_call_seconds", -1.0);
  if (config.budget.max_turns == 0) config.budget.max_turns = document.value("max_turns", 0);
  if (config.budget.tokens <= 0) return fail("budget.tokens must be positive");
  if (config.budget.wall_clock_seconds < 0) return fail("budget.wall_clock_seconds cannot be negative");
  if (config.budget.max_turns < 0) return fail("max_turns cannot be negative");


  if (!document.contains("tools") || !document["tools"].is_array()) {
    return fail("tools must be an array");
  }
  if (document["tools"].empty()) return fail("at least one tool is required");

  if (!document.contains("model") || !document["model"].is_object()) {
    return fail("model must be one endpoint object; there is no fallback list");
  }
  {
    auto model = parse_model(document["model"]);
    if (!model) return fail(model.error());
    if (const auto problem = validate_model(*model, config)) return fail(*problem);
    config.model = std::move(*model);
  }

  auto executables = parse_executables(document, config.home);
  if (!executables) return fail(executables.error());
  config.executables = std::move(*executables);
  for (const auto& [name, executable] : config.executables) {
    if (const auto problem = validate_executable(name, executable)) return fail(*problem);
  }

  std::set<std::string> seen;
  for (const auto& entry : document["tools"]) {
    auto tool = parse_tool(entry, config.home);
    if (!tool) return fail(tool.error());
    if (const auto problem = validate_tool(*tool, config.executables)) return fail(*problem);
    for (const std::string& name : tool->env) {
      if (!is_valid_environment_name(name)) {
        return fail("tool '" + tool->name + "' env name must be [A-Za-z_][A-Za-z0-9_]*: '" +
                    name + "'");
      }
      // Otherwise the variable is simply absent in the child, and the tool
      // discovers that at turn one instead of here.
      if (!config.environment_value(name)) {
        return fail("tool '" + tool->name + "' declares env '" + name +
                    "' but it is set neither in the config's env nor in this process; "
                    "add it to env with a default if it is optional");
      }
    }
    if (!seen.insert(tool->name).second) return fail("duplicate tool name: " + tool->name);
    if (!tool->agent.empty()) {
      if (const auto problem = load_agent(*tool, home, loading)) return fail(*problem);
    }
    config.tools.push_back(std::move(*tool));
  }
  for (const std::string& name : harness_primitives()) {
    if (config.find_tool(name) == nullptr) {
      return fail("tool name '" + name + "' is required");
    }
  }

  if (document.contains("compaction")) {
    const auto& entry = document["compaction"];
    if (!entry.is_object()) return fail("compaction must be an object");
    if (entry.contains("threshold")) {
      return fail("compaction.threshold is gone: set compaction.trigger_tokens, the prompt size "
                  "in tokens at which compaction starts");
    }
    static const std::set<std::string> kKeys{"trigger_tokens", "tool_output_max_chars",
                                             "protect_recent_messages",
                                             "protect_leading_messages",
                                             "target_compaction_rate", "compactor_role"};
    if (const auto problem = unknown_key(entry, kKeys, "compaction")) return fail(*problem);

    config.compaction.trigger_tokens = entry.value("trigger_tokens", std::int64_t{0});
    config.compaction.tool_output_max_chars =
        entry.value("tool_output_max_chars", std::size_t{2000});
    config.compaction.protect_recent_messages = entry.value("protect_recent_messages", 8);
    config.compaction.protect_leading_messages = entry.value("protect_leading_messages", 4);
    config.compaction.target_compaction_rate = entry.value("target_compaction_rate", 0.5);
    config.compaction.compactor_role = entry.value("compactor_role", "");

    if (config.compaction.target_compaction_rate <= 0.0 ||
        config.compaction.target_compaction_rate > 1.0) {
      return fail("compaction.target_compaction_rate must be between 0 and 1");
    }
    if (!config.compaction.compactor_role.empty() &&
        config.prompt_path(config.compaction.compactor_role + ".md").empty()) {
      return fail("compaction.compactor_role names no role in the prompt library: '" +
                  config.compaction.compactor_role + "'");
    }

    if (config.compaction.trigger_tokens < 0) {
      return fail("compaction.trigger_tokens cannot be negative");
    }
    if (config.compaction.trigger_tokens >= config.model.context_tokens) {
      return fail("compaction.trigger_tokens (" + std::to_string(config.compaction.trigger_tokens) +
                  ") must be below the model's context_tokens (" +
                  std::to_string(config.model.context_tokens) + ")");
    }
    if (config.compaction.tool_output_max_chars == 0) {
      return fail("compaction.tool_output_max_chars must be positive");
    }
    if (config.compaction.protect_recent_messages < 0) {
      return fail("compaction.protect_recent_messages cannot be negative");
    }
    if (config.compaction.protect_leading_messages < 0) {
      return fail("compaction.protect_leading_messages cannot be negative");
    }
  }

  if (document.contains("retry")) {
    const auto& entry = document["retry"];
    if (!entry.is_object()) return fail("retry must be an object");
    static const std::set<std::string> kKeys{"attempts", "base_delay_ms", "max_delay_ms"};
    if (const auto problem = unknown_key(entry, kKeys, "retry")) return fail(*problem);

    config.retry.attempts = entry.value("attempts", 3);
    config.retry.base_delay_ms = entry.value("base_delay_ms", 500);
    config.retry.max_delay_ms = entry.value("max_delay_ms", 30000);

    if (config.retry.attempts < 1) return fail("retry.attempts must be at least 1");
    if (config.retry.base_delay_ms < 0) return fail("retry.base_delay_ms cannot be negative");
    if (config.retry.max_delay_ms < config.retry.base_delay_ms) {
      return fail("retry.max_delay_ms cannot be below base_delay_ms");
    }
  }

  if (document.contains("context")) {
    const auto& entry = document["context"];
    if (!entry.is_object()) return fail("context must be an object");
    static const std::set<std::string> kKeys{"exec", "env", "max_output_bytes", "max_tokens"};
    if (const auto problem = unknown_key(entry, kKeys, "context")) return fail(*problem);

    if (!entry.contains("exec")) return fail("context needs an exec");
    config.context.exec = entry["exec"].get<std::vector<std::string>>();
    if (config.context.exec.empty()) return fail("context exec is empty");
    if (entry.contains("env")) config.context.env = entry["env"].get<std::vector<std::string>>();
    config.context.max_output_bytes = entry.value("max_output_bytes", std::size_t{256 * 1024});
    config.context.max_tokens = entry.value("max_tokens", std::int64_t{0});
    if (entry.contains("max_tokens") && config.context.max_tokens <= 0) {
      return fail("context.max_tokens must be positive");
    }
    if (config.context.max_tokens >= config.model.context_tokens && config.model.context_tokens > 0) {
      return fail("context.max_tokens leaves no room in model '" + config.model.id + "' (" +
                  std::to_string(config.model.context_tokens) + " context tokens)");
    }

    if (const auto problem = expand_exec_paths(config.context.exec, config.home, "context")) {
      return fail(*problem);
    }
    if (const auto problem = validate_exec(config.context.exec, config.executables, "context")) {
      return fail(*problem);
    }
    for (const std::string& name : config.context.env) {
      if (!config.environment_value(name)) {
        return fail("context declares env '" + name +
                    "' but it is set neither in the config's env nor in this process");
      }
    }
  }

  if (config.budget.usd > 0.0) {
    if (!config.model.priced) {
      return fail("budget.usd is set but model '" + config.model.id +
                  "' declares no price; a dollar ceiling cannot be enforced against an "
                  "endpoint whose cost is unknown (declare 0 if it is free)");
    }
  }

  // Without a turn cap the model decides when to stop, which is only safe if it
  // has something to stop with. Otherwise the run can only end by exhausting a
  // budget, which is a timeout dressed up as a completion.
  if (config.budget.max_turns == 0 && !config.has_terminating_tool()) {
    return fail(
        "max_turns is unset, so at least one allowed tool must set ends_loop; "
        "otherwise nothing can end the run");
  }

  return config;
}

}  // namespace

}  // namespace Harness
