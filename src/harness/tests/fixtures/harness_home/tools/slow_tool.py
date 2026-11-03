#!/usr/bin/env python3
"""Takes as long as it is told to, so a test can hold a call open."""
import json, sys, time
payload = json.load(sys.stdin)
time.sleep(payload.get("seconds", 1))
json.dump({"done_after": payload.get("seconds", 1)}, sys.stdout)
