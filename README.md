# Keron

[![CI](https://github.com/JNeuvonen/keron/actions/workflows/ci.yml/badge.svg)](https://github.com/JNeuvonen/keron/actions/workflows/ci.yml)
[![License: Apache-2.0](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](LICENSE)

**A declarative C++23 agent harness.**

One tool-calling loop, reusable across unrelated business workflows, configured by a single JSON file. Point `harness` at a different spec and it is a different agent — model endpoint, prompt role, tools, budgets, compaction, and dynamic context are all declared up front and validated before a single token is spent.

---

## Why Keron for Open-Weight Models & Business Workflows

Most agent frameworks are built around coding-assistant assumptions: a fixed frontier provider, built-in `bash`/`edit` tools, and a heavy permission/hook/sandbox layer to keep those dangerous tools in check. Production business workflows have the opposite shape — narrow, auditable actions (querying a read-only replica, fetching an invoice, posting a draft entry, routing a ticket) run repeatedly across tenants under strict cost and latency bounds.

Keron is built specifically for that reality, and is especially well suited for **running open-weight models (Qwen, DeepSeek, Llama, Mistral, etc.) via vLLM, SGLang, llama.cpp, Ollama, Together, Fireworks, or DeepInfra**:

- **Models are endpoints, not vendor names.** Keron speaks the OpenAI chat-completions wire format natively. Switching a workflow between a frontier API, a hosted open-weight provider, and a self-hosted vLLM box is a 5-line edit to the `model` block in JSON — zero code changes, zero SDK swaps, identical prompts, tools, and transcripts.
- **Zero built-in tools (least privilege by construction).** Keron ships no shell, filesystem, or web tools. Every capability is a narrow subprocess script you own, and safety lives in the tool itself (e.g., a read-only database DSN). Secrets are named by environment variable, never written into configs, and forwarded only to the specific tool that declares them.
- **Guardrails that make open-weight models safe in production.** Open-weight models are cheaper and privately hostable, but more sensitive to context bloat and repetitive tool-call loops. Keron enforces hard `tokens`, `usd`, `wall_clock_seconds`, and `max_turns` budgets, detects stuck repeat-call loops (stopping cleanly after 6 identical turns), and runs **in-process `cl100k` tokenization + automatic context compaction** without relying on provider-specific compaction APIs.
- **Validate before spending.** `harness --check <spec.json>` (and every normal run) verifies every executable, path argument, required environment variable, prompt file, JSON schema, and budget before the first provider call. Unknown config fields are rejected so typos never silently disable a budget.
- **Built for schedulers and multi-tenant backends.** Single native C++23 binary with zero runtime framework dependencies, declarative subagents (recursively validated before the root spends a token), exclusive `agent_id` home locks, `flock`-safe append-only usage ledgers, multimodal image tool outputs (receipts, PDFs, screenshots), graceful `SIGTERM`/`SIGINT` shutdown, structured exit codes (`0`–`4`), and a single-line JSON outcome on `stdout`.

### Reusable business flows on one binary

Because nothing in Keron knows what an agent is *for*, the same compiled binary runs unrelated workflows simply by swapping the JSON spec and prompt library:

- **Accounting & reconciliation** — read-only ledger SQL + document fetch + draft journal entry tool
- **Invoice & document extraction** — PDF/image rendering tool + vision-capable open-weight model + structured JSON output
- **Support & ops triage** — ticket lookup + knowledge-base search + routing/escalation tool
- **Compliance & audit checks** — policy prompt + evidence-fetching tools + deterministic pass/flag handoff

---

## Quickstart

### 1. Build & Test

**Requirements:** Linux, C++23 compiler (GCC 13+ or Clang 17+), CMake ≥ 3.24, Ninja, and Python 3 (for tests and example tools). C++ dependencies (`nlohmann/json`, `cpp-httplib`, and `cl100k_base.tiktoken`) are fetched automatically at configure time — no external package manager required.

```bash
./scripts/build.sh
```

Or manually:

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

### 2. Validate a Spec (Zero Tokens Spent)

`--check` runs the full pre-flight validator (executables, paths, env vars, prompt files, tool schemas, budgets) without calling any model:

```bash
HARNESS_HOME="$PWD/examples/harness_home" \
ANTHROPIC_API_KEY="placeholder" \
TENANT_DSN="postgresql://placeholder" \
./build/harness --check EXAMPLE_SPEC.json
```

### 3. Run an Agent

The task is passed as a CLI argument or on `stdin`, keeping your JSON spec static and version-controlled:

```bash
./build/harness invoice_triage.json "Classify and verify invoice INV-2026-0419."

# Or via stdin (avoids shell-quoting headaches for large payloads / schedulers):
cat payload.txt | ./build/harness invoice_triage.json
```

---

## Examples

### Example 1: Running a Business Workflow on an Open-Weight Model

Point Keron at any OpenAI-compatible server — here, a self-hosted **vLLM** instance serving Qwen (to switch to Together, Fireworks, DeepInfra, or a frontier API, only the `model` block changes):

```json
{
  "model": {
    "id": "qwen3-32b-local",
    "base_url": "http://127.0.0.1:8000/v1",
    "wire_model_id": "Qwen/Qwen3-32B",
    "api_key_env": "VLLM_API_KEY",
    "params": { "temperature": 0.1 },
    "context_tokens": 32768
  },
  "agent_role": "invoice_reviewer",
  "executables": {
    "python": { "path": "/usr/bin/python3", "check": ["-c", "pass"] }
  },
  "compaction": {
    "trigger_tokens": 24000,
    "target_compaction_rate": 0.5,
    "compactor_role": "compactor",
    "tool_output_max_chars": 2000,
    "protect_recent_messages": 6
  },
  "budget": {
    "tokens": 80000,
    "wall_clock_seconds": 120,
    "max_turns": 15,
    "sleep_seconds": 0
  },
  "tools": [
    {
      "name": "lookup_po",
      "description": "Look up a purchase order by number in the ERP replica.",
      "input_schema": {
        "type": "object",
        "properties": { "po_number": { "type": "string" } },
        "required": ["po_number"],
        "additionalProperties": false
      },
      "strict": true,
      "env": ["ERP_READONLY_DSN"],
      "exec": ["python", "${HARNESS_HOME}/tools/lookup_po.py"]
    },
    {
      "name": "sleep",
      "description": "Pause for N seconds while waiting on background work.",
      "input_schema": {
        "type": "object",
        "properties": { "seconds": { "type": "number", "minimum": 0 } },
        "required": ["seconds"]
      }
    },
    {
      "name": "finish_task_and_quit",
      "description": "Return the final review decision.",
      "input_schema": {
        "type": "object",
        "properties": {
          "status": { "type": "string", "enum": ["approved", "needs_human"] },
          "reason": { "type": "string" }
        },
        "required": ["status", "reason"],
        "additionalProperties": false
      },
      "ends_loop": true
    }
  ]
}
```

**Swapping to a hosted open-weight provider** (e.g. Together / Fireworks) requires touching nothing outside `model`:

```json
"model": {
  "id": "qwen3-235b-together",
  "base_url": "https://api.together.xyz/v1",
  "wire_model_id": "Qwen/Qwen3-235B-A22B-Instruct",
  "api_key_env": "TOGETHER_API_KEY",
  "context_tokens": 131072,
  "input_price_per_mtok": 0.20,
  "output_price_per_mtok": 0.60
}
```

### Example 2: Writing a Tool (Any Language)

Tools are ordinary executables — Python, Go, Rust, Node, shell, or a compiled binary. The subprocess protocol is minimal:

- **Input:** tool arguments as JSON on `stdin`
- **Output:** one JSON value on `stdout`, exit `0` (logs/diagnostics go to `stderr`)
- **Secrets:** only env vars explicitly listed in the tool's `"env"` array are passed through

```python
#!/usr/bin/env python3
"""Read-only PO lookup. Safety lives here: ERP_READONLY_DSN uses a read-only role."""
import json
import os
import sys

args = json.load(sys.stdin)
dsn = os.environ["ERP_READONLY_DSN"]  # only visible to tools that declared it

# Query your ERP / database here...
result = {"po_number": args["po_number"], "amount_eur": 1420.00, "vendor": "Acme Oy"}
json.dump(result, sys.stdout)
```

For a complete runnable workspace (prompts, dynamic `context` provider, and tools), see [EXAMPLE_SPEC.json](EXAMPLE_SPEC.json) and [examples/harness_home/](examples/harness_home/).

### Example 3: Calling Keron from a Scheduler or Backend

Keron never decides whether to retry or reschedule — it stops, reports why, and hands control back to your application:

- `stdout` emits **exactly one line of JSON** (the structured outcome + `result` from the `ends_loop` tool)
- `stderr` emits a human-readable summary

```python
import json
import os
import subprocess

env = {
    **os.environ,
    "HARNESS_HOME": "/opt/workflows/invoicing",
    "VLLM_API_KEY": "local-token",
    "ERP_READONLY_DSN": tenant_readonly_dsn,
}

proc = subprocess.run(
    ["/opt/keron/build/harness", "/opt/workflows/invoicing/spec.json"],
    input="Verify invoice INV-2026-0419 against PO-8821.",
    text=True,
    capture_output=True,
    env=env,
)

outcome = json.loads(proc.stdout)
if proc.returncode == 0:
    decision = outcome["result"]  # {"status": "approved", "reason": "..."}
elif proc.returncode == 1:
    # Unfinished (budget/turns/repeat/SIGTERM) — safe to requeue
    requeue(outcome["stop_reason"])
elif proc.returncode == 4:
    # Busy — another run holds this agent_id's home lock
    retry_later()
else:
    # 2 = config/usage error, 3 = provider/runtime failure
    alert_ops(proc.returncode, proc.stderr)
```

---

## Exit Codes

| Code | Meaning | Caller action |
|---|---|---|
| `0` | **Finished** — agent called its `ends_loop` tool | Consume `result` from stdout JSON |
| `1` | **Unfinished** — hit a budget/turn/wall-clock cap, repeat guard, or `SIGTERM`/`SIGINT` | Safe to resume or reschedule |
| `2` | **Usage** — invalid CLI invocation or spec failed pre-flight validation | Fix config/environment before retrying |
| `3` | **Failed** — provider error, unreadable context, or I/O failure | Investigate; will not self-heal |
| `4` | **Busy** — another run of this `agent_id` already holds its home lock | Retry later |

---

## Documentation

- **[SPEC.md](SPEC.md)** — Complete specification: every config field, `${HARNESS_HOME}` layout, dynamic `context` providers, compaction & pruning, persistent `agent_id` homes, inbox & background calls, multimodal tool outputs, subprocess protocol, and usage ledger.
- **[PROJECT_GOAL.md](PROJECT_GOAL.md)** — Load-bearing design invariants, the decision test for new features, and why features (hooks, permission modes, built-in tools) were deliberately left out.
- **[PRIOR_ART.md](PRIOR_ART.md)** — Engineering comparison with the Claude Agent SDK and why Keron diverges.
- **[EXAMPLE_SPEC.json](EXAMPLE_SPEC.json)** & **[examples/harness_home/](examples/harness_home/)** — Reference spec, role prompts, context scripts, and tools (loaded and verified by the test suite).

---

## License

Apache-2.0 — see [LICENSE](LICENSE).
