#!/usr/bin/env python3
import json, sys
request = json.load(sys.stdin)
json.dump(f"max_tokens={request.get('max_tokens')}" + " word" * 500, sys.stdout)
