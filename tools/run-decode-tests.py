#!/usr/bin/env python3
"""Check the decoder against the converted spec tests.

usage: run-decode-tests.py PEBBLE TESTSUITE_JSON_DIR

Binary assert_malformed modules must be rejected with the expected message.
Every other binary module is well formed and must be accepted, including the
ones that are meant to fail later (invalid, unlinkable, uninstantiable).
"""
import collections
import glob
import json
import os
import subprocess
import sys

ACCEPT = {"module", "assert_invalid", "assert_unlinkable", "assert_uninstantiable"}

# The expected wording comes from the reference interpreter, which reads past a
# section's declared end and notices afterwards. Pebble stops at the boundary,
# so these are rejected with a different message. Each one is pinned.
EOS = "unexpected end of section or function"
OOB = "length out of bounds"
OTHER_WORDING = {
    ("binary-leb128.json", 290): EOS,
    ("binary-leb128.json", 347): EOS,
    ("binary.json", 425): OOB,
    ("binary.json", 505): OOB,
    ("binary.json", 521): OOB,
    ("binary.json", 626): EOS,
    ("binary.json", 696): OOB,
    ("binary.json", 763): OOB,
    ("custom.json", 61): EOS,
    ("custom.json", 69): EOS,
    ("custom.json", 77): EOS,
    ("custom.json", 85): OOB,
}


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    pebble, root = sys.argv[1:]
    total = collections.Counter()
    failures = []
    for path in sorted(glob.glob(os.path.join(root, "*.json"))):
        with open(path, encoding="utf-8") as f:
            commands = json.load(f)["commands"]
        for c in commands:
            kind = c["type"]
            if c.get("module_type") == "text":
                continue
            if kind == "assert_malformed":
                group = "malformed"
            elif kind in ACCEPT:
                group = "well-formed"
            else:
                continue
            run = subprocess.run(
                [pebble, "decode", os.path.join(root, c["filename"])],
                capture_output=True, text=True, timeout=30)
            out = run.stdout.strip()
            if group == "malformed":
                good = run.returncode == 1 and out.startswith(c["text"] + " (")
                want = c["text"]
                other = OTHER_WORDING.get((os.path.basename(path), c["line"]))
                if other and run.returncode == 1 and out.startswith(other + " ("):
                    total["other wording"] += 1
                    good = True
            else:
                good = run.returncode == 0 and out == "ok"
                want = "ok"
            total[group, "run"] += 1
            if good:
                total[group, "pass"] += 1
            else:
                got = out or run.stderr.strip()[-2000:]
                failures.append(f"{os.path.basename(path)}:{c['line']} want {want!r} got {got!r}")
    for line in failures[:40]:
        print(line)
    for group in ("well-formed", "malformed"):
        print(f"{group}: {total[group, 'pass']}/{total[group, 'run']}")
    print(f"  (of those, rejected with pinned different wording: {total['other wording']})")
    sys.exit(1 if failures or not total else 0)


if __name__ == "__main__":
    main()
