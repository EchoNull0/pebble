#!/usr/bin/env python3
"""Compare accept/reject decisions with WABT's wasm-validate on mutated modules.

usage: differential.py PEBBLE WASM_VALIDATE TESTSUITE_JSON_DIR [COUNT] [SEED]

Only the verdict is compared. WABT follows a newer spec, so every disagreement
needs reading; the exit status just says whether there was any.
"""
import collections
import glob
import os
import random
import re
import subprocess
import sys
import tempfile

# Bulk memory stays on for memory.copy and memory.fill, so WABT also accepts the
# rest of it, which Pebble rejects.
FLAGS = ["--disable-" + f for f in (
    "simd", "multi-value", "reference-types", "exceptions", "tail-call", "memory64",
    "multi-memory", "extended-const")]
BYTES = [0x00, 0x01, 0x02, 0x04, 0x0b, 0x0e, 0x1a, 0x1b, 0x20, 0x40, 0x41,
         0x42, 0x6a, 0x7c, 0x7d, 0x7e, 0x7f, 0x80, 0xff]


def mutate(data, rng):
    b = bytearray(data)
    for _ in range(rng.choice((1, 1, 1, 2, 3))):
        if len(b) <= 8:
            break
        at = rng.randrange(8, len(b))
        how = rng.randrange(5)
        if how == 0:
            b[at] ^= 1 << rng.randrange(8)
        elif how in (1, 2):
            b[at] = rng.choice(BYTES)
        elif how == 3:
            b[at] = rng.randrange(256)
        else:  # swap in a neighbouring value, which often stays decodable
            b[at] = (b[at] + rng.choice((1, -1))) & 0xff
    return bytes(b)


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    pebble, wabt, root = sys.argv[1:4]
    count = int(sys.argv[4]) if len(sys.argv) > 4 else 20000
    rng = random.Random(int(sys.argv[5]) if len(sys.argv) > 5 else 1)
    corpus = [open(p, "rb").read() for p in sorted(glob.glob(os.path.join(root, "*.wasm")))]
    corpus = [c for c in corpus if len(c) > 8]

    seen = collections.Counter()
    examples = {}
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "m.wasm")
        for _ in range(count):
            data = mutate(rng.choice(corpus), rng)
            with open(path, "wb") as f:
                f.write(data)
            ours = subprocess.run([pebble, "check", path], capture_output=True, text=True, timeout=30)
            theirs = subprocess.run([wabt, *FLAGS, path], capture_output=True, text=True, timeout=30)
            if ours.returncode not in (0, 1):
                sys.exit("pebble crashed: " + data.hex() + "\n" + ours.stderr[-3000:])
            a, b = ours.returncode == 0, theirs.returncode == 0
            seen["agree valid" if a and b else "agree rejected" if not a and not b
                 else "only pebble accepts" if a else "only wabt accepts"] += 1
            if a != b:
                if a:
                    lines = theirs.stderr.strip().splitlines()
                    why = lines[0] if lines else "?"
                    key = "wabt: " + re.sub(r"\d+", "N", why.split("error: ")[-1])
                else:
                    key = "pebble: " + re.sub(r"\d+", "N", ours.stdout.strip())
                seen_key = (key,)
                seen[seen_key] += 1
                if key not in examples or len(data) < len(examples[key]):
                    examples[key] = data
    for k, v in seen.most_common():
        if isinstance(k, str):
            print(f"{k}: {v}")
    for k, v in seen.most_common():
        if isinstance(k, tuple):
            print(f"{v:6d} {k[0]}\n       e.g. {examples[k[0]].hex()[:400]}")
    sys.exit(1 if examples else 0)


if __name__ == "__main__":
    main()
