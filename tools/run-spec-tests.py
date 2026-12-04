#!/usr/bin/env python3
"""Run the converted spec tests.

usage: run-spec-tests.py PEBBLE TESTSUITE_JSON_DIR

Binary assert_malformed modules must fail to decode and assert_invalid modules
must decode but fail validation, both with the expected message. Every other
module must pass both, including those meant to fail later (unlinkable,
uninstantiable).

Then each file's commands are executed in order in one `pebble script` process.
"""
import collections
import glob
import json
import os
import subprocess
import sys

ACCEPT = {"module", "assert_unlinkable", "assert_uninstantiable"}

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
    # Overlong zeros after call_indirect, which 1.0 forbids and LLVM writes.
    # These modules are still rejected, their bodies being a byte short.
    ("binary.json", 69): EOS,
    ("binary.json", 88): EOS,
    ("binary.json", 106): EOS,
    ("binary.json", 124): EOS,
}


EXECUTION = {"module", "register", "action", "assert_return", "assert_trap",
             "assert_exhaustion", "assert_unlinkable", "assert_uninstantiable"}


def hexed(text):
    return "x" + text.encode("utf-8").hex()


def command_line(c, root):
    """The script protocol line for one test command."""
    if "filename" in c:
        return f"module {c.get('name', '-')} {os.path.join(root, c['filename'])}"
    if c["type"] == "register":
        return f"register {c.get('name', '-')} {hexed(c['as'])}"
    a = c["action"]
    words = [a["type"], a.get("module", "-"), hexed(a["field"])]
    words += [f"{v['type']}:{v['value']}" for v in a.get("args", [])]
    return " ".join(words)


def value_matches(want, got):
    kind, bits = got.split(":")
    if kind != want["type"]:
        return False
    if not want["value"].startswith("nan:"):
        return int(bits) == int(want["value"])
    mantissa, quiet = (23, 0x7fc00000) if kind == "f32" else (52, 0x7ff8000000000000)
    magnitude = int(bits) & ~(1 << (31 if kind == "f32" else 63))
    if want["value"] == "nan:canonical":
        return magnitude == quiet
    assert want["value"] == "nan:arithmetic" and mantissa
    return magnitude & quiet == quiet


def reply_matches(c, reply):
    kind = c["type"]
    words = reply.split()
    if kind in ("module", "register"):
        return reply == "ok"
    if kind == "action":
        return words[:1] == ["ok"]
    if kind == "assert_return":
        want = c["expected"]
        return (words[:1] == ["ok"] and len(words) == 1 + len(want)
                and all(map(value_matches, want, words[1:])))
    prefix = "unlinkable: " if kind == "assert_unlinkable" else "trap: "
    # Like the reference runner, accept a message that begins with the text.
    return reply.startswith(prefix + c["text"])


def execute(pebble, root, path, commands, total, failures):
    """Runs the executable part of one .wast file in a single interpreter."""
    todo = [c for c in commands if c["type"] in EXECUTION]
    if not todo:
        return
    script = "".join(command_line(c, root) + "\n" for c in todo)
    run = subprocess.run([pebble, "script"], input=script, capture_output=True,
                         text=True, timeout=600)
    replies = run.stdout.splitlines()
    for i, c in enumerate(todo):
        reply = replies[i] if i < len(replies) else "(no reply)"
        total[c["type"], "run"] += 1
        if reply_matches(c, reply):
            total[c["type"], "pass"] += 1
        else:
            want = c.get("text") or c.get("expected", "ok")
            failures.append(f"{os.path.basename(path)}:{c['line']} {c['type']} "
                            f"want {want!r} got {reply!r}")
    if run.returncode != 0 or len(replies) != len(todo):
        failures.insert(0, f"{os.path.basename(path)}: interpreter exited "
                           f"{run.returncode}: {run.stderr.strip()[-3000:]}")


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    pebble, root = sys.argv[1:]
    total = collections.Counter()
    failures = []
    for path in sorted(glob.glob(os.path.join(root, "*.json"))):
        with open(path, encoding="utf-8") as f:
            commands = json.load(f)["commands"]
        execute(pebble, root, path, commands, total, failures)
        for c in commands:
            kind = c["type"]
            if c.get("module_type") == "text":
                continue
            if kind == "assert_malformed":
                group = "malformed"
            elif kind == "assert_invalid":
                group = "invalid"
            elif kind in ACCEPT:
                group = "valid"
            else:
                continue
            run = subprocess.run(
                [pebble, "check", os.path.join(root, c["filename"])],
                capture_output=True, text=True, timeout=30)
            out = run.stdout.strip()
            if group == "malformed":
                good = run.returncode == 1 and out.startswith("malformed: " + c["text"] + " (")
                want = c["text"]
                other = OTHER_WORDING.get((os.path.basename(path), c["line"]))
                if other and run.returncode == 1 and out.startswith("malformed: " + other + " ("):
                    total["other wording"] += 1
                    good = True
            elif group == "invalid":
                # The 2.0 tests name the memory index, which is always 0 here.
                want = "invalid: " + c["text"].replace("unknown memory 0", "unknown memory")
                good = run.returncode == 1 and (out == want or out.startswith(want + " ("))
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
    for group in ("valid", "invalid", "malformed"):
        print(f"{group}: {total[group, 'pass']}/{total[group, 'run']}")
    print(f"  (of those, rejected with pinned different wording: {total['other wording']})")
    for kind in sorted(EXECUTION):
        print(f"{kind}: {total[kind, 'pass']}/{total[kind, 'run']}")
    sys.exit(1 if failures or not total else 0)


if __name__ == "__main__":
    main()
