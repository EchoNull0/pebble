#!/usr/bin/env python3
"""Compare what Pebble and V8 (through Node) compute on random programs.

usage: exec-differential.py PEBBLE WAT2WASM NODE WORKDIR MODULES SEED

Each generated module has functions of random typed expressions over locals,
globals, memory, blocks, branches, loops and calls. Every exported function is
called in order in one instance, so later calls see earlier side effects, and a
final export folds the whole memory into one value. NaN bit patterns are not
specified for arithmetic, so the generator canonicalizes every arithmetic NaN.
"""
import collections
import json
import os
import random
import subprocess
import sys

I, L, F, D = "i32", "i64", "f32", "f64"
TYPES = (I, L, F, D)

INTS = [0, 1, 2, 3, 7, 31, 32, 33, 63, 64, 255, 65535, -1, -2, -128,
        0x7fffffff, -0x80000000, 0x7fffffffffffffff, -0x8000000000000000,
        0x100000000, 0x20000001, 0x1fffffffffffff, 0x20000020000001,
        0x7ffffe8000000001, 0xffffff7f]
FLOATS = ["0", "-0", "1", "-1", "0.5", "-0.5", "1.5", "2.5", "-2.5", "inf",
          "-inf", "nan", "-nan", "nan:0x200000", "0x1p-149", "0x1p-1074",
          "0x1.fffffep+127", "0x1p31", "-0x1p31", "0x1p32", "0x1p63", "-0x1p63",
          "0x1p64", "2147483647", "-2147483904", "4294967040", "-0.9999999",
          "16777217", "9007199254740993", "3.4028235677973366e38"]

UNARY = {
    I: [("i32.eqz", I), ("i32.clz", I), ("i32.ctz", I), ("i32.popcnt", I),
        ("i64.eqz", L), ("i32.wrap_i64", L), ("i32.reinterpret_f32", F)],
    L: [("i64.clz", L), ("i64.ctz", L), ("i64.popcnt", L), ("i64.extend_i32_s", I),
        ("i64.extend_i32_u", I), ("i64.reinterpret_f64", D)],
    F: [("f32.abs", F), ("f32.neg", F), ("f32.reinterpret_i32", I),
        ("f32.convert_i32_s", I), ("f32.convert_i32_u", I),
        ("f32.convert_i64_s", L), ("f32.convert_i64_u", L)],
    D: [("f64.abs", D), ("f64.neg", D), ("f64.reinterpret_i64", L),
        ("f64.convert_i32_s", I), ("f64.convert_i32_u", I),
        ("f64.convert_i64_s", L), ("f64.convert_i64_u", L)],
}
# Additions after 1.0. Saturating truncation is defined for every operand.
UNARY[I] += [("i32.extend8_s", I), ("i32.extend16_s", I)]
UNARY[L] += [("i64.extend8_s", L), ("i64.extend16_s", L), ("i64.extend32_s", L)]
for t in (I, L):
    UNARY[t] += [(f"{t}.trunc_sat_{f}_{s}", f) for f in (F, D) for s in "su"]
# Operators whose NaN results have unspecified bits.
NAN_UNARY = {
    F: [("f32.ceil", F), ("f32.floor", F), ("f32.trunc", F), ("f32.nearest", F),
        ("f32.sqrt", F), ("f32.demote_f64", D)],
    D: [("f64.ceil", D), ("f64.floor", D), ("f64.trunc", D), ("f64.nearest", D),
        ("f64.sqrt", D), ("f64.promote_f32", F)],
}
BINARY = {I: [], L: [], F: [], D: []}
for t in (I, L):
    for op in "add sub mul and or xor shl shr_s shr_u rotl rotr".split():
        BINARY[t].append((f"{t}.{op}", t))
    for op in "eq ne lt_s lt_u gt_s gt_u le_s le_u ge_s ge_u".split():
        BINARY[I].append((f"{t}.{op}", t))
for t in (F, D):
    for op in "eq ne lt gt le ge".split():
        BINARY[I].append((f"{t}.{op}", t))
    BINARY[t].append((f"{t}.copysign", t))
NAN_BINARY = {t: [f"{t}.{op}" for op in "add sub mul div min max".split()] for t in (F, D)}
DIVIDE = {t: [f"{t}.{op}" for op in "div_s div_u rem_s rem_u".split()] for t in (I, L)}
TRUNC = {t: [(f"{t}.trunc_{f}_{s}", f) for f in (F, D) for s in "su"] for t in (I, L)}
LOADS = {I: "load load8_s load8_u load16_s load16_u",
         L: "load load8_s load8_u load16_s load16_u load32_s load32_u",
         F: "load", D: "load"}
STORES = {I: "store store8 store16", L: "store store8 store16 store32",
          F: "store", D: "store"}


def width(t, op):
    for bits in ("8", "16", "32"):
        if op.startswith(("load" + bits, "store" + bits)):
            return int(bits) // 8
    return 4 if t in (I, F) else 8


class Function:
    def __init__(self, rng, index, params, result, earlier):
        self.rng, self.index = rng, index
        self.params, self.result, self.earlier = params, result, earlier
        self.locals = list(params) + [rng.choice(TYPES) for _ in range(rng.randint(2, 6))]
        self.budget = rng.randint(20, 160)
        self.labels = 0
        self.hidden = {}  # locals the random expressions must not touch

    def local(self, t):
        found = [i for i, x in enumerate(self.locals) if x == t]
        if not found:
            self.locals.append(t)
            found = [len(self.locals) - 1]
        return self.rng.choice(found)

    def reserve(self, t):
        """A local for the generator's own use: never picked by local()."""
        self.locals.append(None)
        self.hidden[len(self.locals) - 1] = t
        return len(self.locals) - 1

    def const(self, t):
        r = self.rng
        if t in (I, L):
            v = r.choice(INTS) if r.random() < 0.7 else r.getrandbits(64) - (1 << 63)
            bits = 32 if t == I else 64
            v &= (1 << bits) - 1
            return f"({t}.const {v})"
        if r.random() < 0.7:
            v = r.choice(FLOATS)
            if t == F and v in ("0x1p-1074",):
                v = "0x1p-126"
        else:
            v = repr(r.uniform(-1e10, 1e10)) if r.random() < 0.5 else repr(r.uniform(-5, 5))
        return f"({t}.const {v})"

    def canonical(self, t, e):
        n = self.reserve(t)  # it may briefly hold an uncanonical NaN
        return (f"(select (local.tee {n} {e}) ({t}.const nan) "
                f"({t}.eq (local.get {n}) (local.get {n})))")

    def address(self, depth):
        e = self.expr(I, depth)
        if self.rng.random() < 0.97:
            return f"(i32.and {e} (i32.const 65471))"
        return e

    def memarg(self, t, op):
        r = self.rng
        w = width(t, op)
        align = r.choice([a for a in (1, 2, 4, 8) if a <= w])
        offset = r.choice([0, 0, 1, 3, 8, 40]) if r.random() < 0.995 else 0xffffffff
        return f"offset={offset} align={align}"

    def expr(self, t, depth=0):
        r = self.rng
        self.budget -= 1
        if self.budget <= 0 or depth > 7:
            return self.const(t) if r.random() < 0.4 else f"(local.get {self.local(t)})"
        d = depth + 1
        k = r.randrange(20)
        if k == 0:
            return self.const(t)
        if k == 1:
            return f"(local.get {self.local(t)})"
        if k == 2:
            return f"(local.tee {self.local(t)} {self.expr(t, d)})"
        if k == 3:
            op, a = r.choice(UNARY[t])
            return f"({op} {self.expr(a, d)})"
        if k == 4 and t in NAN_UNARY:
            op, a = r.choice(NAN_UNARY[t])
            return self.canonical(t, f"({op} {self.expr(a, d)})")
        if k in (4, 5, 6):
            if t in NAN_BINARY and r.random() < 0.7:
                op = r.choice(NAN_BINARY[t])
                return self.canonical(t, f"({op} {self.expr(t, d)} {self.expr(t, d)})")
            op, a = r.choice(BINARY[t])
            return f"({op} {self.expr(a, d)} {self.expr(a, d)})"
        if k == 7 and t in DIVIDE:
            a, b = self.expr(t, d), self.expr(t, d)
            if r.random() < 0.95:  # usually avoid the trap
                b = f"({t}.or {b} ({t}.const 1))"
            return f"({r.choice(DIVIDE[t])} {a} {b})"
        if k == 8 and t in TRUNC:
            op, f = r.choice(TRUNC[t])
            a = self.expr(f, d)
            if r.random() < 0.9:  # usually clamp into range
                a = self.canonical(f, f"({f}.min ({f}.max {a} ({f}.const 0)) ({f}.const 1e9))")
            return f"({op} {a})"
        if k == 9:
            return f"(select {self.expr(t, d)} {self.expr(t, d)} {self.expr(I, d)})"
        if k == 10:
            return (f"(if (result {t}) {self.expr(I, d)} (then {self.statements(d)} {self.expr(t, d)}) "
                    f"(else {self.expr(t, d)}))")
        if k == 11:  # a value carried out of a block, past extra operands
            self.labels += 1
            name = f"$b{self.labels}"
            return (f"(block {name} (result {t}) {self.statements(d)} "
                    f"(drop (br_if {name} {self.expr(t, d)} {self.expr(I, d)})) "
                    f"({r.choice(BINARY_SAME[t])} {self.expr(t, d)} "
                    f"(block (result {t}) (br {name} {self.expr(t, d)}))))"
                    if r.random() < 0.5 else
                    f"(block {name} (result {t}) {self.statements(d)} "
                    f"(drop (br_if {name} {self.expr(t, d)} {self.expr(I, d)})) {self.expr(t, d)})")
        if k == 12:  # br_table between nested value blocks
            self.labels += 2
            a, b = f"$t{self.labels}", f"$u{self.labels}"
            op = r.choice(BINARY_SAME[t])
            return (f"(block {a} (result {t}) ({op} {self.const(t)} (block {b} (result {t}) "
                    f"({op} {self.const(t)} (block (result {t}) (br_table 0 {b} {a} "
                    f"{self.expr(t, d)} (i32.and {self.expr(I, d)} (i32.const 3))))))))")
        if k == 13:
            op = r.choice(LOADS[t].split())
            return f"({t}.{op} {self.memarg(t, op)} {self.address(d)})"
        if k == 14 and self.earlier:
            f = r.choice(self.earlier)
            args = " ".join(self.expr(p, d) for p in f.params)
            call = f"(call {f.index} {args})"
            if r.random() < 0.4:
                slot = f"(i32.const {f.index})"
                if r.random() < 0.03:
                    slot = f"(i32.and {self.expr(I, d)} (i32.const 15))"
                call = f"(call_indirect (type $t{f.index}) {args} {slot})"
            return self.convert(f.result, t, call)
        if k == 15:
            return f"(global.get $g{t})"
        if k == 16 and t == I:
            if r.random() < 0.8:
                return "(memory.size)"
            return f"(memory.grow (i32.and {self.expr(I, d)} (i32.const 1)))"
        return f"(block (result {t}) {self.statements(d)} {self.expr(t, d)})"

    def convert(self, have, want, e):
        if have == want:
            return e
        bits = {I: f"(i64.extend_i32_u {e})", L: e,
                F: f"(i64.extend_i32_u (i32.reinterpret_f32 {e}))",
                D: f"(i64.reinterpret_f64 {e})"}[have]
        return {I: f"(i32.wrap_i64 {bits})", L: bits,
                F: f"(f32.reinterpret_i32 (i32.wrap_i64 {bits}))",
                D: f"(f64.reinterpret_i64 {bits})"}[want]

    def statements(self, depth):
        return " ".join(self.statement(depth) for _ in range(self.rng.choice([0, 0, 1, 1, 2])))

    def statement(self, depth):
        r = self.rng
        self.budget -= 1
        if self.budget <= 0 or depth > 6:
            return "(nop)"
        d = depth + 1
        t = r.choice(TYPES)
        k = r.randrange(10)
        if k == 9:
            n = f"(i32.and {self.expr(I, d)} (i32.const {r.choice((0, 7, 63))}))"
            if r.random() < 0.01:  # may run past the end
                n = self.expr(I, d)
            if r.random() < 0.5:
                return f"(memory.fill {self.address(d)} {self.expr(I, d)} {n})"
            to = self.address(d)
            near = r.random() < 0.5  # overlapping ranges
            source = f"(i32.and {self.expr(I, d)} (i32.const {255 if near else 65471}))"
            if near:
                to = f"(i32.and {to} (i32.const 255))"
            return f"(memory.copy {to} {source} {n})"
        if k == 0:
            return f"(local.set {self.local(t)} {self.expr(t, d)})"
        if k == 1:
            return f"(global.set $g{t} {self.expr(t, d)})"
        if k in (2, 3):
            op = r.choice(STORES[t].split())
            return f"({t}.{op} {self.memarg(t, op)} {self.address(d)} {self.expr(t, d)})"
        if k == 4:
            return f"(if {self.expr(I, d)} (then {self.statements(d)}) (else {self.statements(d)}))"
        if k == 5:  # a loop that always ends
            self.labels += 1
            name = f"$l{self.labels}"
            n = self.reserve(I)
            return (f"(local.set {n} (i32.const {r.randint(1, 6)})) (loop {name} {self.statements(d)} "
                    f"(local.set {n} (i32.sub (local.get {n}) (i32.const 1))) "
                    f"(br_if {name} (local.get {n})))")
        if k == 6:
            self.labels += 1
            name = f"$x{self.labels}"
            return f"(block {name} {self.statements(d)} (br_if {name} {self.expr(I, d)}) {self.statements(d)})"
        if k == 7 and r.random() < 0.1:
            return f"(if (i32.eqz {self.expr(I, d)}) (then (return {self.expr(self.result, d)})))"
        if k == 7 and r.random() < 0.02:
            return f"(if (i32.eqz {self.expr(I, d)}) (then (unreachable)))"
        return f"(drop {self.expr(t, d)})"

    def text(self):
        body = " ".join(self.statement(0) for _ in range(self.rng.randint(1, 6)))
        value = self.expr(self.result)
        params = " ".join(f"(param {p})" for p in self.params)
        local = " ".join(f"(local {t or self.hidden[i]})"
                         for i, t in enumerate(self.locals) if i >= len(self.params))
        return (f"(func $f{self.index} (type $t{self.index}) {params} (result {self.result}) "
                f"{local} {body} {value})")


BINARY_SAME = {I: ["i32.add", "i32.sub", "i32.xor"], L: ["i64.add", "i64.sub", "i64.xor"],
               F: ["f32.copysign"], D: ["f64.copysign"]}


def generate(rng):
    funcs, texts = [], []
    for i in range(rng.randint(4, 8)):
        params = [rng.choice(TYPES) for _ in range(rng.randint(0, 3))]
        f = Function(rng, i, params, rng.choice(TYPES), list(funcs))
        texts.append(f.text())
        funcs.append(f)
    types = "\n".join(
        f"(type $t{f.index} (func {' '.join(f'(param {p})' for p in f.params)} (result {f.result})))"
        for f in funcs)
    exports, names = [], []
    for f in funcs:
        for k in range(3):
            c = Function(rng, f.index, [], f.result, [])
            args = " ".join(c.const(p) for p in f.params)
            call = c.convert(f.result, L, f"(call {f.index} {args})")
            names.append(f"e{f.index}_{k}")
            exports.append(f'(func (export "{names[-1]}") (result i64) {call})')
    names.append("sum")
    exports.append("""(func (export "sum") (result i64) (local i32 i64)
      (loop (local.set 1 (i64.add (i64.mul (local.get 1) (i64.const 1099511628211))
                                  (i64.load (local.get 0))))
        (br_if 0 (i32.lt_u (local.tee 0 (i32.add (local.get 0) (i32.const 8))) (i32.const 65536))))
      (i64.add (local.get 1) (i64.add (global.get $gi64)
        (i64.add (i64.reinterpret_f64 (global.get $gf64))
          (i64.extend_i32_u (i32.add (global.get $gi32) (i32.reinterpret_f32 (global.get $gf32))))))))""")
    seed_data = "".join(f"\\{rng.getrandbits(8):02x}" for _ in range(256))
    wat = "\n".join(
        ["(module", types, "(memory 1 3)", f'(data (i32.const 0) "{seed_data}")',
         f"(table {len(funcs)} funcref)",
         f"(elem (i32.const 0) {' '.join(str(f.index) for f in funcs)})"]
        + [f"(global $g{t} (mut {t}) ({t}.const {v}))" for t, v in zip(TYPES, (7, -9, 1.5, -2.5))]
        + texts + exports + [")"])
    return wat, names


NODE = r"""
const fs = require('fs');
const out = [];
for (const [path, names] of JSON.parse(fs.readFileSync(0, 'utf8'))) {
  const inst = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync(path)));
  for (const n of names) {
    try { out.push('ok i64:' + BigInt.asUintN(64, inst.exports[n]()).toString()); }
    catch (e) { out.push('trap: ' + e.message); }
  }
}
console.log(out.join('\n'));
"""

TRAPS = [
    ("unreachable", ("unreachable",)),
    ("divide by zero", ("integer divide by zero", "divide by zero", "remainder by zero")),
    ("overflow", ("integer overflow", "divide result unrepresentable")),
    ("truncation", ("invalid conversion to integer", "float unrepresentable in integer range")),
    ("memory", ("out of bounds memory access", "memory access out of bounds")),
    ("table", ("undefined element", "table index is out of bounds", "invalid function")),
    ("exhaustion", ("call stack exhausted", "Maximum call stack size exceeded")),
    ("signature", ("indirect call type mismatch", "null function or function signature mismatch",
                   "function signature mismatch")),
]


def normal(reply):
    if not reply.startswith("trap: "):
        return reply
    for name, messages in TRAPS:
        if reply[6:] in messages:
            return name
    return reply


def same(a, b, text):
    x, y = normal(a), normal(b)
    if x == y:
        return True
    # V8 reports a failed truncation with one message; Pebble tells NaN and
    # range apart, and shares "integer overflow" with division.
    return {x, y} == {"overflow", "truncation"} and ".trunc_" in text


def main():
    if len(sys.argv) != 7:
        sys.exit(__doc__)
    pebble, wat2wasm, node, work = sys.argv[1:5]
    count, seed = int(sys.argv[5]), int(sys.argv[6])
    os.makedirs(work, exist_ok=True)
    rng = random.Random(seed)
    jobs, texts = [], []
    for i in range(count):
        wat, names = generate(rng)
        base = os.path.join(os.path.abspath(work), f"s{seed}-{i}")
        with open(base + ".wat", "w") as f:
            f.write(wat)
        subprocess.run([wat2wasm, base + ".wat", "-o", base + ".wasm"], check=True)
        jobs.append((base + ".wasm", names))
        texts.append(wat)
    v8 = subprocess.run([node, "-e", NODE], input=json.dumps(jobs), capture_output=True,
                        text=True, check=True).stdout.splitlines()
    tally = collections.Counter()
    at = bad = 0
    for (path, names), text in zip(jobs, texts):
        script = f"module - {path}\n" + "".join(f"invoke - x{n.encode().hex()}\n" for n in names)
        run = subprocess.run([pebble, "script"], input=script, capture_output=True, text=True,
                             timeout=120)
        replies = run.stdout.splitlines()
        want = v8[at:at + len(names)]
        at += len(names)
        diff = [(n, a, b) for n, a, b in zip(names, replies[1:], want) if not same(a, b, text)]
        for r in want:
            tally["returned" if r.startswith("ok") else normal(r)] += 1
        if run.returncode or replies[:1] != ["ok"] or len(replies) != len(names) + 1 or diff:
            bad += 1
            if bad <= 5:
                print(path, run.returncode, replies[:1], diff[:3], run.stderr[-1500:])
        else:
            os.remove(path)
            os.remove(path[:-5] + ".wat")
    print(f"{count} modules, {at} calls, {bad} modules disagree")
    print("  V8 outcomes:", dict(tally.most_common()))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
