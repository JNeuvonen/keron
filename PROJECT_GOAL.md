# Project goal

**One agentic tool-calling loop, reusable across unrelated domains, configured by
a file.**

Point it at a different config and it is a different agent. Nothing in this
repository should know what any particular agent is *for*.

That is the whole ambition. It is deliberately smaller than "an agent framework":
the loop, the tool protocol, the context budget, and the validation that stops a
run which cannot work. Everything above it — when to run, what to run on, what
the answer means — belongs to the consumer.

## What a consumer ships

Three things, and nothing compiled against us:

| | |
|---|---|
| A **config file** | models, role, tools, budgets |
| A **prompt library** | one file per role, in the harness home |
| **Tool scripts** | any executable, any language, on the subprocess protocol |

If a consumer has to modify this repository to do its job, the design has failed.
The fix is a more general mechanism, not a special case.

## The decision test

Before adding anything, ask:

> Does this let a new consumer do something it could not do before, **without
> teaching the harness what that consumer is for**?

A field that names a domain concept fails. A field only one consumer could ever
want fails. A mechanism that already exists in a more general form fails.

## Invariants

These are load-bearing. Breaking one is how this stops being generic.

1. **No built-in tools**, with one carve-out. Every tool that acts on the world
   is consumer-declared. This is the single largest divergence from every
   comparable system, and most of the others follow from it.

   The carve-out is **harness primitives**: things that act on the harness's own
   state, which a subprocess physically cannot reach. They are **declared in the
   config** (description and schema are the consumer's) and **implemented by the
   harness**. `load_config` fails if they are missing. `sleep` is a timer on this
   agent. `finish_task_and_quit` stops the run (`ends_loop` is still the field; `finish_task_and_quit` is
   the required tool that sets it). Spawning a subagent is the remaining case.

   The test is not "would most consumers want it" — it is **"could a consumer
   implement it as a subprocess"**. `bash` could, in five lines, so it is not
   here at all: not as a default, and not as an example. Shipping one would hand
   every agent arbitrary code execution with whatever credentials its environment
   holds, and would immediately re-earn the permission apparatus this design
   deletes.

   Nor is it shipped as an example. Some consumers want a shell and some must
   never have one, and that is a decision the harness has no standing to make.
   An example is still a nudge, and this is the one nudge that cannot be undone
   per-consumer.

   The list of primitives is enumerated in `harness_primitives()` and pinned by a
   test, so adding one is a visible diff in a single place rather than a tool
   appearing somewhere in `src/`.

2. **No vendor-specific fields.** A provider's beta header goes in that model's
   `headers`; its knobs go in `params`. There is nowhere to put a field named
   after a company, which is what keeps one from appearing.

3. **Safety is the tool's job.** The harness runs what the config names. A
   read-only SQL tool is read-only because of its DSN; a tool that can hang
   carries its own timeout. A limit guessed by the harness is worse than one
   chosen by the author of the call.

4. **Secrets never appear in a config.** A config gets logged, committed and
   diffed. Credentials are named, not written, and reach exactly the one tool
   that asked.

5. **Validate before spending.** Everything reachable is checked before the first
   token: every executable runs, every path exists, every declared variable
   resolves, every role is in the library. A run that cannot work must not
   discover that at turn forty.

6. **Unknown fields are rejected.** A misspelled field is not ignored — that
   would mean a budget the author believes is set simply is not.

7. **The loop never decides whether to run again.** It stops, reports why, and
   the caller decides. Only the caller knows what unfinished means.

## The pattern behind every removal

Six features have been taken out, and it was the same reason each time. Recording
it because the next one will look different and will not be:

| Removed | Because |
|---|---|
| `permission_mode`, hooks, `allowed_tools` | They exist to constrain tools you cannot edit. We ship none. |
| `transcript_path`, `cwd`, config-level home | The harness already owns the answer; a second way to give a different one only creates disagreement. |
| tool timeouts | Safety is the tool's job. |

Two rules fall out of that, and they resolve most arguments before they start:

- **If the harness ships no built-in tools, every mechanism for constraining
  built-in tools is dead weight.**
- **If the harness already owns the thing, the config should not be able to
  contradict it.**

## Out of scope

Prompts. Tool implementations. Orchestration — when to run, what to run on, what
to do with the result. Storage. Tenancy. Retry policy across runs. Anything that
knows what the agent is for.

This repository contains no code, path, schema, or environment variable belonging
to another project, and adding one is how it stops being reusable.

## How we would know it is actually generic

We would not, yet. **Two consumers is the bar, and there is one.** An interface
validated by a single caller is a custom loop with extra ceremony.

So the discipline stands in for the evidence until a second consumer exists:
every field justified against the decision test, every removal recorded with its
reason, and prior art read rather than guessed at ([PRIOR_ART.md](PRIOR_ART.md)).

The honest test to run when a second consumer arrives: **could it have been
written without changing this repository?** If not, the gap it hit is the next
piece of work.
