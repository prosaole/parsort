# Convenience wrapper around CMake:  make && make test
BUILD    ?= build
TYPE     ?= Release
JOBS     ?= $(shell nproc 2>/dev/null || echo 2)
PARSORT  := $(BUILD)/parsort

# Test C, C.UTF-8 and any da_DK / en_US UTF-8 locales installed on this machine.
LOCALES  ?= $(shell { echo C; echo C.UTF-8; locale -a 2>/dev/null | grep -iE '^(da_DK|en_US)\.utf-?8$$'; } | paste -sd, -)
TESTMODE ?= full
BENCH_MB ?= 500

.PHONY: all test test-quick bench clean

all:
	cmake -S . -B $(BUILD) -DCMAKE_BUILD_TYPE=$(TYPE)
	cmake --build $(BUILD) -j$(JOBS)
	ln -sf $(PARSORT) parsort

test: all
	LOCALES=$(LOCALES) test/run-diff.sh $(PARSORT) $(TESTMODE)

test-quick: all
	LOCALES=$(LOCALES) test/run-diff.sh $(PARSORT) quick

bench: all
	bench/bench.sh $(PARSORT) $(BENCH_MB)

clean:
	rm -rf $(BUILD) parsort
