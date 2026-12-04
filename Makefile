CC ?= cc
CFLAGS ?= -std=c11 -O2 -g -Wall -Wextra -Wpedantic -Wconversion -Werror
SAN = -fsanitize=address,undefined -fno-sanitize-recover=all
BUILD ?= build
# Directory made by tools/fetch-testsuite.sh
TESTSUITE ?= $(BUILD)/cache/testsuite-json
ITERATIONS ?= 200000
SEED ?= 1

LIB = src/decode.c src/validate.c src/exec.c
HDR = src/module.h src/validate.h src/exec.h src/file.h
CLI = src/main.c src/script.c
LDLIBS = -lm

all: $(BUILD)/pebble

$(BUILD)/pebble: $(CLI) src/script.h $(LIB) $(HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(CLI) $(LIB) $(LDLIBS)

$(BUILD)/pebble-san: $(CLI) src/script.h $(LIB) $(HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -o $@ $(CLI) $(LIB) $(LDLIBS)

$(BUILD)/mutate: tests/mutate.c $(LIB) $(HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -o $@ tests/mutate.c $(LIB) $(LDLIBS)

test: $(BUILD)/pebble-san
	python3 tools/run-spec-tests.py $(BUILD)/pebble-san $(TESTSUITE)

fuzz: $(BUILD)/mutate
	$(BUILD)/mutate $(ITERATIONS) $(SEED) $(TESTSUITE)/*.wasm

clean:
	rm -rf $(BUILD)

.PHONY: all test fuzz clean
