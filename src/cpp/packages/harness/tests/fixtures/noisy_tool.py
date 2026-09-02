#!/usr/bin/env python3
"""A stray print to stdout. Must fail loudly rather than be salvaged."""
import json, sys
print("debug: about to work")
json.dump({"ok": True}, sys.stdout)
