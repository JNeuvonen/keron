#!/usr/bin/env python3
"""Reports where it was started, to prove the child actually chdirs."""
import json, os, sys
json.load(sys.stdin)
json.dump({"cwd": os.getcwd()}, sys.stdout)
