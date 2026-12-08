#!/usr/bin/env python3
"""Print the key device events from demo_logs/*.txt, in file + time order.

Categories (in match priority — first match wins):
  TAKEN      pill taken / box open -> taken
  MISSED     pill missed / intake missed
  BOX_OPEN   out-of-window open: box left open, unexpected open, close-box
             reminder, open outside the intake window
  CLOSED     box closed (confirming / confirmed / prompting pending intake)
  OPEN       box open (a plain opening transition)
  INTAKE     intake window markers (start / pending / waiting)
  RESYNC     RTC re-sync / set, hub re-assigns a schedule
  DEEPSLEEP  deep sleep entry, "sleeping N s", wake cause
  BAD        bad behaviour: unknown node, send FAIL, add_peer failed,
             stale node, intake missed while asleep, box re-opened mid-confirm

Usage: python3 scripts/find_adherence_events.py [demo_logs_dir]
"""
import collections
import glob
import os
import re
import sys

# Ordered on purpose: first match wins (e.g. "box open -- taken" is TAKEN,
# "taken from unknown node" is BAD, "intake missed while asleep" is BAD).
RULES = [
    ("BAD",       re.compile(r"unknown node|send FAIL|add_peer failed|stale node|while asleep|re-opened", re.I)),
    ("TAKEN",     re.compile(r"pill taken|box open.*taken|\btaken\b", re.I)),
    ("MISSED",    re.compile(r"pill missed|intake missed|\bmissed\b", re.I)),
    ("BOX_OPEN",  re.compile(r"box left open|unexpected open|close-box reminder|outside window", re.I)),
    ("CLOSED",    re.compile(r"box closed|confirming|prompting pending|confirmed", re.I)),
    ("OPEN",      re.compile(r"box open", re.I)),
    ("INTAKE",    re.compile(r"intake time|intake pending|intake window", re.I)),
    ("RESYNC",    re.compile(r"re-synced|RTC set|re-assigned schedule", re.I)),
    ("DEEPSLEEP", re.compile(r"deep sleep|sleeping|wake cause", re.I)),
]

LINE = re.compile(r"^\d{4}-\d{2}-\d{2}T(\d{2}:\d{2}:\d{2}\.\d{3}) \[(HUB|CLIP)\] (.*)$")


def classify(text):
    for name, rx in RULES:
        if rx.search(text):
            return name
    return None


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    logdir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(root, "demo_logs")
    files = sorted(glob.glob(os.path.join(logdir, "*.txt")))
    if not files:
        print(f"no logs in {logdir}")
        return 1

    tally = collections.Counter()
    for path in files:
        print(f"\n== {os.path.basename(path)} ==")
        with open(path, encoding="utf-8", errors="replace") as f:
            for raw in f:
                m = LINE.match(raw.strip())
                if not m:
                    continue
                ts, dev, msg = m.groups()
                cat = classify(msg)
                if cat:
                    tally[cat] += 1
                    print(f"{ts}  {dev:<4}  {cat:<9}  {msg}")

    print("\n== summary ==")
    for name, _ in RULES:
        if tally[name]:
            print(f"{name:<9} {tally[name]}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
