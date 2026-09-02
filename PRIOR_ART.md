# Prior art: the Claude Agent SDK

Why this harness has the surface it has, and why it omits most of what the
closest existing system offers.

## What was actually read

**Claude Code itself is not open source** — the npm package is a minified bundle.
The **Claude Agent SDK** is Claude Code packaged as a library: the same harness,
built-in tools, hooks, subagents, permissions and sessions. That is what this
document is drawn from.

| Repository | Version | Commit | Read |
|---|---|---|---|
| `anthropics/claude-agent-sdk-python` | 0.2.151 | `16606a32` | 2026-09-02 |
| `anthropics/claude-agent-sdk-typescript` | — | `eefd0df1` | 2026-09-02 |

The surface below is `ClaudeAgentOptions` in `src/claude_agent_sdk/types.py`. It
will drift; re-read before treating this as current.

## The observed surface

**Options:** `tools` · `allowed_tools` · `disallowed_tools` · `system_prompt`
(string, preset, or file) · `mcp_servers` · `strict_mcp_config` ·
`permission_mode` · `can_use_tool` · `permission_prompt_tool_name` · `hooks` ·
`agents` · `skills` · `sandbox` · `model` · `fallback_model` · `betas` ·
`max_turns` · `max_budget_usd` · `cwd` · `env` · `add_dirs` · `settings` ·
`setting_sources` · `cli_path` · `extra_args` · `max_buffer_size` · `stderr` ·
`user` · `include_partial_messages` · `include_hook_events` ·
`forward_subagent_text` · `continue_conversation` · `resume` · `session_id` ·
`fork_session` · `resume_session_at` · `resume_drops_turn`

**Hook events (10):** `PreToolUse` `PostToolUse` `PostToolUseFailure`
`UserPromptSubmit` `Stop` `SubagentStop` `PreCompact` `Notification`
`SubagentStart` `PermissionRequest`

**Permission modes (6):** `default` `acceptEdits` `plan` `bypassPermissions`
`dontAsk` `auto`

**Subagent definition:** `description` `prompt` `tools` `disallowedTools` `model`
`skills` `memory` `mcpServers` `initialPrompt` `maxTurns` `background` `effort`
`permissionMode`

## What we took, and why

| Taken | Reason |
|---|---|
| `hooks` (2 of 10 events) | The highest-value idea here. A `PreToolUse` hook can deny a call **with a reason the model can act on**; `PostToolUse` observes the result. That is validation, redaction and audit added by a consumer without touching the harness. We took only the two tool-call events; the other eight are tied to Claude Code's session and subagent lifecycle. |
| `max_budget_usd` | Dollars is the unit that actually matters. We kept tokens as well. |
| `fallback_model` | Cheap, real reliability. |
| `effort` | The first quality-for-cost lever after caching. |
| `betas` | Compaction is not optional for long runs, and it is beta-gated. |
| `allowed_tools` as a per-run subset | One tool pack, many runs, each narrowed — without editing the pack. This replaced an earlier `AgentProfile` type that did the same job in C++. |
| `system_prompt` append | Lets many runs share one prompt file. |

## What we left, and why

**The permission apparatus** — `permission_mode`, `disallowed_tools`,
`can_use_tool`, `permission_prompt_tool_name`, `sandbox`. This exists because
Claude Code ships Bash, Read, Edit and Glob: general, dangerous tools pointed at
a user's filesystem, where the interesting question is *which invocations* of a
tool are safe. Every tool here is consumer-declared and narrow by construction,
and safety lives in the tool — a read-only SQL tool is read-only because its DSN
says so. Copying the apparatus would import a solution to a problem this design
does not have. A `PreToolUse` hook covers the residual case.

**Built-in tools.** The single largest divergence, and deliberate. We ship none.

**`mcp_servers`.** Subprocess tools cover the same ground — an external
capability reached over a documented protocol — without a second one to
implement.

**`skills`, `setting_sources`, `settings`, `add_dirs`, `cli_path`,
`extra_args`.** Claude Code product and CLI surface, not agent-loop surface.

**Sessions — `resume`, `session_id`, `fork_session`, `continue_conversation`.**
We decided the loop is stateless: it stops, reports why, and the caller decides
whether to run again, because only the caller knows what unfinished means.
`transcript_path` covers the part that matters, which is replay and audit.

## Deferred rather than rejected

**`agents` (subagents).** A real capability and a plausible fit for fan-out work.
It is its own slice, and it interacts with budgets in ways worth designing rather
than inheriting.

**Streaming** (`include_partial_messages`). Matters for a UI; a headless run does
not need it yet.

**The other eight hook events.** `PreCompact` in particular becomes interesting
once compaction is wired.

## Two findings that changed our code

**Parallel tool results must be one message.** When the model returns several
`tool_use` blocks in one assistant message, every `tool_result` must come back in
a **single** user message. Splitting them across messages does not error — it
silently teaches the model to stop making parallel calls. `run_loop` currently
appends one message per result and needs fixing before the provider lands.

**C++ has no official Anthropic SDK.** The provider will be raw HTTP against
`/v1/messages`, which is supported and documented, but it means the request
shape, retries and error taxonomy are ours to maintain.

## When to re-read

Before adding subagents, before wiring compaction, and whenever a field here
looks like it has drifted. The SDK is the closest thing to a reference
implementation of an agent loop that Anthropic publishes; the reason to diverge
should be written down each time, in this file.
