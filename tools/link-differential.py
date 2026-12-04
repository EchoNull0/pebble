#!/usr/bin/env python3
"""Compare Pebble and V8 (through Node) on random sets of linked modules.

usage: link-differential.py PEBBLE WAT2WASM NODE WORKDIR SETS SEED

The first module of a set defines a memory, a table and mutable globals. Each
later one imports them, along with functions, through any earlier module that
re-exports them, writes its own data and element segments over the shared ones,
and may have a start function that traps part way. Some modules ask for an
import that cannot be satisfied. Calls into all the instances are interleaved
with the instantiations. Recursion through the shared table is cut off by
counters in shared globals, so that no result depends on the host's stack.

Segments always fit: where one does not, 1.0 writes nothing while V8 follows the
later rule and writes the segments before it.
"""
import collections
import importlib.util
import json
import os
import random
import subprocess
import sys

spec = importlib.util.spec_from_file_location(
    "ed", os.path.join(os.path.dirname(os.path.abspath(__file__)), "exec-differential.py"))
ed = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ed)

SLOTS = 16
DEPTH, FUEL = 4, 300
SHARED = [(f"g{t}", t, v) for t, v in zip(ed.TYPES, (7, -9, 1.5, -2.5))]


class Signature:
    def __init__(self, index, params, result):
        self.index, self.params, self.result = index, params, result


def functype(f):
    return f"(func {' '.join(f'(param {p})' for p in f.params)} (result {f.result}))"


def segment(rng):
    data = "".join(f"\\{rng.getrandbits(8):02x}" for _ in range(rng.randint(1, 64)))
    return rng.randint(0, 65536 - 64), data


def wrapper(f, body):
    """Function f.index: runs the body unless the shared counters forbid it."""
    params = " ".join(f"(param {p})" for p in f.params)
    args = " ".join(f"(local.get {i})" for i in range(len(f.params)))
    return (f"(func $f{f.index} (type $t{f.index}) {params} (result {f.result}) (local {f.result}) "
            f"(if (i32.or (i32.ge_s (global.get $depth) (i32.const {DEPTH})) "
            f"(i32.le_s (global.get $fuel) (i32.const 0))) "
            f"(then (return ({f.result}.const {f.index + 1})))) "
            f"(global.set $fuel (i32.sub (global.get $fuel) (i32.const 1))) "
            f"(global.set $depth (i32.add (global.get $depth) (i32.const 1))) "
            f"(local.set {len(f.params)} (call {body} {args})) "
            f"(global.set $depth (i32.sub (global.get $depth) (i32.const 1))) "
            f"(local.get {len(f.params)}))")


RESET = f"(global.set $depth (i32.const 0)) (global.set $fuel (i32.const {FUEL}))"


def module(rng, k, earlier, shapes):
    """Returns the text, the callable exports, the functions offered to later
    modules as (name, signature) and the kind of module."""
    kind = "plain"
    if k:
        kind = rng.choices(["plain", "trapping", "unlinkable"], [6, 2, 1])[0]
    lines, imported, offered = [], [], []
    broken = rng.choice(["func", "global", "memory", "table", "name"]) if kind == "unlinkable" else None
    def source():
        return rng.choice(earlier)[0]

    if k:
        pool = [(m, name, f) for m, fs in earlier for name, f in fs]
        for i in range(rng.randint(1, 4)):
            fitting = [x for x in pool if (x[2].params, x[2].result) == shapes[i % 3]]
            if not fitting:
                break
            m, name, f = rng.choice(fitting)
            sig = Signature(i, f.params, f.result)
            if broken == "func" and i == 0:
                sig = Signature(i, f.params + [rng.choice(ed.TYPES)], f.result)
            imported.append(sig)
            lines.append(f'(import "m{m}" "{name}" (func $f{i} (type $t{i})))')
        pages = 1
        if broken == "memory":
            pages = 4  # more than the maximum, so never satisfied
        elif rng.random() < 0.15:
            pages = 2  # satisfied only once the shared memory has grown
        lines.append(f'(import "m{source()}" "mem" (memory {pages}))')
        lines.append(f'(import "m{source()}" "tab" (table {SLOTS + (broken == "table")} funcref))')
        for name, t, _ in SHARED + [("depth", ed.I, 0), ("fuel", ed.I, 0)]:
            mut = f"(mut {t})"
            lines.append(f'(import "m{source()}" "{name}" (global ${name} {mut}))')
        base = "(mut i32)" if broken == "global" else "i32"  # exported immutable
        lines.append(f'(import "m{source()}" "base" (global $base {base}))')
        if broken == "name":
            lines.append(f'(import "m{source()}" "missing" (global i32))')

    funcs = []
    for i in range(len(imported), len(imported) + rng.randint(2 if k else 3, 4)):
        params, result = shapes[i % 3]
        funcs.append(ed.Function(rng, i, list(params), result, []))
    # Bodies may call any function of the module, themselves included.
    every = imported + funcs
    for f in funcs:
        f.earlier = every
        f.budget = rng.randint(15, 70)
    bodies = [f.text().replace(f"(func $f{f.index} ", f"(func $body{f.index} ", 1) for f in funcs]
    types = [f"(type $t{f.index} {functype(f)})" for f in every]

    if not k:
        lines.append(f'(memory (export "mem") 1 3)')
        lines.append(f'(table (export "tab") {SLOTS} funcref)')
        for name, t, v in SHARED:
            lines.append(f'(global ${name} (export "{name}") (mut {t}) ({t}.const {v}))')
        lines.append('(global $depth (export "depth") (mut i32) (i32.const 0))')
        lines.append('(global $fuel (export "fuel") (mut i32) (i32.const 0))')
        lines.append(f'(global $base (export "base") i32 (i32.const {rng.randint(0, 4000)}))')
    else:  # pass the shared objects on
        lines.append('(export "mem" (memory 0)) (export "tab" (table 0))')
        for name in [n for n, _, _ in SHARED] + ["depth", "fuel", "base"]:
            lines.append(f'(export "{name}" (global ${name}))')

    lines += [wrapper(f, f"$body{f.index}") for f in funcs] + bodies

    for _ in range(rng.randint(1, 3)):
        at, data = segment(rng)
        lines.append(f'(data (i32.const {at}) "{data}")')
    if k and broken != "global":
        lines.append(f'(data (global.get $base) "{segment(rng)[1]}")')
    if not k:  # fill most of the table, each slot by the signature its number says
        for slot in range(SLOTS):
            if rng.random() < 0.9:
                lines.append(f"(elem (i32.const {slot}) {rng.choice(every[slot % 3::3]).index})")
    else:
        for f in every:
            if rng.random() < 0.6:  # now and then in a slot saying another signature
                slot = (rng.randrange(f.index % 3, SLOTS, 3) if rng.random() < 0.9
                        else rng.randrange(SLOTS))
                lines.append(f"(elem (i32.const {slot}) {f.index})")

    exports = []
    for f in every:
        name = f"f{f.index}"
        lines.append(f'(export "{name}" (func {f.index}))')
        offered.append((name, f))
    makers = ed.Function(rng, 0, [], ed.L, [])
    for f in every:
        for n in range(2):
            args = " ".join(makers.const(p) for p in f.params)
            call = f"(call {f.index} {args})"
            if n:
                call = f"(call_indirect (type $t{f.index}) {args} (i32.const {rng.randrange(f.index % 3, SLOTS, 3) if rng.random() < 0.8 else rng.randrange(SLOTS)}))"
            exports.append(f"e{f.index}_{n}")
            lines.append(f'(func (export "{exports[-1]}") (result i64) {RESET} '
                         f'{makers.convert(f.result, ed.L, call)})')
    exports.append("sum")
    lines.append("""(func (export "sum") (result i64) (local i32 i64)
      (loop (local.set 1 (i64.add (i64.mul (local.get 1) (i64.const 1099511628211))
                                  (i64.load (local.get 0))))
        (br_if 0 (i32.lt_u (local.tee 0 (i32.add (local.get 0) (i32.const 8))) (i32.const 65536))))
      (i64.add (local.get 1) (i64.add (global.get $gi64)
        (i64.add (i64.reinterpret_f64 (global.get $gf64))
          (i64.extend_i32_u (i32.add (memory.size)
            (i32.add (global.get $gi32) (i32.reinterpret_f32 (global.get $gf32)))))))))""")

    if kind == "trapping":
        f = rng.choice(every)
        args = " ".join(makers.const(p) for p in f.params)
        lines.append(f"(func $start {RESET} (drop (call {f.index} {args})) (unreachable))")
        lines.append("(start $start)")
    return "\n".join(["(module"] + types + lines + [")"]), exports, offered, kind


def generate(rng):
    """Returns the module texts and the steps: ("module", k) or ("invoke", k, name)."""
    texts, steps, earlier, live = [], [], [], []
    # Few signatures, so that calls through the table often reach another module.
    shapes = [([rng.choice(ed.TYPES) for _ in range(rng.randint(0, 2))], rng.choice(ed.TYPES))
              for _ in range(3)]
    for k in range(rng.randint(3, 6)):
        text, exports, offered, kind = module(rng, k, earlier, shapes)
        texts.append(text)
        steps.append(("module", k))
        # A module that asks for two pages may or may not link; V8 decides, and
        # a failed one is neither imported from nor called.
        maybe = "(memory 2))" in text
        if kind == "plain" and not maybe:
            earlier.append((k, offered))
            live.append((k, exports))
        elif kind == "plain":
            live.append((k, exports))
        for _ in range(rng.randint(2, 8)):
            m, names = rng.choice(live)
            steps.append(("invoke", m, rng.choice(names)))
    for m, names in live:
        steps += [("invoke", m, n) for n in names]
    return texts, steps


NODE = r"""
const fs = require('fs');
const out = [];
for (const [paths, steps] of JSON.parse(fs.readFileSync(0, 'utf8'))) {
  const registry = {}, instances = [], replies = [];
  for (const [what, k, name] of steps) {
    if (what === 'module') {
      try {
        const m = new WebAssembly.Module(fs.readFileSync(paths[k]));
        instances[k] = new WebAssembly.Instance(m, registry);
        registry['m' + k] = instances[k].exports;
        replies.push('ok');
      } catch (e) {
        replies.push(e instanceof WebAssembly.RuntimeError ? 'trap: ' + e.message
          : e instanceof WebAssembly.LinkError || e instanceof TypeError ? 'unlinkable'
          : 'error: ' + e.message);
      }
    } else if (!instances[k]) {
      replies.push('absent');
    } else {
      try { replies.push('ok i64:' + BigInt.asUintN(64, instances[k].exports[name]()).toString()); }
      catch (e) { replies.push('trap: ' + e.message); }
    }
  }
  out.push(replies);
}
console.log(JSON.stringify(out));
"""

# V8 does not tell an empty table slot from a wrong signature the way Pebble does.
NO_CALLEE = ("trap: uninitialized element", "trap: indirect call type mismatch")


def same(mine, theirs, text):
    if theirs == "unlinkable":
        return mine.startswith("unlinkable: ")
    if mine in NO_CALLEE and theirs.startswith("trap: "):
        return ed.normal(theirs) in ("table", "signature")
    return ed.same(mine, theirs, text)


def main():
    if len(sys.argv) != 7:
        sys.exit(__doc__)
    pebble, wat2wasm, node, work = sys.argv[1:5]
    count, seed = int(sys.argv[5]), int(sys.argv[6])
    os.makedirs(work, exist_ok=True)
    rng = random.Random(seed)
    jobs, sets = [], []
    for i in range(count):
        texts, steps = generate(rng)
        paths = []
        for k, wat in enumerate(texts):
            base = os.path.join(os.path.abspath(work), f"l{seed}-{i}-{k}")
            with open(base + ".wat", "w") as f:
                f.write(wat)
            subprocess.run([wat2wasm, base + ".wat", "-o", base + ".wasm"], check=True)
            paths.append(base + ".wasm")
        jobs.append((paths, steps))
        sets.append(texts)
    v8 = json.loads(subprocess.run([node, "-e", NODE], input=json.dumps(jobs),
                                   capture_output=True, text=True, check=True).stdout)
    tally = collections.Counter()
    bad = 0
    for (paths, steps), texts, theirs in zip(jobs, sets, v8):
        script, want = [], []
        for step, reply in zip(steps, theirs):
            if step[0] == "module":
                k = step[1]
                script.append(f"module m{k} {paths[k]}")
                want.append(reply)
                tally["module " + reply.split(":")[0]] += 1
                if reply == "ok":
                    script.append(f"register m{k} x{f'm{k}'.encode().hex()}")
                    want.append("ok")
            elif reply != "absent":
                script.append(f"invoke m{step[1]} x{step[2].encode().hex()}")
                want.append(reply)
                tally["returned" if reply.startswith("ok") else ed.normal(reply)] += 1
        run = subprocess.run([pebble, "script"], input="\n".join(script) + "\n",
                             capture_output=True, text=True, timeout=120)
        replies = run.stdout.splitlines()
        text = "".join(texts)
        diff = [(c, a, b) for c, a, b in zip(script, replies, want) if not same(a, b, text)]
        if run.returncode or len(replies) != len(want) or diff:
            bad += 1
            if bad <= 5:
                print(paths[0], run.returncode, len(replies), len(want), diff[:3], run.stderr[-1500:])
        else:
            for p in paths:
                os.remove(p)
                os.remove(p[:-5] + ".wat")
    print(f"{count} sets, {bad} disagree")
    print("  V8 outcomes:", dict(tally.most_common()))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
