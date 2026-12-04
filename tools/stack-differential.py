#!/usr/bin/env python3
"""Compare Pebble with V8 on random instruction sequences.

usage: stack-differential.py PEBBLE WAT2WASM NODE WORKDIR MODULES SEED

exec-differential.py builds expression trees. This one writes flat stack code,
which reaches what the translation to slots has to get right: values left on the
stack while their local is overwritten, deep stacks of unread locals and
constants, branches to any enclosing label that leave operands behind, and
unreachable code. Everything is integer arithmetic, and nothing traps.
"""
import importlib.util
import json
import os
import random
import subprocess
import sys

spec = importlib.util.spec_from_file_location(
    "exec_differential", os.path.join(os.path.dirname(os.path.abspath(__file__)), "exec-differential.py"))
base = importlib.util.module_from_spec(spec)
spec.loader.exec_module(base)

I, L = "i32", "i64"
ARITH = "add sub mul and or xor shl shr_s shr_u rotl rotr".split()
COMPARE = "eq ne lt_s lt_u gt_s gt_u le_s le_u ge_s ge_u".split()
CONSTS = [0, 1, 2, 3, 8, 31, 63, 255, -1, -2, 0x7fffffff, -0x80000000,
          0x80000000, 0xffffffff, 0x100000000, -0x80000001, 0x123456789abcdef]
LOCALS = [I, I, I, L, L]


class Function:
    def __init__(self, rng, index, params, result, earlier):
        self.rng, self.index = rng, index
        self.params, self.result, self.earlier = params, result, earlier
        self.locals = list(params) + LOCALS
        self.counters = []
        self.code = []
        self.budget = rng.randint(30, 400)
        self.greedy = rng.random()  # how much it likes to pile up operands

    def emit(self, text):
        self.code.append(text)
        self.budget -= 1

    def local(self, t):
        return self.rng.choice([i for i, x in enumerate(self.locals) if x == t])

    def const(self, t):
        v = self.rng.choice(CONSTS) if self.rng.random() < 0.8 else self.rng.getrandbits(64)
        self.emit(f"{t}.const {v & ((1 << (32 if t == I else 64)) - 1)}")

    def value(self, t):
        k = self.rng.randrange(10)
        if k < 6:
            self.emit(f"local.get {self.local(t)}")
        elif k < 9:
            self.const(t)
        else:
            self.emit(f"global.get {0 if t == I else 1}")

    def finish(self, stack, height, result):
        """Leaves exactly the result above height."""
        keep = None
        if result:
            if len(stack) > height and stack[-1] == result:
                keep = self.reserve(result)
                self.emit(f"local.set {keep}")
                stack.pop()
        while len(stack) > height:
            self.emit("drop")
            stack.pop()
        if result:
            if keep is None:
                self.value(result)
            else:
                self.emit(f"local.get {keep}")
            stack.append(result)

    def reserve(self, t):
        self.locals.append("!" + t)  # out of reach of local()
        return len(self.locals) - 1

    def condition(self, stack, fresh=False):
        """Emits an i32 to branch on, possibly one already on the stack."""
        if not fresh and len(stack) > self.labels[-1][2] and stack[-1] == I and self.rng.random() < 0.7:
            stack.pop()
            return
        t = self.rng.choice((I, L))
        if self.rng.random() < 0.6:
            self.value(t)
            self.value(t)
            self.emit(f"{t}.{self.rng.choice(COMPARE)}")
        else:
            self.value(I)
            if self.rng.random() < 0.5:
                self.emit("i32.eqz")

    def targets(self, carried):
        """Depths of the forward labels that take the given type."""
        n = len(self.labels)
        return [n - 1 - i for i, (kind, t, _, _) in enumerate(self.labels)
                if kind != "loop" and t == carried]

    def dead(self):
        for _ in range(self.rng.choice((0, 0, 1, 4))):
            self.emit(self.rng.choice((
                "nop", "i32.add drop", "drop", "local.set 0" if self.locals[0] == I else "nop",
                "block i32.const 1 br_if 0 end", "i32.const 1 if i64.const 2 drop else end",
                "unreachable", "br 0" if self.labels[-1][1] is None else "unreachable")))

    def sequence(self, stack, depth):
        """Instructions of the innermost frame. Returns True if it ends dead."""
        r = self.rng
        height = self.labels[-1][2]
        for _ in range(r.randint(1, 40)):
            if self.budget <= 0:
                break
            above = len(stack) - height
            k = r.randrange(100)
            if k < 20 + 25 * self.greedy or above == 0 and k < 60:
                t = r.choice((I, L))
                self.value(t)
                stack.append(t)
            elif k < 55:
                if above >= 2 and stack[-1] == stack[-2]:
                    t = stack.pop()
                    op = r.choice(ARITH + COMPARE)
                    stack[-1] = I if op in COMPARE else t
                    self.emit(f"{t}.{op}")
                elif above >= 1:
                    t = stack[-1]
                    self.value(t)
                    op = r.choice(ARITH + COMPARE)
                    stack[-1] = I if op in COMPARE else t
                    self.emit(f"{t}.{op}")
            elif k < 63 and above:
                t = stack[-1]
                if r.random() < 0.5:
                    self.emit(f"local.set {self.local(t)}")
                    stack.pop()
                else:
                    self.emit(f"local.tee {self.local(t)}")
            elif k < 66 and above:
                t = stack[-1]
                op = r.choice(("eqz", "clz", "popcnt", "other", "extend8_s", "extend16_s"))
                if op == "other":
                    self.emit("i64.extend_i32_s" if t == I else "i32.wrap_i64")
                    stack[-1] = L if t == I else I
                else:
                    self.emit(f"{t}.{op}")
                    stack[-1] = I if op == "eqz" else t
            elif k < 68 and above:
                t = stack[-1]
                self.value(t)
                self.condition(stack, fresh=True)
                self.emit("select")
            elif k < 70 and above:
                self.emit("drop")
                stack.pop()
            elif k < 73:
                t = r.choice((I, L))
                if r.random() < 0.4:
                    self.value(t)
                    self.emit(f"global.set {0 if t == I else 1}")
                elif r.random() < 0.3:  # three operands, from wherever they are
                    for position, mask in enumerate((1023, 1023, 15)):  # the second may be an address
                        if position == 0 and above and stack[-1] == I and r.random() < 0.5:
                            stack.pop()
                        else:
                            self.value(I)
                        self.emit(f"i32.const {mask} i32.and")
                    self.emit(r.choice(("memory.copy", "memory.fill")))
                else:
                    self.value(I)
                    self.emit("i32.const 1020 i32.and")
                    if r.random() < 0.5:
                        self.value(t)
                        self.emit(f"{t}.store offset={r.choice((0, 3, 8))}")
                    else:
                        self.emit(f"{t}.load offset={r.choice((0, 3, 8))}")
                        stack.append(t)
            elif k < 85 and depth < 6:
                self.block(stack, depth)
            elif k < 90:  # br_if
                d = r.randrange(len(self.labels))
                kind, t, _, counter = self.labels[-1 - d]
                if kind == "loop":
                    self.emit(f"local.get {counter} i32.const 1 i32.sub local.tee {counter} "
                              f"i32.const 0 i32.gt_s br_if {d}")
                    continue
                if t and not (above and stack[-1] == t):
                    self.value(t)
                    stack.append(t)
                self.condition(stack, fresh=t is not None)
                self.emit(f"br_if {d}")
            elif k < 93 and self.earlier:
                f = r.choice(self.earlier)
                for p in f.params:
                    self.value(p)
                if r.random() < 0.5:
                    self.emit(f"call {f.index}")
                else:
                    self.emit(f"i32.const {f.index} call_indirect (type {f.index})")
                stack.append(f.result)
            elif k < 95 and r.random() < 0.6:  # leave the frame
                kind = r.choice(("br", "br_table", "return"))
                if kind == "return":
                    self.value(self.result)
                    self.emit("return")
                else:
                    carried = r.choice([t for k_, t, _, _ in self.labels if k_ != "loop"])
                    found = self.targets(carried)
                    index = None
                    if kind == "br_table":
                        self.value(I)
                        self.emit("i32.const 7 i32.and")
                        index = self.reserve(I)
                        self.emit(f"local.set {index}")
                    if carried:
                        self.value(carried)
                    if kind == "br":
                        self.emit(f"br {r.choice(found)}")
                    else:
                        labels = " ".join(str(r.choice(found)) for _ in range(r.randint(1, 7)))
                        self.emit(f"local.get {index} br_table {labels}")
                self.dead()
                return True
        return False

    def block(self, stack, depth):
        r = self.rng
        kind = r.choice(("block", "block", "if", "loop"))
        result = r.choice((None, I, L))
        counter = None
        if kind == "loop":
            counter = self.reserve(I)
            self.emit(f"i32.const {r.randint(1, 4)} local.set {counter}")
        if kind == "if":
            self.condition(stack)
        text = f" (result {result})" if result else ""
        self.emit(kind + text)
        height = len(stack)
        arms = 1
        if kind == "if" and (result or r.random() < 0.5):
            arms = 2
        for arm in range(arms):
            if arm:
                self.emit("else")
            self.labels.append((kind, result, height, counter))
            if self.sequence(stack, depth + 1):
                del stack[height:]
                if result:
                    stack.append(result)
            else:
                self.finish(stack, height, result)
            self.labels.pop()
            if arm + 1 < arms:
                del stack[height:]
        self.emit("end")

    def text(self):
        self.labels = [("body", self.result, 0, None)]
        stack = []
        if not self.sequence(stack, 0):
            # Fold whatever is left into the result, so that all of it counts.
            self.emit("global.get 1")
            while stack:
                t = stack.pop()
                spill = self.reserve(L)
                self.emit(f"local.set {spill}")
                if t == I:
                    self.emit("i64.extend_i32_u")
                self.emit(f"i64.const 31 i64.rotl local.get {spill} i64.add")
            self.emit("global.set 1")
            self.value(self.result)
        params = " ".join(f"(param {p})" for p in self.params)
        local = " ".join(f"(local {t.lstrip('!')})" for t in self.locals[len(self.params):])
        return (f"(func (type {self.index}) {params} (result {self.result}) {local}\n  "
                + "\n  ".join(self.code) + ")")


def generate(rng):
    funcs, texts = [], []
    for i in range(rng.randint(3, 6)):
        params = [rng.choice((I, L)) for _ in range(rng.randint(0, 3))]
        f = Function(rng, i, params, rng.choice((I, L)), list(funcs))
        texts.append(f.text())
        funcs.append(f)
    types = [f"(type (func {' '.join(f'(param {p})' for p in f.params)} (result {f.result})))"
             for f in funcs]
    exports, names = [], []
    for f in funcs:
        for k in range(3):
            args = " ".join(f"(i{p[1:]}.const {rng.choice(CONSTS[:12])})" for p in f.params)
            call = f"(call {f.index} {args})"
            if f.result == I:
                call = f"(i64.extend_i32_u {call})"
            names.append(f"e{f.index}_{k}")
            exports.append(f'(func (export "{names[-1]}") (result i64) {call})')
    names.append("sum")
    exports.append("""(func (export "sum") (result i64) (local i32 i64)
      (loop (local.set 1 (i64.add (i64.mul (local.get 1) (i64.const 1099511628211))
                                  (i64.load (local.get 0))))
        (br_if 0 (i32.lt_u (local.tee 0 (i32.add (local.get 0) (i32.const 8))) (i32.const 1040))))
      (i64.add (local.get 1) (i64.add (global.get 1) (i64.extend_i32_u (global.get 0)))))""")
    wat = "\n".join(
        ["(module"] + types + ["(memory 1)", f"(table {len(funcs)} funcref)",
                               f"(elem (i32.const 0) {' '.join(str(f.index) for f in funcs)})",
                               "(global (mut i32) (i32.const 7))", "(global (mut i64) (i64.const -9))"]
        + texts + exports + [")"])
    return wat, names


def main():
    if len(sys.argv) != 7:
        sys.exit(__doc__)
    pebble, wat2wasm, node, work = sys.argv[1:5]
    count, seed = int(sys.argv[5]), int(sys.argv[6])
    os.makedirs(work, exist_ok=True)
    rng = random.Random(seed)
    jobs = []
    for i in range(count):
        wat, names = generate(rng)
        path = os.path.join(os.path.abspath(work), f"t{seed}-{i}")
        with open(path + ".wat", "w") as f:
            f.write(wat)
        subprocess.run([wat2wasm, path + ".wat", "-o", path + ".wasm"], check=True)
        jobs.append((path + ".wasm", names))
    v8 = subprocess.run([node, "-e", base.NODE], input=json.dumps(jobs), capture_output=True,
                        text=True, check=True).stdout.splitlines()
    at = bad = returned = 0
    for path, names in jobs:
        script = f"module - {path}\n" + "".join(f"invoke - x{n.encode().hex()}\n" for n in names)
        run = subprocess.run([pebble, "script"], input=script, capture_output=True, text=True,
                             timeout=120)
        replies = run.stdout.splitlines()
        want = v8[at:at + len(names)]
        at += len(names)
        returned += sum(r.startswith("ok") for r in want)
        diff = [(n, a, b) for n, a, b in zip(names, replies[1:], want) if a != b]
        if run.returncode or replies[:1] != ["ok"] or len(replies) != len(names) + 1 or diff:
            bad += 1
            if bad <= 5:
                print(path, run.returncode, replies[:1], diff[:3], run.stderr[-1500:])
        else:
            os.remove(path)
            os.remove(path[:-5] + ".wat")
    print(f"{count} modules, {at} calls ({returned} returned in V8), {bad} modules disagree")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
