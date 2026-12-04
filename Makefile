CC ?= cc
CFLAGS ?= -std=c11 -O2 -g -Wall -Wextra -Wpedantic -Wconversion -Werror
SAN = -fsanitize=address,undefined -fno-sanitize-recover=all
BUILD ?= build
# Directory made by tools/fetch-testsuite.sh
TESTSUITE ?= $(BUILD)/cache/testsuite-json
TESTSUITE2 ?= $(TESTSUITE)/../testsuite2-json
ITERATIONS ?= 200000
SEED ?= 1

LIB = src/decode.c src/validate.c src/compile.c src/exec.c src/wasi.c
HDR = src/module.h src/validate.h src/compile.h src/exec.h src/wasi.h src/file.h
CLI = src/main.c src/run.c src/script.c
LDLIBS = -lm

all: $(BUILD)/pebble

$(BUILD)/pebble: $(CLI) src/run.h src/script.h $(LIB) $(HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(CLI) $(LIB) $(LDLIBS)

$(BUILD)/pebble-san: $(CLI) src/run.h src/script.h $(LIB) $(HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -o $@ $(CLI) $(LIB) $(LDLIBS)

$(BUILD)/mutate: tests/mutate.c $(LIB) $(HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -o $@ tests/mutate.c $(LIB) $(LDLIBS)

# The forced include comes before wasi.c can ask for POSIX itself.
HOOKS = -D_POSIX_C_SOURCE=200809L -include tests/alloc-hooks.h tests/alloc-hooks.c
HOOKDEP = tests/alloc-hooks.h tests/alloc-hooks.c

$(BUILD)/pebble-alloc: $(CLI) src/run.h src/script.h $(LIB) $(HDR) $(HOOKDEP)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -o $@ $(HOOKS) $(CLI) $(LIB) $(LDLIBS)

$(BUILD)/oom: tests/oom.c $(LIB) $(HDR) $(HOOKDEP)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -o $@ $(HOOKS) tests/oom.c $(LIB) $(LDLIBS)

# The spec tests again, failing on any block left allocated at exit.
leaks: $(BUILD)/pebble-alloc
	python3 tools/run-spec-tests.py $(BUILD)/pebble-alloc $(TESTSUITE)
	python3 tools/run-spec-tests.py $(BUILD)/pebble-alloc $(TESTSUITE2)

# Every allocation of every test module failing in turn.
oom: $(BUILD)/oom
	$(BUILD)/oom $(TESTSUITE)/*.wasm $(TESTSUITE2)/*.wasm

test: $(BUILD)/pebble-san
	python3 tools/run-spec-tests.py $(BUILD)/pebble-san $(TESTSUITE)
	python3 tools/run-spec-tests.py $(BUILD)/pebble-san $(TESTSUITE2)

fuzz: $(BUILD)/mutate
	$(BUILD)/mutate $(ITERATIONS) $(SEED) $(TESTSUITE)/*.wasm $(TESTSUITE2)/*.wasm

clean:
	rm -rf $(BUILD)

.PHONY: all test leaks oom fuzz clean
