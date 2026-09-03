#!/usr/bin/env python3
import json, sys
json.dump({"blob": "x" * 200000}, sys.stdout)
