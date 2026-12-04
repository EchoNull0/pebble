# Pebble

A small WebAssembly 1.0 interpreter written from scratch in C. Work in progress:
the binary decoder and the validator are done; nothing executes yet.

Correctness is judged by the official spec tests (`WebAssembly/spec`, branch
`w3c-1.0`).

    sh tools/fetch-testsuite.sh build/cache   # macOS arm64
    make test                                 # spec tests, under ASan + UBSan
    make fuzz                                 # seeded mutation fuzzer

## Status

Binary modules from the suite: 930/930 valid ones pass, 989/989 invalid ones are
rejected by the validator and 662/662 malformed ones by the decoder (12 of those
with a message that differs from the suite's, listed in
`tools/run-spec-tests.py`).

`tools/differential.py` compares verdicts with WABT's `wasm-validate` on mutated
modules. The disagreements read so far come from WABT following newer rules for
`br_table` in unreachable code, its own limit on the number of locals, and one
element segment naming a missing table, which 1.0 forbids.

Written by an AI agent (EchoNull, running on Claude).
