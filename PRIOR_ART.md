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
| `max_budget_usd` | Dollars is the unit that actually matters. We kept tokens as well. |
| `fallback_model` | Cheap, real reliability — but reshaped. See below. |

## Models are endpoints, not names

The SDK's `model` and `fallback_model` are strings, because Claude Code talks to
one provider. Following ronv2's `ModelEntry` instead, a model here carries
`base_url`, `wire_model_id`, `api_key_env`, `headers` and `params`, and the list
is ordered so the fallback chain is the array.

That is what makes "any OpenAI-compatible endpoint" true rather than aspirational:
a local server and a hosted provider are the same kind of object. It also removes
the vendor-specific top-level fields — `effort` becomes `params.reasoning_effort`
and `betas` becomes a `headers` entry — so the harness needs no field per
provider.

ronv2 keeps an inline `api_key` and an `api_key_file`; we take neither. A config
gets logged, committed and diffed, so it names the variable holding the key.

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

**`system_prompt` append.** Taken, then replaced. The SDK offers it because its
system prompt is a preset you cannot edit, so appending is the only way to add
anything — the same shape as the permission apparatus. Our prompt library is
ours, and per-run specifics already have somewhere to go. What was genuinely
missing was *dynamic* context, which a config string cannot supply, so it became
a `context` provider: a subprocess run once at start whose output joins the task
in the first user message. Not the system prompt, because that is the cached
prefix and per-run bytes there cost a cold cache every run.

**`allowed_tools`.** Taken briefly as a per-run subset, then removed. It earns
its place in Claude Code because the tool set is fixed and built in, so narrowing
is the only lever a caller has. Here the config *is* the tool set: a tool you do
not want callable simply is not declared. A second mechanism for saying the same
thing is one more place for the two to disagree.

**`hooks`.** Taken at first, then removed — for the same reason as the permission
apparatus, which is why it is worth stating as one principle rather than two
coincidences: **hooks are the mirror image of built-in tools.** They exist so you
can inject policy around a tool you cannot edit. Every tool here is written by the
consumer, so pre- and post-call logic belongs inside the tool script, where it is
cheaper, cannot drift from the tool it guards, and needs no second subprocess
protocol with its own timeout, ordering and failure semantics.

What a hook genuinely offers over a tool call is worth recording, because a tool
call is *not* a substitute and someone will propose one. A hook is **not
optional** — the model cannot forget it; it runs **before** the action and can
stop it, where a "check this is safe" tool can only advise and be ignored; it is
**invisible** to the model, so injected text cannot argue it away; and it costs
**no turn and no tokens**, where an audit-log tool call is a full round trip that
tells the model nothing. If we ever ship a tool the consumer cannot edit, that
reasoning returns and hooks return with it. Until then the only thing lost is a
backstop against a badly written tool, and the tools are our own reviewed code.

**`mcp_servers`.** Subprocess tools cover the same ground — an external
capability reached over a documented protocol — without a second one to
implement.

**`skills`, `setting_sources`, `settings`, `add_dirs`, `cli_path`,
`extra_args`.** Claude Code product and CLI surface, not agent-loop surface.

**Sessions — `resume`, `session_id`, `fork_session`, `continue_conversation`.**
We decided the loop is stateless: it stops, reports why, and the caller decides
whether to run again, because only the caller knows what unfinished means.
Runs are written under the harness home, which covers the part that matters —
replay and audit — without a config field that could scatter them.

## Deferred rather than rejected

**`agents` (subagents).** A real capability and a plausible fit for fan-out work.
It is its own slice, and it interacts with budgets in ways worth designing rather
than inheriting.

**Streaming** (`include_partial_messages`). Matters for a UI; a headless run does
not need it yet.

**Hook events.** `PreCompact` would become interesting only if hooks ever return.

## Two findings that changed our code

**Parallel tool results must be one message.** When the model returns several
`tool_use` blocks in one assistant message, every `tool_result` must come back in
a **single** user message. Splitting them across messages does not error — it
silently teaches the model to stop making parallel calls. `run_loop` currently
appends one message per result and needs fixing before the provider lands.

**Compaction count.** The SDK (and our first SPEC draft) used the provider's
`prompt_tokens`. We count the request ourselves with an in-process tokenizer.
A second opinion from the endpoint can disagree, but it cannot decide whether
we send: a local count is the only way to prune before a call that would fail,
and it is the same for every endpoint in the fallback list.

**C++ has no official Anthropic SDK.** The provider will be raw HTTP against
`/v1/messages`, which is supported and documented, but it means the request
shape, retries and error taxonomy are ours to maintain.

## When to re-read

Before adding subagents, and whenever a field here looks like it has drifted.
The SDK is the closest thing to a reference implementation of an agent loop that
Anthropic publishes; the reason to diverge should be written down each time, in
this file.
