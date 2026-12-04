#!/usr/bin/env python3
"""Compile the programs in tests/wasi at five optimization levels and run them.

usage: wasi-test.py PEBBLE WASI_SDK NODE WORKDIR

Standard output, standard error and the exit code are compared with Node's
implementation of WASI. calls.c, which probes the host functions with bad
arguments, is compared with calls.expected instead, and hostile.c, which calls
them at random, only has to finish: give a Pebble built with the sanitizers.
"""
import json
import os
import subprocess
import sys

LEVELS = ("-O0", "-O1", "-O2", "-O3", "-Os")

# (program, arguments, environment, standard input)
TEXT = "".join(f"line {i} {'x' * (i % 150)}\n" for i in range(400)) + "no newline"
CASES = [
    ("streams", [], {}, ""),
    ("streams", ["one", "two words", "", "--env", "한글"], {"GREETING": "hello there"}, TEXT),
    ("streams", ["a" * 200], {"GREETING": "", "A": "b=c", "LONG": "z" * 3000}, "x\n"),
    ("compute", [], {}, ""),
    ("compute", ["123456789"], {}, ""),
    ("compute", ["18446744073709551615"], {}, ""),
    ("exit", [], {}, ""),
    ("exit", ["return"], {}, ""),
    ("exit", ["exit"], {}, ""),
    ("exit", ["quick"], {}, ""),
    ("exit", ["abort"], {}, ""),
]

NODE = r"""
const fs = require('fs');
const { WASI } = require('node:wasi');
const [path, args, env] = JSON.parse(process.argv[1]);
const wasi = new WASI({ version: 'preview1', args, env, returnOnExit: true });
const module = new WebAssembly.Module(fs.readFileSync(path));
const instance = new WebAssembly.Instance(module, wasi.getImportObject());
try {
  process.exitCode = wasi.start(instance);
} catch (e) {
  if (!(e instanceof WebAssembly.RuntimeError)) throw e;
  process.exitCode = 134;
}
"""


def run(command, work, stdin):
    """Through files: Node writes to pipes without waiting for the reader."""
    paths = [os.path.join(work, n) for n in ("stdin", "stdout", "stderr")]
    with open(paths[0], "wb") as f:
        f.write(stdin.encode())
    with open(paths[0], "rb") as i, open(paths[1], "wb") as o, open(paths[2], "wb") as e:
        code = subprocess.run(command, stdin=i, stdout=o, stderr=e, timeout=600).returncode
    with open(paths[1], "rb") as o, open(paths[2], "rb") as e:
        return code, o.read(), e.read()


def main():
    if len(sys.argv) != 5:
        sys.exit(__doc__)
    pebble, sdk, node, work = sys.argv[1:]
    pebble = os.path.abspath(pebble)
    os.makedirs(work, exist_ok=True)
    sources = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tests", "wasi")
    with open(os.path.join(sources, "calls.expected"), "rb") as f:
        expected = f.read()
    runs = bad = 0
    for level in LEVELS:
        built = {}
        for name in sorted({c[0] for c in CASES} | {"calls", "hostile"}):
            out = os.path.join(os.path.abspath(work), name + level + ".wasm")
            subprocess.run([os.path.join(sdk, "bin", "clang"), "--target=wasm32-wasip1", level,
                            "-Wall", "-Werror", os.path.join(sources, name + ".c"), "-lm",
                            "-o", out], check=True)
            built[name] = out
        for name, args, env, stdin in CASES:
            argv = [name] + args
            want = run([node, "--no-warnings", "-e", NODE,
                        json.dumps([built[name], argv, env])], work, stdin)
            options = [x for k, v in env.items() for x in ("--env", f"{k}={v}")]
            # Pebble names the program after its path.
            link = os.path.join(work, name)
            if os.path.lexists(link):
                os.remove(link)
            os.symlink(built[name], link)
            got = run([pebble, "wasi", *options, link, *args], work, stdin)
            if want[0] == 134 and got[0] == 134 and got[2].endswith(b"trap: unreachable\n"):
                got = (134, got[1], got[2][:-len(b"trap: unreachable\n")])
            runs += 1
            if got != want:
                bad += 1
                print(name, level, [a[:20] for a in args], "differs:")
                for what, a, b in zip(("exit code", "stdout", "stderr"), want, got):
                    if a != b:
                        print(f"  {what}: want {a!r:.600}\n  {what}: got  {b!r:.600}")
        got = run([pebble, "wasi", built["calls"]], work, "abcdefgh")
        runs += 1
        if got != (0, expected, b""):
            bad += 1
            print("calls", level, got[0], got[1].decode(errors="replace"), got[2][-1500:])
        got = run([pebble, "wasi", "--env", "A=1", built["hostile"], "x", "yy"], work, TEXT)
        runs += 1
        if got[0] != 0:
            bad += 1
            print("hostile", level, got[0], got[2][-1500:])
    print(f"{runs} WASI program runs, {bad} differ")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
