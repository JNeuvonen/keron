# genericharness

**[PROJECT_GOAL.md](PROJECT_GOAL.md) is the authority on what belongs here.**

A domain-free agentic tool-calling loop. It knows about a model, a system
prompt, a set of declared tools, and budgets. It knows nothing else.

Point it at a different config and it is a different agent. A consumer ships two
things: **a config JSON and a directory of scripts.**

## The contract

Tools are subprocesses. The harness writes the tool's arguments as JSON to the
child's stdin and reads a JSON result from its stdout.

- **stdout must parse as exactly one JSON value.** A stray `print()` is a hard
  failure that shows the raw output, not something the harness tries to salvage.
  Guessing which line was meant to be the result is how a wrong number reaches a
  ledger.
- **stderr is captured as a log and never parsed.** Warnings and tracebacks are
  harmless.
- **A non-zero exit is a failure,** and the tool's stderr is handed to the model
  so it can react rather than retry blindly.
- **Each tool declares the environment variables it receives.** Everything else,
  including a credential meant for a different tool, is absent from the child
  rather than merely unused by it.
- **There is no deadline.** A tool that needs one sets it on its own call, where
  the thing being waited on is.
- **A tool with neither `script` nor `exec` is a signal tool.** The loop records
  the call and stops without executing anything. That is how a consumer expresses
  `work_complete` or `needs_human` without the harness knowing what those mean.

Because the harness only ever executes what the config names, **safety is the
tool's job**. A read-only SQL tool is read-only because its DSN says so, not
because the harness checked.

Design provenance — what was taken from the Claude Agent SDK and what was
deliberately left — is in [PRIOR_ART.md](PRIOR_ART.md).

## What stays out

Prompts, tool implementations, orchestration, storage, tenancy, retry policy
across runs, and anything that knows what the agent is for. This repository
contains no code, path, schema, or environment variable belonging to another
project, and adding one is the way this stops being reusable.

The loop also never decides whether to run again. It stops and reports why; the
caller reads the stop reason and decides, because only the caller knows what
unfinished means.

## Config

The full field reference is [SPEC.md](SPEC.md); [EXAMPLE_SPEC.json](EXAMPLE_SPEC.json)
is the canonical example and is loaded by the test suite, so it cannot drift from
what the loader accepts.


```json
{
  "models": [{ "id": "opus", "base_url": "https://api.anthropic.com/v1",
               "wire_model_id": "claude-opus-5", "api_key_env": "ANTHROPIC_API_KEY" }],
  "agent_role": "bookkeeper",
  "context": { "exec": ["python", "context/accounts.py"], "env": ["CLIENT_ID"] },
  "executables": { "python": "/opt/venv/bin/python" },
  "max_turns": 40,
  "budget": { "tokens": 200000, "wall_clock_seconds": 900 },
  "tools": [
    { "name": "postgres_query", "description": "Read-only SQL.",
      "input_schema": { "type": "object" },
      "exec": ["python", "tools/postgres_query.py"],
      "env": ["TENANT_DSN"], "max_output_bytes": 1000000 },
    { "name": "work_complete", "description": "Signal that the work is finished.",
      "ends_loop": true }
  ]
}
```

Relative paths resolve against the config file.

`load_config` checks everything it can reach before a run starts: every declared
executable, every path argument, tool names, budgets, the prompt file. A run that
cannot work must not spend tokens discovering that at turn forty.

`exec[0]` is a declared executable or an absolute path — never a PATH lookup.
`max_turns` may be omitted, in which case a tool must set `ends_loop` so the run
has a way to end.

```bash
harness --config run.json     # validate and print the resolved plan
```

## State

The provider is not wired yet. `ModelClient` is a `std::function` seam, so the
loop, the tool protocol and the config are exercised end to end against scripted
responses and real Python tool scripts, with no network.

## Build

```bash
./scripts/build.sh     # configure, build, run tests
```

## Home

Prompts, runs and logs live in one directory — `--home`, else `HARNESS_HOME`,
else `~/.harness` — with `prompts_library/` and `runs/` inside it. It is also the
working directory tools run in, so one home per customer keeps everything that
run touches in one place. The repo ships
a working one:

```bash
harness --home examples/harness_home --config EXAMPLE_SPEC.json
```

C++23, CMake, Ninja. One dependency: nlohmann/json, fetched as a pinned release
at configure time. No package manager.
