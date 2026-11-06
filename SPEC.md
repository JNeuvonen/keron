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

Paths are absolute. `${HARNESS_HOME}` expands to this run's home, so a file inside
it does not need a machine-specific prefix. A relative path is rejected.

| Field | Type | Required | Status | Notes |
|---|---|---|---|---|
| `model` | object | yes | live | The one endpoint every call goes to. See below. |
| `agent_role` | string | yes | live | A role held by the home's prompt library. |
| `agent_id` | string | no | live | Makes this a persistent agent with a home of its own. See below. |
| `context` | object | no | parsed | Fetches dynamic context at run start. See below. |
| `compaction` | object | no | live | When and how to prune. See below. |
| `executables` | object | when a tool runs something | live | Named programs. See below. |
| `env` | object | no | live | Values handed to tools that ask for them. See below. |
| `budget.tokens` | int | yes | parsed | Checked before the call that would spend them. |
| `budget.usd` | number | no | parsed | The unit that actually matters; needs a price table to enforce. |
| `budget.sleep_seconds` | number | no | live | Total seconds `sleep` may wait in one run, across all calls. Omit for no cap. 0 keeps the required tool but makes every wait fail at once, so a run serving someone waiting cannot sit idle. |
| `budget.sleep_call_seconds` | number | no | live | The longest one `sleep` call may ask for. Omit for no cap. A longer call fails at once with the reason. |
| `budget.wall_clock_seconds` | int | no | live | Omit or 0 for no cap. A run waiting costs nothing; turns, tokens and usd bound what it spends. |
| `budget.max_turns` | int | no | live | Omit or 0 for no cap — then a tool must set `ends_loop`. Also accepted top-level as `max_turns`. |
| `tools[]` | array | yes | live | At least one. |
| `logging` | bool | no | live | Write `transcript.jsonl` under `runs/`. Default `true`. `false` skips creating the run directory. |
| `background_after_seconds` | number | no | live | When an inbox message arrives, a call running at least this long is answered as running in the background so the message gets a turn. Omit to always wait. See **Background calls** under `agent_id`. |

**Status** — `live` means the loader uses it today and the loop consumes it;
`parsed` means it is validated and available on `Config` but nothing consumes it
yet.

## Exit codes

A scheduler has to tell "come back later" from "someone needs to look at this",
and those are different actions on a leased tenant.

| | |
|---|---|
| `0` | Finished — the agent called its terminating tool. |
| `1` | Unfinished — a limit stopped it (turns, wall clock, dollars, context), or it was terminated. The work is resumable. |
| `2` | Usage — the config or the invocation is wrong. |
| `3` | Failed — a provider error, an unreadable context, a broken log. It will not resolve on its own. |
| `4` | Busy — another run of this `agent_id` holds its home. Nothing ran. |

Stopping without calling the terminating tool counts as **unfinished**, not
finished: the model answered but never said it was done.

**A model that sends the same tool calls six turns in a row stops as `repeating`**,
exit code `1`. It is stuck, every repeat costs a turn, and a later run starting from a
fresh context usually frees it.

**SIGTERM or SIGINT stops a run as `terminated`**, exit code `1`, with the end
in the journal like any other stop. The run halts at its next step, and running
tools are killed. A step still on a provider call after 20 seconds is
abandoned: the outcome reports the turns and spend as of its last finished
step, and the process exits without waiting for that call to return. A call
abandoned this way may still be billed and is missing from the usage ledger.

**stdout carries exactly one line, the outcome, as JSON.** It is what a caller
parses; stderr is a human-readable summary and is never meant to be parsed.

```json
{"stop_reason":"ends_loop","exit_code":0,"turns":7,"spent_usd":0.0412,
 "run_dir":"/…/runs/1791799522920","result":{"handoff":"…"}}
```

`result` is what the ending tool returned: a signal tool's arguments as JSON, or
an executing tool's stdout. It is `null` unless the run finished. `run_dir` is
`null` when nothing was written.

## The harness home

Everything the harness owns on disk lives in one directory:

```
~/.harness/
├── prompts_library/     every prompt a run or a subagent may name
├── runs/{role}/{id}/
│   └── transcript.jsonl   append-only: header, then each message and turn
├── usage/{YYYY-MM-DD}.jsonl   every provider call, by UTC day; see the usage ledger
└── agent_homes/{agent_id}/   one per persistent agent; see `agent_id`
    ├── journal.jsonl
    ├── inbox/{tmp,new,cur}/   messages for the agent; see `agent_id`
    ├── runs/{id}/transcript.jsonl
    └── …                  whatever the agent keeps
```

**Tools run with the home as their working directory**, or with the agent's
home when the config has an `agent_id`. One home per customer is
the intended shape, so whatever a tool writes relatively lands inside that
customer's directory rather than wherever the scheduler happened to start the
harness. There is no config field for it, for the same reason there is none for
the home itself.

It comes from `HARNESS_HOME`, else `~/.harness`. **Never from the
config** — a config gets committed and shared, and a home is a property of the
machine it runs on, not of the run. Setting `home` in a config is rejected as an
unknown field.

Runs are written to `runs/` under the home. There is no field for redirecting
them — a config that could scatter the audit trail is a config that will.
`logging` (default true) only turns writing off; it does not choose a path.

Each agent owns `{role}/{id}/transcript.jsonl` when logging is on. The first line
is a header with the tool schemas and model ids — the unchanging envelope of
every request.
Everything after that is new: a message as it enters the conversation, a turn
outcome, or a stop. Every record carries `ts`, Unix milliseconds UTC+0, taken
when the event is recorded — not when it hits disk. What the model saw on turn N
is the header's tools plus every message above that turn. Reasoning is stored on
the assistant message and omitted from the next request, the same way the
provider already treats it.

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

### `agent_id`

```json
"agent_id": "btc-researcher"
```

A run without one leaves nothing behind but its transcript. With one, the config
is a **persistent agent**: something woken again and again, which has to know
what it did last time.

The harness gives it a place, not a memory. What is worth keeping is the
consumer's knowledge, so the harness provides only what a tool cannot:

- **A home**, `agent_homes/{agent_id}/`, created on the first run. Tools and the
  context provider start there and receive `HARNESS_AGENT_DIR`. What the agent
  writes there through its own tools is still there next time.
- **Its runs**, under the home at `runs/{id}/transcript.jsonl`, so an agent can
  read what it did before with the same tools it reads anything else.
- **A journal**, `journal.jsonl`: a `start` line before the run begins and an
  `end` line on every way it can stop — finished, a limit, a provider error, an
  unreadable context. The end line is the outcome above. Both are written and
  synced outside the transcript's writer, so **a `start` with no `end` is a run
  that was killed**. A tool could not write this: it never learns that the run
  hit a limit or died.
- **An inbox**, `inbox/`, a maildir anyone may leave a message in. A sender
  writes `tmp/{id}.json`, then renames it into `new/`, so the harness never sees
  half a message. A message is `{"from": "…", "body": "…", "sent_at": "…"}`;
  ids should sort by time, since messages are delivered in name order. Before
  each turn, waiting messages are added to the conversation as one user message,
  each attributed to its sender. A `sleep` in progress ends early when one
  arrives, and says so. A message moves to `cur/` once a turn has answered it,
  so one that reached a run which then failed is delivered again by the next.
  Bodies over 32,000 characters are cut, with a note. Sending is the consumer's:
  a tool that writes the file is all it takes. So is waking an agent that is not
  running, since no harness process exists to notice.
- **Background calls.** With `background_after_seconds` set, a message never
  waits behind a slow tool. When one arrives and a call has run at least that
  long, the call is answered `{"running_in_background": true, "call_id": "…"}`
  and the model gets its turn. The tool keeps running; once the current group of
  calls is answered, its result is added as a user message naming the tool and
  its `call_id`. A `sleep` ends early when such a result arrives. An ending call
  waits for calls still in the background, and a result that arrives after it
  is shown to the model, which decides again. Ending calls and `sleep` are never
  backgrounded.
- **One run at a time.** The home is locked for the length of the run. A second
  run of the same `agent_id`, from any process, stops before doing anything with
  `agent_busy` and exit code `4`.
- **The environment section says all of this**, so the model knows it has a home
  even when its role prompt forgot to mention one.

A subagent cannot declare `agent_id`: it lives inside its parent's run.

The id names a directory, so it is 1–64 characters of `[A-Za-z0-9_-]`. It is a
config field, unlike the home: the config *is* the agent, and two configs naming
the same id are the same agent.

### `context`

```json
"context": {
  "exec": ["python", "${HARNESS_HOME}/context/chart_of_accounts.py"],
  "env": ["CLIENT_ID", "PERIOD"],
  "max_tokens": 30000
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

`max_tokens` (optional) bounds the context in the harness tokenizer's units
(cl100k, the same count compaction uses). The provider receives it on stdin as
`{"max_tokens": N}`, because only the provider knows what is safe to leave out. A
context over it stops the run as `context_unavailable` and says by how much: cutting
the tail off would silently drop whatever happened to come last. It must be smaller
than every model's `context_tokens`. Other tokenizers count somewhat differently,
so a provider counting its own way should aim a few percent under.

### `compaction`

```json
"compaction": {
  "trigger_tokens": 100000,
  "tool_output_max_chars": 2000,
  "protect_recent_messages": 8,
  "protect_leading_messages": 4,
  "target_compaction_rate": 0.5,
  "compactor_role": "compactor"
}
```

**When a request reaches `trigger_tokens`, compaction summarizes the oldest work.**
The trigger is a token count, not a share of the window: a window of a million
tokens says nothing about how much context a turn should carry, and every token on
the request is paid for and waited on, every turn. Unset, it is half the window. It
must be below `context_tokens`.

Summarizing rather than truncating is the difference between compression and retention: truncation cuts by position, so
a query returning two hundred rows keeps the first fifty regardless of which one
mattered. The model has already read those results and acted on them — it knows
which facts survived contact. A summary keeps what was *learned*, not what was
received.

`target_compaction_rate` is the share of the transcript one compaction folds into
a summary. A rate rather than a target utilization: it does not depend on window
size, and it bounds the scope of a single compaction, so one expensive call buys
predictable room instead of leaving the run oscillating at the trigger.

What survives, and why:

| | |
|---|---|
| System prompt | Untouched. It is the cached prefix. |
| The task | Verbatim, always. A summary can reconstruct what was *done*; nothing reconstructs what was *asked*. |
| User messages in the folded span | Verbatim, for the same reason. |
| Assistant turns and tool results | Replaced by one summary. |
| The recent tail | Untouched — the working state the agent is mid-way through using. |

Cuts land on **turn boundaries**. An assistant message and the tool results
answering it are one unit: orphan a `tool_call_id` and the provider rejects the
request outright.

The summary is marked, so a later compaction folds an earlier one in rather than
stacking them, and it is re-injected with provenance — telling the model another
model produced it — so it is not read as an instruction.

The summary is written by the run's own model. `compactor_role` names the
instruction it is given, a role in the prompt library; without one the harness
uses a generic instruction that asks for the facts, numbers, identifiers,
decisions, work in progress, open questions and next step. A consumer knows better
what is worth keeping, and says so with its own role.

While the request is still over the trigger, another pass folds the newest summary
and more of the work into one summary, up to three passes. A span holding nothing
but the last summary is not summarized again.

A summary must halve the new material it folds, or it is refused as the material
repeated back. An earlier summary in the span is carried forward whole, so it does
not count against that: halving the span including it would refuse every pass once
the checkpoint reached half the span.

Truncation is the fallback, for what summarizing could not reach or when the
summary call failed: the oldest tool results are cut down to
`tool_output_max_chars`. Tool output dominates a long run — two hundred query
results dwarf any prompt — so cutting them buys the most room for the least loss,
and the most recent messages are left intact because the model needs its working
state more than the twentieth result from an hour ago.

Both ends are protected. The tail because the model needs its immediate working
state; the opening because the first tool results usually establish the working
set, and dropping them makes the agent fetch it all again — costing more than the
prune saved. The original task is never at risk regardless: it is a user message,
and only tool results are ever cut.

Truncation is marked in the text, so the model can tell a cut result from a short
one, and it happens once per message.

Pruning is deterministic and costs no tokens, which matters precisely when a run
is near its limit. If there is nothing left to cut and the prompt is already past
the window, the run stops as `context_exhausted` rather than sending a request that
can only fail.

The token count is the harness's: it tokenizes the request it is about to send
(message contents, tool calls, tool schemas) with an in-process cl100k BPE, then
scales it by the provider's own count. After each turn the harness compares the
`prompt_tokens` the provider reported with its count of that request, and uses the
ratio from then on, so the trigger is in the model's tokens: the ones that are
paid for. A ratio outside 0.5–2 is a provider that does not report usage, not a
different tokenizer, and is ignored.

### `retry`

```json
"retry": { "attempts": 3, "base_delay_ms": 500, "max_delay_ms": 30000 }
```

Endpoints fail transiently all the time; without this a single 429 ends a run
that has already spent the tokens which got it there.

**A failed call ends the step, not the run.** The provider makes one pass over
the chain and returns. Nothing about the transcript changed, so the next step
retries exactly that state, after a delay that grows with each consecutive
failure. The harness never blocks on a retry: a sleeping call would hold a pool
worker, freeze the agent's subtree, and be invisible to the run's wall-clock
budget — which is checked between steps and now covers the waiting for free.

`attempts` is how many consecutive failures a run tolerates before stopping. It
stops loudly: the reason names the status, the endpoint and the attempts, because
that string is what the CLI prints and what a scheduler reads.

Retried: a request that never completed, 408, 409, 429, and 5xx. Not retried: 400
(our request is malformed), 401 and 403 (the key is wrong), 404 (the model id is
wrong). Another pass over those fails identically, only slower.

Backoff is exponential and **jittered**, so concurrent agents do not come back at
the same instant and collide on the same limit again.
A `Retry-After` header wins over our guess.

A failed call never counts as a turn against `max_turns`, and every retry is
written to the run log, so a run that took three minutes is explicable
afterwards.

### The usage ledger

Every provider call any run makes is appended to `usage/{UTC day}.jsonl` under
the home: root turns, subagent turns, compaction summaries and failed calls. The
line is written and fsynced as soon as the response arrives, before the run does
anything with it, so a run killed at any point has already recorded what it
spent. Logging being off does not turn it off.

```json
{"purpose":"turn","status":"ok","model_id":"minimax-m3","wire_model_id":"MiniMaxAI/MiniMax-M3",
 "priced":true,"input_tokens":18065,"cached_input_tokens":17664,"output_tokens":104,
 "cost_usd":0.0012,"first_token_ms":640,"duration_ms":1850,"role":"researcher","caller_run_dir":"…/runs/1791800998034",
 "ts":1791801000123,"agent_id":"swap-1m-researcher","run_dir":"…/runs/1791800998034",
 "pid":41233,"seq":3}
```

`purpose` is `turn` or `summarize`. `first_token_ms` is the wait until the model
produced its first token, reasoning or tool call included, and `duration_ms` the
whole call; the first is queueing and prompt processing, the rest generation, which
is how a slow provider is told apart from a long answer. Requests are streamed for
this alone, and folded back into one response before anything reads them; a
provider that does not stream leaves `first_token_ms` out. A failed call has `status: "error"`,
`http_status` and `error`, and zero tokens and cost: a refused request is not
billed, and what a timed-out one cost is unknown. `run_dir` is the root run's;
`caller_run_dir` is the agent that made the call, a subagent's own directory for
its calls. `(run_dir, pid, seq)` is unique, so a reader that ingests a line twice
can tell.

Many processes share one home, and so one file. Each line is written under an
exclusive `flock` on the file, so lines never interleave whatever their length.
A writer killed mid-line leaves a fragment; the next writer starts on a fresh
line, so the fragment is the only casualty. A reader takes complete lines only.
A line the harness cannot write stops the run with `usage_ledger_failed`: spend
nobody can see is spend no budget can hold.

### `model`

One endpoint speaking the **OpenAI chat-completions** wire format. Anything that
speaks it works: a hosted provider, a compatibility endpoint, or a local server.

```json
"model": {
  "id": "opus",
  "base_url": "https://api.anthropic.com/v1",
  "wire_model_id": "claude-opus-5",
  "api_key_env": "ANTHROPIC_API_KEY",
  "headers": { "anthropic-beta": "compact-2026-01-12" },
  "params": { "reasoning_effort": "high" }
}
```

**Every call goes to it**: each turn and each compaction summary. A subagent calls
the model its own spec names. There is no fallback: a run that quietly moved to
another endpoint would change its price, its behavior and the provider seeing its
data without anyone noticing. A failing endpoint is retried as above and then stops
the run, loudly.

A model is not a name — it is a URL, a credential, and whatever that endpoint
calls the model. `id` is ours and is what a transcript records; `wire_model_id`
is what goes on the wire.

`headers` is merged into every request to that endpoint and `params` into the
request body. That is where anything provider-specific goes — a beta header,
`reasoning_effort`, `temperature` — so the harness needs no field per vendor and
no top-level `effort` or `betas`.

`context_tokens` is the model's window: compaction's trigger must sit below it, and a
request still past it with nothing left to cut stops the run as `context_exhausted`.

`input_price_per_mtok`, `output_price_per_mtok` and the optional
`cached_input_price_per_mtok` are dollars per million tokens. A prompt-cache hit
(`usage.prompt_tokens_details.cached_tokens`) is charged at the cached price, the
rest of the input at the input price; without a cached price a hit is charged as
a miss. Prices are required only when `budget.usd` is set.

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

**Any argument containing a `/` or `${HARNESS_HOME}` is a path** — it must be
absolute after expansion, and required to exist. `${HARNESS_HOME}` is this run's
home. Unknown `${…}` interpolations are rejected. Everything else passes through
untouched, so flags and literals are safe. A bare `foo.py` is *not* treated as a
path.

```json
"exec": ["python", "${HARNESS_HOME}/tools/postgres_query.py"]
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
| `agent` | string | no | Path to another spec. A call starts that agent instead of a subprocess. The file name may hold one `{argument}` to pick the spec per call. See **Subagents**. |
| `returns_images` | bool | no | The tool answers `{"content": ..., "images": [absolute paths]}`. See **Pictures** below. |

**`ends_loop` is independent of having something to run.** A bare `finish_task_and_quit`
ends the run without executing anything; a `submit_filing` could run and then end.
A tool with no `exec` and no `ends_loop` is inert — almost always a forgotten
script path — and is rejected, except `sleep`, which the harness implements as a
timer.

**`sleep` and `finish_task_and_quit` are required.** `load_config` fails if either name is
missing. The consumer writes their descriptions (what the model reads); the
harness implements them. `sleep` has no `exec` and must not set `ends_loop`.
`finish_task_and_quit` sets `ends_loop` and has no `exec`. Other tools may also set
`ends_loop`.

**When `max_turns` is omitted the model decides when to stop**, so at least one
tool it is allowed to call must set `ends_loop`. A required `finish_task_and_quit` always
satisfies that.

### Pictures

A tool that sets `returns_images` answers `{"content": <any JSON>, "images":
["/abs/chart.png", ...]}`. `content` becomes the tool result; each image must be
an absolute path to an existing png, jpeg, webp or gif, or the call fails and the
model is told which path.

Providers accept pictures only in user messages, and a user message between two
tool results breaks the conversation. So the pictures of a whole tool group are
held until every call in it is answered, then sent as one user message naming
the calls they came from.

The transcript keeps paths; the bytes are read and base64-encoded only when a
request is built, so a picture deleted since is sent as a note saying so. Each
picture counts as 1,024 tokens toward compaction, roughly what providers resize
one to.

### Subagents

```json
{ "name": "read_document", "description": "Hand one document to a reader agent.",
  "input_schema": { "type": "object", "properties": { "document_id": { "type": "string" } } },
  "agent": "${HARNESS_HOME}/agents/document_reader.json" }
```

A subagent is a tool call. The model starts one the way it runs anything else,
and the call is answered when the child stops.

**The child is its own spec** — its own role, model, tools, credentials and
budget. It inherits nothing from the parent: a reader that could post entries
because its caller could is how a misread reaches the books.

- **The call's arguments are the child's task**, as JSON. The child's role prompt
  says how to read them.
- **Its answer is what it passed to the tool that ended it** — the arguments of a
  signal tool, or the stdout of one that runs. The consumer's schema on that tool
  is the shape the parent gets back.
- **A child that stops any other way fails the call**, with its stop reason, so the
  parent's model can react rather than wait.
- **Its spend is the parent's.** Added on completion, so a parent's dollar ceiling
  covers everything it started. The child's own budget bounds it in between.
- **Its transcript is under the parent's run**, at
  `subagents/{tool}-{tool_call_id}/transcript.jsonl`.
- Several calls in one reply run as concurrent children.

**A call can pick its child.** When the spec's file name holds one `{argument}`,
the call's value for that argument names the file:

```json
{ "name": "ask_repo", "description": "Ask the agent that knows one repository.",
  "input_schema": { "type": "object", "properties": { "repo": { "type": "string" },
                    "question": { "type": "string" } }, "required": ["repo", "question"] },
  "agent": "${HARNESS_HOME}/agents/repos/{repo}.json" }
```

- The argument must be a required string property of the tool's schema.
- Every file the pattern matches is a choice, loaded and validated at start like
  any child. A pattern matching nothing is rejected: the tool could never work.
- A call whose value is not one of those choices fails, naming the ones that
  exist. Values are file names, never paths, so a model cannot reach outside
  the directory.
- The consumer decides what the choices are by writing the files before the run.
  Each carries its own credentials, so which child a call may start is settled by
  what is on disk, not by what the model asks for.

Every child spec is loaded and validated with the root, recursively, before the
first token. A spec that starts itself, directly or through another, is rejected.
An agent tool cannot also have `exec`, `env` (the child's spec names its own) or
`ends_loop` (ending the parent would discard the child's answer).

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
- **A parallel group is answered as a whole.** When a reply asks for several
  tools at once they run concurrently, but the next request waits for the last
  of them: one unanswered `tool_call_id` makes providers reject the entire
  conversation, not the missing part.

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
settings discovery, sessions and resume. Streaming is deferred rather than
rejected.
