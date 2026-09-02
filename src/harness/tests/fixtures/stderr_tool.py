#!/usr/bin/env python3
"""Writes noise to stderr and a valid result to stdout. Must still succeed."""
import json, sys
print("a warning nobody should parse", file=sys.stderr)
json.dump({"ok": True}, sys.stdout)
