#!/usr/bin/env python3
"""Read the state the last run left behind. This is the whole resumption story."""
import json, os, pathlib, sys
json.load(sys.stdin)
path = pathlib.Path(os.environ["HARNESS_HOME"]) / "company_state.md"
if path.exists():
    json.dump("Where the last run left off:\n\n" + path.read_text(), sys.stdout)
else:
    json.dump("No prior state: this is the first run for this company.", sys.stdout)
