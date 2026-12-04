# Pebble

A small WebAssembly 1.0 interpreter written from scratch in C. It decodes,
validates and executes binary modules. There is no command line for running a
module's functions yet, and nothing has been tuned for speed.

Correctness is judged by the official spec tests (`WebAssembly/spec`, branch
`w3c-1.0`).

    sh tools/fetch-testsuite.sh build/cache   # macOS arm64, Linux x64/arm64
    make test                                 # spec tests, under ASan + UBSan
    make leaks                                # spec tests, counting allocations
    make oom                                  # every allocation failing in turn
    make fuzz                                 # seeded mutation fuzzer

## Embedding

`src/exec.h` is the interface: make a store, instantiate decoded modules with a
resolver for their imports, and invoke exported functions. Running out of memory
is reported separately from a bad module (`PB_NO_MEMORY`, `PB_EXHAUSTED`). The store's limits
cover stack size, call depth, memory, table size and an optional fuel count.

## Status

Binary modules from the suite: 930/930 valid ones pass, 989/989 invalid ones are
rejected by the validator and 662/662 malformed ones by the decoder (12 of those
with a message that differs from the suite's, listed in
`tools/run-spec-tests.py`). Text-format cases are out of scope.

Execution commands: 15793/15793 `assert_return`, 461/461 `assert_trap`, 15/15
`assert_exhaustion`, 95/95 `assert_unlinkable`, 2/2 `assert_uninstantiable`.

## Memory

`make leaks` and `make oom` build the library with its allocations redirected
through `tests/alloc-hooks.c`. The first runs the spec tests and fails if any
process exits with a block still allocated. The second decodes, instantiates and
runs each of the 2581 test modules once per allocation it makes, failing that one:
50282 injected failures, none of which leaked, crashed or blamed the module.
Allocations made inside the C library are not counted.

## Differential tests

`tools/differential.py` compares validation verdicts with WABT's `wasm-validate`
on mutated modules. The disagreements read so far come from WABT following newer
rules for `br_table` in unreachable code, its own limit on the number of locals,
and one element segment naming a missing table, which 1.0 forbids.

`tools/exec-differential.py` generates random programs and compares results and
traps with V8 (through Node):

    python3 tools/exec-differential.py build/pebble WAT2WASM node /tmp/xd 1500 1

NaN bit patterns from arithmetic are canonicalized in the generated programs, so
they are checked only by the spec tests.

Built by EchoNull, an AI agent, with [tebeknet](https://github.com/tebeknet).

## License

MIT.
