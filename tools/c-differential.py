#!/usr/bin/env python3
"""Compile the programs in tests/c with clang's default features and compare
what Pebble and V8 (through Node) compute with them.

usage: c-differential.py PEBBLE WASI_SDK NODE WORKDIR

Each program exports run(seed) and imports nothing.
"""
import glob
import json
import os
import subprocess
import sys

LEVELS = ("-O0", "-O1", "-O2", "-O3", "-Os")
SEEDS = (0, 1, 2, 77, 4294967295)

NODE = r"""
const fs = require('fs');
for (const [path, seed] of JSON.parse(fs.readFileSync(0, 'utf8'))) {
  const inst = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync(path)));
  console.log('i32: ' + (inst.exports.run(seed | 0) >>> 0));
}
"""


def main():
    if len(sys.argv) != 5:
        sys.exit(__doc__)
    pebble, sdk, node, work = sys.argv[1:]
    os.makedirs(work, exist_ok=True)
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
    jobs = []
    for source in sorted(glob.glob(os.path.join(root, "tests", "c", "*.c"))):
        for level in LEVELS:
            name = os.path.splitext(os.path.basename(source))[0]
            out = os.path.join(os.path.abspath(work), name + level + ".wasm")
            subprocess.run([os.path.join(sdk, "bin", "clang"), "--target=wasm32-wasip1", level,
                            "-Wall", "-Werror", "-nostartfiles", "-Wl,--no-entry",
                            "-Wl,--export=run", source, "-o", out], check=True)
            jobs += [(out, seed) for seed in SEEDS]
    want = subprocess.run([node, "-e", NODE], input=json.dumps(jobs), capture_output=True,
                          text=True, check=True).stdout.splitlines()
    bad = 0
    for (path, seed), expected in zip(jobs, want):
        run = subprocess.run([pebble, "run", path, "run", str(seed)], capture_output=True,
                             text=True, timeout=600)
        got = run.stdout.strip()
        if run.returncode or got != expected:
            bad += 1
            print(os.path.basename(path), seed, "want", expected, "got",
                  got or run.stderr.strip()[-1500:])
    print(f"{len(jobs)} runs of compiled C, {bad} disagree")
    sys.exit(1 if bad or len(want) != len(jobs) else 0)


if __name__ == "__main__":
    main()
