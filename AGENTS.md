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
  the call and stops without executing anything. `finish_task_and_quit` is the required
  signal that ends the run; a consumer can still declare others (`needs_human`)
  with `ends_loop`.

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
  "context": { "exec": ["python", "${HARNESS_HOME}/context/accounts.py"], "env": ["CLIENT_ID"] },
  "executables": { "python": "/opt/venv/bin/python" },
  "max_turns": 40,
  "budget": { "tokens": 200000, "wall_clock_seconds": 900 },
  "tools": [
    { "name": "postgres_query", "description": "Read-only SQL.",
      "input_schema": { "type": "object" },
      "exec": ["python", "${HARNESS_HOME}/tools/postgres_query.py"],
      "env": ["TENANT_DSN"], "max_output_bytes": 1000000 },
    { "name": "sleep", "description": "Pause this agent for N seconds.",
      "input_schema": { "type": "object", "properties": { "seconds": { "type": "number" } },
        "required": ["seconds"] } },
    { "name": "finish_task_and_quit", "description": "Signal that the work is finished.",
      "ends_loop": true }
  ]
}
```

Paths are absolute. `${HARNESS_HOME}` expands to this run's home.

`load_config` checks everything it can reach before a run starts: every declared
executable, every path argument, tool names, budgets, the prompt file. A run that
cannot work must not spend tokens discovering that at turn forty.

`exec[0]` is a declared executable or an absolute path — never a PATH lookup.
`max_turns` may be omitted, in which case a tool must set `ends_loop` so the run
has a way to end.

```bash
harness run.json     # validate and load the config
```

## State

The binary loads a config and prints it. There is no loop, no tool runner, and no
provider. `load_config` is the product.

## Build

```bash
./scripts/build.sh     # configure, build, run tests
```

## Home

Prompts, runs and logs live in one directory — `HARNESS_HOME`, else `~/.harness`
— with `prompts_library/` and `runs/` inside it. It is also the
working directory tools run in, so one home per customer keeps everything that
run touches in one place. The repo ships
a working one:

```bash
HARNESS_HOME=$PWD/examples/harness_home harness EXAMPLE_SPEC.json
```

C++23, CMake, Ninja. One dependency: nlohmann/json, fetched as a pinned release
at configure time. No package manager.

## Naming

Names say why something exists, not how it is built. A reader who sees only
the name and its call site should know the role and the effect.

The vocabulary is already in the contract and [SPEC.md](SPEC.md). Reuse it.
A C++ name that is the same concept as a config field keeps that field's
name (`ends_loop`, `wire_model_id`, `api_key_env`). Do not invent a parallel
set.

Prefer `ModelEndpoint` over `Model`, `start_tool` / `run_tool` over a single
`exec`, `halt` over `set_stop`, `load_config` over `parse`. Distinguish parse
from validate, start from run, dispatch from collect, halt from return. Do
not collapse those under `handle`, `process`, `do`, or `call`.

Do not add `_impl`, `Utils`, `helper`, `manager`, `handler`, or `internal` to
make a vague name unique. If the name needs a suffix to exist, the name is
wrong. Generic mechanism names (`ThreadPool`, `submit`) are fine for
genuinely generic pieces.

Control flow should read as the run — load, assemble the prompt, chat,
dispatch tools, collect results, halt — not get, process, impl, util.

Existing names that fail this test are not a license to add more like them.
