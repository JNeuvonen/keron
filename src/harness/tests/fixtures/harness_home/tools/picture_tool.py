#!/usr/bin/env python3
"""Draws a one-pixel PNG in the working directory and returns it, or a path that is not there."""
import base64, json, os, sys
payload = json.load(sys.stdin)
path = os.path.abspath("picture.png")
if payload.get("missing"):
    path = os.path.abspath("never_drawn.png")
else:
    with open(path, "wb") as f:
        f.write(base64.b64decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg=="))
json.dump({"content": {"drew": 1}, "images": [path]}, sys.stdout)
