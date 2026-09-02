#!/usr/bin/env python3
"""Run a shell command. Copy this into a consumer that wants one.

It is an example rather than a built-in on purpose. A bash tool is arbitrary code
execution with whatever environment the harness handed the child, so an agent
holding a database credential can print it. Which consumers want that is not a
question the harness can answer, and a tool that is dangerous unless you remember
to disable it is the wrong default.

Declaring it is one line; the harness knowing about it is permanent.
"""
import json
import subprocess
import sys

arguments = json.load(sys.stdin)
command = arguments.get("command", "")
if not command:
    print("no command given", file=sys.stderr)
    sys.exit(1)

# The timeout belongs here, in the tool, not in the harness: this is the call
# that knows what it is waiting for.
finished = subprocess.run(command, shell=True, capture_output=True, text=True, timeout=120)
json.dump({"exit_code": finished.returncode,
           "stdout": finished.stdout,
           "stderr": finished.stderr}, sys.stdout)
