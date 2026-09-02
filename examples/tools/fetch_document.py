#!/usr/bin/env python3
"""Fetch one source document by key from object storage."""
import json
import sys

arguments = json.load(sys.stdin)
key = arguments.get("key", "")
json.dump({"key": key, "content": None, "note": "example tool; no storage is wired up"},
          sys.stdout)
