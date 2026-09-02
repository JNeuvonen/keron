#!/usr/bin/env python3
"""PostToolUse: append every tool call to an audit trail.

Receives {"hook", "tool", "input", "result"} on stdin. Its own output is ignored;
what matters is the side effect. A regulated consumer needs a record of what a
machine did on its behalf, and gets it without the harness knowing why.
"""
import json
import sys

event = json.load(sys.stdin)
with open("/tmp/harness_audit.jsonl", "a", encoding="utf-8") as log:
    log.write(json.dumps({"tool": event.get("tool"),
                          "input": event.get("input"),
                          "ok": event.get("result", {}).get("ok")}) + "\n")
json.dump({}, sys.stdout)
