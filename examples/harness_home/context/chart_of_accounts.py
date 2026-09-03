#!/usr/bin/env python3
"""Whatever this run needs to know that a prompt file cannot hold.

Runs once at the start. Its output joins the task in the first user message, so
the system prompt stays byte-identical across runs and keeps its cache.

Same protocol as a tool: one JSON value on stdout, exit 0. Failing here stops the
run before a single token is spent, which is the point — an agent coding entries
against a chart of accounts it could not read would be worse than no run at all.
"""
import json
import os
import sys

client = os.environ.get("CLIENT_ID", "unknown")
period = os.environ.get("PERIOD", "unknown")

# Replace with a real query against TENANT_DSN.
accounts = [
    {"number": "4300", "name": "Toimistotarvikkeet"},
    {"number": "1763", "name": "Arvonlisaverosaaminen"},
    {"number": "2870", "name": "Ostovelat"},
]

lines = [f"Client {client}, closing {period}.", "", "Chart of accounts:"]
lines += [f"  {a['number']}  {a['name']}" for a in accounts]
json.dump("\n".join(lines), sys.stdout)
