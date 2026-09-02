#!/usr/bin/env python3
"""Reports which of two variables it can see, to prove the allowlist bites."""
import json, os, sys
json.dump({"allowed": os.environ.get("HARNESS_TEST_ALLOWED"),
           "secret": os.environ.get("HARNESS_TEST_SECRET")}, sys.stdout)
