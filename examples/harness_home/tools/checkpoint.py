#!/usr/bin/env python3
"""Write the company state, then let the harness end the run.

Declared with ends_loop, so the harness runs this and stops. Pairing the
checkpoint with the exit is what makes it reliable: the model cannot finish
without having written state, because finishing *is* writing state.
"""
import json, os, pathlib, sys
args = json.load(sys.stdin)
state = args.get("state", "").strip()
if not state:
    print("state is required", file=sys.stderr); sys.exit(1)
path = pathlib.Path(os.environ["HARNESS_HOME"]) / "company_state.md"
path.write_text(state + "\n")
json.dump({"written": str(path), "bytes": len(state)}, sys.stdout)
