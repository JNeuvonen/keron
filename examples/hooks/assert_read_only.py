#!/usr/bin/env python3
"""PreToolUse: refuse anything that is not a plain SELECT.

Receives {"hook", "tool", "input"} on stdin and answers with a decision. Denying
here is cheaper and more legible than denying inside the tool, and the model is
told why, so it can rewrite the query instead of retrying the same one.
"""
import json
import sys

event = json.load(sys.stdin)
sql = event.get("input", {}).get("sql", "").strip().lower()

forbidden = ("insert", "update", "delete", "drop", "alter", "truncate", "create", "grant")
if not sql.startswith("select") or any(word in sql.split() for word in forbidden):
    json.dump({"decision": "deny",
               "reason": "this tool is read-only; only a plain SELECT is permitted"}, sys.stdout)
else:
    json.dump({"decision": "allow"}, sys.stdout)
