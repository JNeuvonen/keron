#!/usr/bin/env python3
"""Returns its input back, so the round trip is observable."""
import json, sys
payload = json.load(sys.stdin)
json.dump({"echoed": payload}, sys.stdout)
