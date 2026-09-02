# Run configuration

One JSON file describes one agent: which model, which prompt, which tools, and
what it is allowed to spend. Point the harness at a different file and it is a
different agent.

[EXAMPLE_SPEC.json](EXAMPLE_SPEC.json) is the canonical example and is loaded by
the test suite, so it cannot drift from what the loader actually accepts.

```bash
harness --config EXAMPLE_SPEC.json     # validate and print the resolved plan
```

## Validation happens before the run, not during it

`load_config` checks everything reachable from disk before a single token is
spent: every script and exec target exists, the interpreter actually runs, tool
names are unique and safe, schemas are object schemas, `allowed_tools` names only
declared tools, budgets are positive, the prompt file
is readable.

**Unknown fields are rejected.** A misspelled `max_turnz` is not ignored — that
would mean a budget the author believes is set simply is not.

## Fields

Relative paths resolve against the directory holding the config file.

| Field | Type | Required | Status | Notes |
|---|---|---|---|---|
| `model` | string | yes | live | Exact model id. |
| `fallback_model` | string | no | parsed | Used when the primary is unavailable. |
| `effort` | enum | no | parsed | `low` `medium` `high` `xhigh` `max`. Empty leaves the API default. |
| `betas` | string[] | no | parsed | Beta headers, e.g. `compact-2026-01-12` for compaction. |
| `system_prompt_file` | path | yes | live | Read at load; must be non-empty. |
| `system_prompt_append` | string \| null | no | live | Appended to the prompt. Lets many runs share one file. |
| `executables` | object | when a tool runs something | live | Named programs. See below. |
| `cwd` | path | no | live | Working directory for tool processes. Defaults to the config's directory. |
| `budget.tokens` | int | yes | live | Checked before the call that would spend them. |
| `budget.usd` | number | no | parsed | The unit that actually matters; needs a price table to enforce. |
| `budget.wall_clock_seconds` | int | yes | live | |
| `budget.max_turns` | int | no | live | Omit or 0 for no cap — then a tool must set `ends_loop`. Also accepted top-level as `max_turns`. |
| `transcript_path` | path | no | parsed | Where the run is written for replay and audit. |
| `allowed_tools` | string[] | no | parsed | Subset of declared tools this run may call. Empty means all. |
| `tools[]` | array | yes | live | At least one. |

**Status** — `live` means the loop uses it today; `parsed` means it is validated
and available but nothing consumes it yet, because the provider is not wired.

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

### `tools[]`

| Field | Type | Required | Notes |
|---|---|---|---|
| `name` | string | yes | 1-64 chars of `[A-Za-z0-9_-]`, unique. |
| `description` | string | yes | The model reads this to decide when to call it. |
| `input_schema` | object | no | Must be `{"type": "object", ...}`. Defaults to an empty object schema. |
| `strict` | bool | no | Requires `additionalProperties: false` and `required`. |
| `ends_loop` | bool | no | Calling this tool stops the run. |
| `exec` | string[] | unless `ends_loop` | argv. See **Executables** below. |
| `env` | string[] | no | Allowlist. Undeclared variables are **absent** from the child. |
| `timeout_ms` | int | no | Default 30000. On expiry the process **group** is killed. |
| `max_output_bytes` | int | no | Default 1 MiB. |

**`ends_loop` is independent of having something to run.** A bare `work_complete`
ends the run without executing anything; a `submit_filing` could run and then end.
A tool with neither `script` nor `exec` and no `ends_loop` is inert — almost
always a forgotten script path — and is rejected.

**When `max_turns` is omitted the model decides when to stop**, so at least one
tool it is allowed to call must set `ends_loop`. Otherwise the run could only end
by exhausting a budget, which is a timeout dressed up as a completion. A
terminating tool excluded by `allowed_tools` does not count.

### Tool protocol

JSON arguments on stdin, one JSON value on stdout, exit 0.

- **stdout must parse as exactly one JSON value.** A stray `print()` fails the
  call and shows the raw output. Guessing which line was meant to be the result
  is how a wrong number reaches a ledger.
- **stderr is a log,** captured and never parsed. Warnings and tracebacks are safe.
- **A non-zero exit is a failure,** and the tool's stderr is handed to the model
  so it can react rather than retry blindly.

Because the harness only runs what the config names, **safety is the tool's job**.
The read-only SQL tool is read-only because its DSN says so, not because the
harness checked.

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
