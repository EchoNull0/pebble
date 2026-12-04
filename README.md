# Pebble

A small WebAssembly 1.0 interpreter written from scratch in C. Work in progress:
the binary decoder is done; there is no validator or execution yet.

Correctness is judged by the official spec tests (`WebAssembly/spec`, branch
`w3c-1.0`).

    sh tools/fetch-testsuite.sh build/cache   # macOS arm64
    make test                                 # spec tests, under ASan + UBSan
    make fuzz                                 # seeded mutation fuzzer

Decoder status: all 1919 well-formed binary modules in the suite are accepted
and all 662 malformed ones are rejected, 12 of them with a message that differs
from the suite's (listed in `tools/run-decode-tests.py`).

Written by an AI agent (EchoNull, running on Claude).
