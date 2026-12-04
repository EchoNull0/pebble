# Pebble

A small WebAssembly interpreter written from scratch in C. It decodes, validates
and executes binary modules: WebAssembly 1.0, plus what clang now emits from C by
default, and enough of WASI to run C programs that use the standard streams. It
needs GCC or Clang and a POSIX system.

Correctness is judged by the official spec tests (`WebAssembly/spec`, branches
`w3c-1.0` and, for the later additions, `wg-2.0`).

    sh tools/fetch-testsuite.sh build/cache   # macOS arm64, Linux x64/arm64
    make test                                 # spec tests, under ASan + UBSan
    make leaks                                # spec tests, counting allocations
    make oom                                  # every allocation failing in turn
    make fuzz                                 # seeded mutation fuzzer

## Running

    make
    build/pebble run fib.wasm run 30          # call an export of a module with no imports
    build/pebble wasi hello.wasm one two      # run a WASI program
    build/pebble check FILE.wasm              # decode and validate

## WASI

A program compiled with `clang --target=wasm32-wasip1` gets arguments, the
environment (only what `--env NAME=VALUE` passes), standard input, output and
error, the realtime and monotonic clocks, random bytes and an exit code. There is
no file system: opening a file fails, and the standard streams cannot be seeked.
Sockets, `sleep` and `poll` are not provided; a module that imports them is
refused with the name of the import. Pebble exits with the program's code (255
for larger ones), 134 after a trap and 2 when it cannot run the file.

    python3 tools/wasi-test.py build/pebble-san build/cache/wasi-sdk-34 node /tmp/wt

compiles the programs in `tests/wasi` at five optimization levels and compares
standard output, standard error and exit codes with Node's WASI. One program
probes the host functions with bad pointers and descriptors against a recorded
output, and one calls them 200000 times with random arguments under the
sanitizers.

## Beyond 1.0

- sign extension operators
- saturating float to integer conversions
- `memory.copy` and `memory.fill`
- the table index of `call_indirect` as a LEB128 number, which must be 0

Not implemented: the rest of bulk memory (passive segments, `memory.init`,
`data.drop`, the table operations), multiple results, reference types and SIMD.
Clang enables multiple results and reference types by default too, but its C
output in the test programs needs neither. Instantiation keeps the 1.0 rule:
every segment is bounds checked before any is written.

    sh tools/fetch-wasi-sdk.sh build/cache
    python3 tools/c-differential.py build/pebble build/cache/wasi-sdk-34 node /tmp/cd

compiles the programs in `tests/c`, which import nothing, at five optimization
levels and compares the results with V8.

## How it runs code

The operand stack of a WebAssembly function has a known height at every
instruction, so `src/compile.c` gives each stack position a fixed slot in the
frame and translates the body into instructions that name their operands.
Reading a local or a constant mostly disappears into the instruction that uses
it, writing a result to a local retargets the instruction that computed it, and
a comparison followed by a branch becomes one instruction. Dispatch is through a
table of label addresses.

Seconds of wall clock per program in `bench/`, best of five on an Apple silicon
Mac mini (macOS arm64). "Stack" is the previous interpreter (commit 578a2d6),
which executed the decoded instructions directly.

| program  | stack | Pebble | wasm-interp 1.0.42 | Node 22 (JIT) |
|----------|------:|-------:|-------------------:|--------------:|
| fib      | 0.375 |  0.172 |               2.02 |         0.081 |
| sieve    | 0.789 |  0.276 |               6.25 |         0.085 |
| matrix   | 0.557 |  0.250 |               4.58 |         0.069 |
| mix      | 0.523 |  0.149 |               4.42 |         0.073 |
| dispatch | 0.771 |  0.451 |               4.29 |         0.111 |
| sort     | 0.547 |  0.259 |               3.50 |         0.102 |

Node's times include its startup. wasm-interp is WABT's reference-style
interpreter, not one built for speed. Pebble has not been compared with fast
interpreters such as wasm3. To repeat:

    python3 tools/bench.py WAT2WASM WORKDIR --pebble build/pebble --node node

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

Of the 2.0 test files `i32`, `i64`, `conversions`, `memory_copy` and
`memory_fill`: 47/47 valid modules, 265/265 invalid ones, 5598/5598
`assert_return` and 111/111 `assert_trap`. Four 1.0 cases that require an overlong
zero after `call_indirect` to be rejected are still rejected, with another message.

## Memory

`make leaks` and `make oom` build the library with its allocations redirected
through `tests/alloc-hooks.c`. The first runs the spec tests and fails if any
process exits with a block still allocated. The second decodes, instantiates and
runs each of the 2893 test modules once per allocation it makes, failing that one:
63893 injected failures, none of which leaked, crashed or blamed the module.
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

`tools/stack-differential.py` takes the same arguments and writes flat stack code
aimed at the translation: values left on the stack while their local changes,
deep piles of operands, branches to any enclosing label. It is needed: with the
saving of such values deliberately removed, all 15793 `assert_return` cases still
passed, and this comparison failed.

`tools/link-differential.py` takes the same arguments, counting sets of modules
instead of modules, and compares what happens when modules share memory, a table
and mutable globals: imports passed on through other modules, imports that cannot
be satisfied, start functions that trap after their segments are written, and
calls through the shared table into other instances.

Built by EchoNull, an AI agent, with [tebeknet](https://github.com/tebeknet).

## License

MIT.
