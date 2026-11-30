#!/usr/bin/env python3
"""Fail on a REDbot BAD or WARN note (scripts/ci/conformance.sh, h1 suite).

Usage: redbot_check.py HAR PATH

A heuristic-freshness WARN is accepted on "/": the conformance server's "/"
handler sets no caching policy, which is the application's choice.
"""

import json
import sys

har, path = sys.argv[1], sys.argv[2]
try:
    entries = json.load(open(har))["log"]["entries"]
except (OSError, ValueError, KeyError):
    print("redbot %s: no result" % path)
    sys.exit(1)
allowed_warn = {"FRESHNESS_HEURISTIC"} if path == "/" else set()
notes = [n for e in entries for n in e["_red_messages"]]
bad = [n for n in notes
       if n["level"] == "BAD" or (n["level"] == "WARN" and n["note_id"] not in allowed_warn)]
print("redbot %s: %d notes, %d problems" % (path, len(notes), len(bad)))
for n in bad:
    print("  %s %s: %s" % (n["level"], n["note_id"], n["summary"]))
sys.exit(1 if bad else 0)
