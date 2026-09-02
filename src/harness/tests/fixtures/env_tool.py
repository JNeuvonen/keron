#!/usr/bin/env python3
"""Reports what the child can and cannot see, to prove the two env paths."""
import json, os, sys
json.load(sys.stdin)
json.dump({"allowed": os.environ.get("HARNESS_TEST_ALLOWED"),
           "secret": os.environ.get("HARNESS_TEST_SECRET"),
           "run_parameter": os.environ.get("RUN_PARAMETER"),
           "names": sorted(os.environ.keys())}, sys.stdout)
