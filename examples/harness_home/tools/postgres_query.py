#!/usr/bin/env python3
"""Read-only SQL against one tenant's books.

The protocol: JSON arguments on stdin, one JSON value on stdout, exit 0.
Anything else on stdout breaks the contract, so debug output goes to stderr.

The connection string arrives in TENANT_DSN, which the scheduler set and the
harness passed through because this tool declared it. The harness never sees it.
Safety lives here, not in the harness: the DSN names a read-only role.
"""
import json
import os
import sys

arguments = json.load(sys.stdin)
sql = arguments.get("sql", "")

dsn = os.environ.get("TENANT_DSN")
if not dsn:
    print("TENANT_DSN was not passed to this tool", file=sys.stderr)
    sys.exit(1)

# Replace with a real read-only connection, e.g. psycopg.connect(dsn).
print(f"would run: {sql}", file=sys.stderr)
json.dump({"rows": [], "note": "example tool; no database is wired up"}, sys.stdout)
