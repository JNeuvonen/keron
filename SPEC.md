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
declared tools, hooks match declared tools, budgets are positive, the prompt file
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
| `python` | path | when a tool uses `script` | live | Validated by **running** it. |
| `cwd` | path | no | parsed | Working directory for tool processes. |
| `budget.tokens` | int | yes | live | Checked before the call that would spend them. |
| `budget.usd` | number | no | parsed | The unit that actually matters; needs a price table to enforce. |
| `budget.wall_clock_seconds` | int | yes | live | |
| `budget.max_turns` | int | yes | live | Also accepted top-level as `max_turns`. |
| `transcript_path` | path | no | parsed | Where the run is written for replay and audit. |
| `allowed_tools` | string[] | no | parsed | Subset of declared tools this run may call. Empty means all. |
| `tools[]` | array | yes | live | At least one. |
| `hooks` | object | no | parsed | `pre_tool_use`, `post_tool_use`. |

**Status** — `live` means the loop uses it today; `parsed` means it is validated
and available but nothing consumes it yet, because the provider is not wired.

### `tools[]`

| Field | Type | Required | Notes |
|---|---|---|---|
| `name` | string | yes | 1-64 chars of `[A-Za-z0-9_-]`, unique. |
| `description` | string | yes | The model reads this to decide when to call it. |
| `input_schema` | object | no | Must be `{"type": "object", ...}`. Defaults to an empty object schema. |
| `strict` | bool | no | Requires `additionalProperties: false` and `required`. |
| `script` | path | one of | Run with `python`. |
| `exec` | string[] | one of | Arbitrary argv, for tools that are not Python. |
| `env` | string[] | no | Allowlist. Undeclared variables are **absent** from the child. |
| `timeout_ms` | int | no | Default 30000. On expiry the process **group** is killed. |
| `max_output_bytes` | int | no | Default 1 MiB. |

A tool with neither `script` nor `exec` is a **signal tool**: the loop records the
call and stops without executing anything. That is `work_complete` or
`needs_human` without the harness knowing what they mean.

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

### `hooks`

Subprocesses on the same protocol, run around a tool call.

```json
"hooks": {
  "pre_tool_use":  [{ "match": "postgres_query", "script": "hooks/assert_read_only.py" }],
  "post_tool_use": [{ "match": "*", "script": "hooks/audit_log.py" }]
}
```

`match` is a tool name or `*`. Each hook needs exactly one of `script` or `exec`
— unlike a tool, a hook with nothing to run is meaningless.

**pre_tool_use** receives `{"hook", "tool", "input"}` and answers:

```json
{ "decision": "allow" }
{ "decision": "deny", "reason": "this tool is read-only" }
```

A denial reaches the model as the tool result, so it can rewrite the call instead
of repeating it.

**post_tool_use** receives `{"hook", "tool", "input", "result"}`. Its output is
ignored; the side effect is the point — an audit trail of what a machine did on
someone's behalf, with the harness never learning why that matters.

## Deliberately absent

The full take/leave reasoning against the Claude Agent SDK's surface is in
[PRIOR_ART.md](PRIOR_ART.md).

No built-in tools. Claude Code ships Bash, Read, Edit and Glob and needs
`permission_mode` and allow/deny rules to make them safe; every tool here is
consumer-declared and narrow by construction, so that apparatus solves a problem
this design does not have.

Also absent: MCP (subprocess tools cover the same ground), skills, filesystem
settings discovery, sessions and resume. Subagents and streaming are deferred
rather than rejected.
