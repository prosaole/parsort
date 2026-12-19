# Convenience wrapper around CMake:  make && make test
BUILD    ?= build
TYPE     ?= Release
JOBS     ?= $(shell nproc 2>/dev/null || echo 2)
PARSORT  := $(BUILD)/parsort

# Test C, C.UTF-8 and any da_DK / en_US UTF-8 locales installed on this machine.
LOCALES  ?= $(shell { echo C; echo C.UTF-8; locale -a 2>/dev/null | grep -iE '^(da_DK|en_US)\.utf-?8$$'; } | paste -sd, -)
TESTMODE ?= full
BENCH_MB ?= 50
MEM      ?=

.PHONY: bench-ext bench-fast test-scaling upload debug-info all test test-quick test-locales locales bench clean

# Locales compiled privately with localedef (no root needed), used via LOCPATH.
LOCDIR   := $(CURDIR)/$(BUILD)/locale

all:
	cmake -S . -B $(BUILD) -DCMAKE_BUILD_TYPE=$(TYPE)
	cmake --build $(BUILD) -j$(JOBS)
	ln -sf $(PARSORT) parsort

test: all
	LOCALES=$(LOCALES) test/run-diff.sh $(PARSORT) $(TESTMODE)
	test/scaling.sh $(PARSORT)

# Scaling regression test (P=1 vs P=2 phase times; skipped on 1 CPU)
test-scaling: all
	test/scaling.sh $(PARSORT)

test-quick: all
	LOCALES=$(LOCALES) test/run-diff.sh $(PARSORT) quick

locales:
	mkdir -p $(LOCDIR)
	for l in en_US da_DK; do \
	  [ -d $(LOCDIR)/$$l.UTF-8 ] || localedef -i $$l -f UTF-8 $(LOCDIR)/$$l.UTF-8 || true; \
	done

# Test with private en_US/da_DK locales (both GNU sort and parsort see LOCPATH).
test-locales: all locales
	LOCPATH=$(LOCDIR) LOCALES=C,C.UTF-8,en_US.UTF-8,da_DK.UTF-8 test/run-diff.sh $(PARSORT) $(TESTMODE)

debug-info: all
	scripts/debug-info.sh $(PARSORT)

bench-fast: all
	BENCH_CONCURRENT=1 MEM=$(MEM) bench/bench.sh $(PARSORT) $(BENCH_MB)

# external sort path (data > -S): uncompressed and with zstd/gzip if installed
bench-ext: all
	BENCH_CONCURRENT=1 OUT=bench-results-ext.csv MEM=$(or $(MEM),64M) KINDS="random20 urls" LOCALES=C bench/bench.sh $(PARSORT) $(BENCH_MB)
	for c in zstd gzip; do command -v $$c >/dev/null || continue; \
	  BENCH_CONCURRENT=1 BENCH_COMPRESS=$$c OUT=bench-results-$$c.csv PHASES=bench-results-$$c-phases.txt \
	  MEM=$(or $(MEM),64M) KINDS="random20 urls" LOCALES=C bench/bench.sh $(PARSORT) $(BENCH_MB) || exit 1; done

bench: all
	MEM=$(MEM) bench/bench.sh $(PARSORT) $(BENCH_MB)

clean:
	rm -rf $(BUILD) parsort

# Build debug info and upload it to branch debug-uploads on origin (needs push access)
upload: debug-info
	scripts/upload.sh
