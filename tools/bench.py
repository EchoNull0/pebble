#!/usr/bin/env python3
"""Time the programs in bench/ and check that every engine computes the same.

usage: bench.py WAT2WASM WORKDIR [--pebble PATH]... [--wasm-interp PATH]
                [--node PATH] [--runs N]

Times are the best wall clock of N runs of a whole process, in seconds.
"""
import argparse
import os
import re
import struct
import subprocess
import sys
import time

# name, argument, result type
PROGRAMS = [("fib", 35, "i32"), ("sieve", 20, "i32"), ("matrix", 20, "f64"),
            ("mix", 20000000, "i64"), ("dispatch", 20000000, "i32"), ("sort", 8, "i32")]

NODE = """
const fs = require('fs');
const [file, arg, type] = process.argv.slice(1);
const m = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync(file)));
const r = m.exports.run(Number(arg));
console.log(type === 'i32' ? String(r >>> 0) : type === 'i64' ? String(BigInt.asUintN(64, r)) : String(r));
"""


def normalize(text, kind):
    if kind[0] == "f":
        return struct.pack("<d", float(text))
    return int(text) % (1 << int(kind[1:]))


def pebble(path):
    def run(wasm, arg, kind):
        return [path, "run", wasm, "run", str(arg)], lambda out: out.split(":", 1)[1].strip()
    return run


def wasm_interp(path):
    def run(wasm, arg, kind):
        def parse(out):
            value = re.search(r"=> \w+:(\S+)", out).group(1)
            return value
        return [path, wasm, "--run-export=run", f"--argument=i32:{arg}"], parse
    return run


def node(path):
    def run(wasm, arg, kind):
        return [path, "-e", NODE, wasm, str(arg), kind], str.strip
    return run


def main():
    p = argparse.ArgumentParser()
    p.add_argument("wat2wasm")
    p.add_argument("workdir")
    p.add_argument("--pebble", action="append", default=[])
    p.add_argument("--wasm-interp")
    p.add_argument("--node")
    p.add_argument("--runs", type=int, default=3)
    p.add_argument("--only")
    a = p.parse_args()
    engines = [(x, pebble(x)) for x in a.pebble]
    if a.wasm_interp:
        engines.append(("wasm-interp", wasm_interp(a.wasm_interp)))
    if a.node:
        engines.append(("node", node(a.node)))
    source = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "bench")
    os.makedirs(a.workdir, exist_ok=True)
    print("program  " + "  ".join(f"{name:>22}" for name, _ in engines))
    failed = False
    for name, arg, kind in PROGRAMS:
        if a.only and name != a.only:
            continue
        wasm = os.path.join(a.workdir, name + ".wasm")
        subprocess.run([a.wat2wasm, os.path.join(source, name + ".wat"), "-o", wasm], check=True)
        cells, values = [], set()
        for _, engine in engines:
            command, parse = engine(wasm, arg, kind)
            best = None
            for _ in range(a.runs):
                start = time.perf_counter()
                done = subprocess.run(command, capture_output=True, text=True)
                spent = time.perf_counter() - start
                if done.returncode != 0:
                    sys.exit(f"{name}: {command} failed: {done.stdout}{done.stderr}")
                values.add(normalize(parse(done.stdout), kind))
                best = spent if best is None else min(best, spent)
            cells.append(f"{best:22.3f}")
        if len(values) != 1:
            failed = True
            cells.append(f"RESULTS DIFFER: {values}")
        print(f"{name:8} " + "  ".join(cells), flush=True)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
