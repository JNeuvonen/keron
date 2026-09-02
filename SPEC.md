# Run configuration

One JSON file describes one agent: which model, which prompt, which tools, and
what it is allowed to spend. Point the harness at a different file and it is a
different agent.

[EXAMPLE_SPEC.json](EXAMPLE_SPEC.json) is the canonical example and is loaded by
the test suite, so it cannot drift from what the loader actually accepts.

```bash
TENANT_DSN=postgresql://... harness EXAMPLE_SPEC.json
```

The example declares `TENANT_DSN`, so validating it requires that variable to be
present. That is deliberate: a config is validated *as it would run here*, and a
tool whose credential is missing would otherwise discover it at turn one.

## Validation happens before the run, not during it

`load_config` checks everything reachable from disk before a single token is
spent: every declared executable exists and runs, every path argument exists, tool
names are unique and safe, schemas are object schemas, budgets are positive,
the prompt file
is readable.

**Unknown fields are rejected.** A misspelled `max_turnz` is not ignored — that
would mean a budget the author believes is set simply is not.

## Fields

Relative paths resolve against the directory holding the config file.

| Field | Type | Required | Status | Notes |
|---|---|---|---|---|
| `models` | object[] | yes | live | Endpoints, tried in order. See below. |
| `agent_role` | string | yes | live | A role held by the home's prompt library. |
| `context` | object | no | parsed | Fetches dynamic context at run start. See below. |
| `compaction` | object | no | parsed | When and how to prune. See below. |
| `executables` | object | when a tool runs something | live | Named programs. See below. |
| `env` | object | no | live | Values handed to tools that ask for them. See below. |
| `budget.tokens` | int | yes | parsed | Checked before the call that would spend them. |
| `budget.usd` | number | no | parsed | The unit that actually matters; needs a price table to enforce. |
| `budget.wall_clock_seconds` | int | yes | parsed | |
| `budget.max_turns` | int | no | live | Omit or 0 for no cap — then a tool must set `ends_loop`. Also accepted top-level as `max_turns`. |
| `tools[]` | array | yes | live | At least one. |

**Status** — `live` means the loader uses it today; `parsed` means it is validated
and available on `Config` but nothing consumes it yet, because there is no loop.

## The harness home

Everything the harness owns on disk lives in one directory:

```
~/.harness/
├── prompts_library/     every prompt a run or a subagent may name
└── runs/                transcripts
```

**Tools run with the home as their working directory.** One home per customer is
the intended shape, so whatever a tool writes relatively lands inside that
customer's directory rather than wherever the scheduler happened to start the
harness. There is no config field for it, for the same reason there is none for
the home itself.

It comes from `HARNESS_HOME`, else `~/.harness`. **Never from the
config** — a config gets committed and shared, and a home is a property of the
machine it runs on, not of the run. Setting `home` in a config is rejected as an
unknown field.

Runs are written to `runs/` under the home. There is no config field for it — a
run's output is the harness's own, and a config that could redirect it is a
config that can scatter the audit trail.

### Roles

```json
"agent_role": "bookkeeper"
```

An agent plays a role, and the library holds one file per role — `bookkeeper`
resolves to `prompts_library/bookkeeper.md`. A config names a role, not a path,
which is the shape subagents need: each will name its own role against the same
library, and the set of roles any run could load is exactly what that directory
holds. An unknown role is refused with the available ones listed.

Roles resolve inside `prompts_library`. A name that
escapes it is rejected, checked on the canonical path so `../` cannot walk out —
so neither a config nor, later, a subagent definition can read an arbitrary file.

That matters more once subagents exist: each names its own prompt, they all
resolve against the same root, and the set a run could possibly load is exactly
the contents of one directory.

### `context`

```json
"context": {
  "exec": ["python", "context/chart_of_accounts.py"],
  "env": ["CLIENT_ID", "PERIOD"],
}
```

Whatever a run needs to know that a prompt file cannot hold: this client's chart
of accounts, the period being closed, the coding rules learned so far. Run **once
at the start**, on the same subprocess protocol as a tool — one JSON value on
stdout, exit 0.

**Its output becomes a section of the assembled system prompt.** The prompt is
built at run start from three parts in a fixed order — an environment section the
harness generates, the named prompt file verbatim, then this context — so a
prompt file can stay about *how to work* while the facts about *this* run come
from somewhere that can be current.

The order is fixed because the result is the cached prefix and reordering it
would cost a cache miss.

A failing provider stops the run before a token is spent. An agent coding entries
against a chart of accounts it could not read is worse than no run at all.

### `compaction`

```json
"compaction": {
  "threshold": 0.75,
  "tool_output_max_chars": 2000,
  "protect_recent_messages": 8,
  "protect_leading_messages": 4
}
```

When a request's prompt reaches `threshold` of the model's `context_tokens`, the
oldest tool results are truncated. Tool output dominates a long run — two hundred
query results dwarf any prompt — so cutting them buys the most room for the least
loss, and the most recent messages are left intact because the model needs its
working state more than the twentieth result from an hour ago.

Both ends are protected. The tail because the model needs its immediate working
state; the opening because the first tool results usually establish the working
set, and dropping them makes the agent fetch it all again — costing more than the
prune saved. The original task is never at risk regardless: it is a user message,
and only tool results are ever cut.

Truncation is marked in the text, so the model can tell a cut result from a short
one, and it happens once per message.

Pruning is deterministic and costs no tokens, which matters precisely when a run
is near its limit. If there is nothing left to cut and the prompt is already past
the window, the run stops as `ContextExhausted` rather than sending a request that
can only fail.

The token count comes from the provider's own accounting on the previous
response, not from a tokenizer of ours — a second opinion could disagree with the
thing actually enforcing the limit.

### `models`

Endpoints speaking the **OpenAI chat-completions** wire format, tried in order.
Anything that speaks it works: a hosted provider, a compatibility endpoint, or a
local server.

```json
"models": [
  { "id": "opus",
    "base_url": "https://api.anthropic.com/v1",
    "wire_model_id": "claude-opus-5",
    "api_key_env": "ANTHROPIC_API_KEY",
    "headers": { "anthropic-beta": "compact-2026-01-12" },
    "params": { "reasoning_effort": "high" } },
  { "id": "local",
    "base_url": "http://localhost:8000/v1",
    "wire_model_id": "qwen3-coder",
    "api_key_env": "LOCAL_LLM_KEY" }
]
```

A model is not a name — it is a URL, a credential, and whatever that endpoint
calls the model. `id` is ours and is what a transcript records; `wire_model_id`
is what goes on the wire, so the same model behind two providers stays two
entries with one name each.

`headers` is merged into every request to that endpoint and `params` into the
request body. That is where anything provider-specific goes — a beta header,
`reasoning_effort`, `temperature` — so the harness needs no field per vendor and
no top-level `effort` or `betas`.

`context_tokens` is the endpoint's window, per model because it varies by an
order of magnitude between them, and it is what compaction measures against.

`api_key_env` **names the variable holding the key, never the key.** It must
resolve, by the same rule as a tool's environment.

### `executables`

Every program a tool may run, declared once and referred to by name.

```json
"executables": {
  "python": { "path": "/opt/kirjanpito/venv/bin/python", "check": ["-c", "pass"] },
  "node": "/usr/bin/node"
}
```

A string is a path. An object adds `check`: arguments run at load, requiring exit
0. Exists-and-executable already catches a dangling venv symlink; `check` catches
the interpreter that stats fine and still will not start.

All declared executables are validated whether referenced or not — a stale entry
pointing at a missing binary is a config error worth surfacing.

**A tool's `exec[0]` is either a declared name or an absolute path. There is no
PATH lookup**, deliberately: PATH is how a tool silently runs a different
interpreter than the one you tested against. An unresolvable name is an error
listing what is declared.

**Any argument containing a `/` is a path** — resolved against the config file's
directory and required to exist. Everything else passes through untouched, so
flags and literals are safe. A bare `foo.py` beside the config is *not* treated as
a path; write `./foo.py`.

```json
"exec": ["python", "tools/postgres_query.py"]
"exec": ["node", "./render.js"]
"exec": ["/usr/bin/rg", "--json"]
```

### `env`

```json
"env": { "CLIENT_ID": "2345678-0", "PERIOD": "2026-09" }
```

Run parameters, handed to **every** tool and to the context provider
automatically. Nothing has to declare them, because nothing here is secret — a
config file gets logged, committed and diffed, and everything in it reaches every
child anyway.

Secrets take the other path: set in the harness's own environment and named in
one tool's `env`, so a credential never appears in a file and never reaches a
tool that did not ask for it.

```json
"env": { "CLIENT_ID": "2345678-0", "PERIOD": "2026-09" },
"tools": [{ "name": "postgres_query", "env": ["TENANT_DSN"], ... }]
```

Here every tool sees `CLIENT_ID` and `PERIOD`; only `postgres_query` sees
`TENANT_DSN`.

A tool may only declare a variable that resolves somewhere; otherwise it would be
silently absent in the child. For a genuinely optional variable, declare a
default in `env`. Names must be `[A-Za-z_][A-Za-z0-9_]*` — an `=` would corrupt
the child's environment rather than fail.

### `tools[]`

| Field | Type | Required | Notes |
|---|---|---|---|
| `name` | string | yes | 1-64 chars of `[A-Za-z0-9_-]`, unique. |
| `description` | string | yes | The model reads this to decide when to call it. |
| `input_schema` | object | no | Must be `{"type": "object", ...}`. Defaults to an empty object schema. |
| `strict` | bool | no | Requires `additionalProperties: false` and `required`. |
| `ends_loop` | bool | no | Calling this tool stops the run. |
| `exec` | string[] | unless `ends_loop` | argv. See **Executables** below. |
| `env` | string[] | no | Names pulled from the harness's own environment, for this tool only. The config's `env` arrives regardless. |
| `max_output_bytes` | int | no | Default 1 MiB. |

**`ends_loop` is independent of having something to run.** A bare `work_complete`
ends the run without executing anything; a `submit_filing` could run and then end.
A tool with no `exec` and no `ends_loop` is inert — almost always a forgotten
script path — and is rejected.

**When `max_turns` is omitted the model decides when to stop**, so at least one
tool it is allowed to call must set `ends_loop`. Otherwise the run could only end
by exhausting a budget, which is a timeout dressed up as a completion.

### Tool protocol

Specified, not executed. The binary loads a config; it does not spawn tools.

JSON arguments on stdin, one JSON value on stdout, exit 0.

- **stdout must parse as exactly one JSON value.** A stray `print()` fails the
  call and shows the raw output. Guessing which line was meant to be the result
  is how a wrong number reaches a ledger.
- **stderr is a log,** captured and never parsed. Warnings and tracebacks are safe.
- **There is no deadline.** The harness runs what the config names and waits for
  the answer. A tool that needs a limit sets it on its own call — a connect
  timeout on its database client — where the thing being waited on actually is.
- **A non-zero exit is a failure,** and the tool's stderr is handed to the model
  so it can react rather than retry blindly.

Because the harness only runs what the config names, **safety is the tool's job**.
The read-only SQL tool is read-only because its DSN says so, not because the
harness checked — and by the same rule, a tool that can hang carries its own
timeout rather than being cut off by a number the harness guessed.

## Deliberately absent

The full take/leave reasoning against the Claude Agent SDK's surface is in
[PRIOR_ART.md](PRIOR_ART.md).

No built-in tools. Claude Code ships Bash, Read, Edit and Glob and needs
`permission_mode` and allow/deny rules to make them safe; every tool here is
consumer-declared and narrow by construction, so that apparatus solves a problem
this design does not have.

No hooks, for the same reason. Hooks exist to wrap tools you cannot edit. Every
tool here is written by the consumer, so pre- and post-call logic goes inside the
tool script — cheaper, unable to drift from the tool it guards, and needing no
second subprocess protocol with its own timeout, ordering and failure semantics.

Also absent: MCP (subprocess tools cover the same ground), skills, filesystem
settings discovery, sessions and resume. Subagents and streaming are deferred
rather than rejected.
