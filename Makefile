# TIRE (Telemetry-Informed Routing Engine) build. `make help` lists targets.
CC      ?= gcc
CLANG   ?= clang
MACH    := $(shell uname -m)
BPFARCH := $(shell echo $(MACH) | sed 's/x86_64/x86/;s/aarch64/arm64/')
B       = build
PREFIX ?= /usr/local
RESULTS?= results
WITH_XDP ?= 1        # 0: build without libbpf (external ingest only)

WARN    = -Wall -Wextra -Wno-misleading-indentation
CFLAGS ?= -O3 -march=native
COMMON  = -std=gnu11 $(WARN) -pthread -Isrc -Iinclude
BPFFLAGS = -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_$(BPFARCH) -Isrc -I/usr/include/$(MACH)-linux-gnu
HDRS    = $(wildcard src/*.h include/*.h)

LIB_SRC = src/api.c src/scorer.c src/lb.c
ifeq ($(WITH_XDP),1)
LIB_SRC += src/xdp_loader.c
LIB_LDLIBS = -lbpf
else
LIB_SRC += src/xdp_stub.c
LIB_LDLIBS =
endif
LIB_OBJ = $(patsubst src/%.c,$(B)/obj/%.o,$(LIB_SRC))

all: lib $(B)/tired $(if $(filter 1,$(WITH_XDP)),$(B)/xdp.o)   ## library, daemon, XDP object
$(B) $(B)/obj:; mkdir -p $@

# ---- library (opaque C ABI: only TIRE_API symbols are exported) -------------------------------------------
$(B)/obj/%.o: src/%.c $(HDRS) | $(B)/obj
	$(CC) $(CFLAGS) $(COMMON) -fPIC -fvisibility=hidden -c $< -o $@
lib: $(B)/libtire.a $(B)/libtire.so   ## static + shared library
$(B)/libtire.a: $(LIB_OBJ)
	ar rcs $@ $^
$(B)/libtire.so.1: $(LIB_OBJ)
	$(CC) -shared -o $@ $^ $(LIB_LDLIBS) -lm -pthread -Wl,-soname,libtire.so.1
$(B)/libtire.so: $(B)/libtire.so.1
	ln -sf libtire.so.1 $@
$(B)/xdp.o: src/xdp.c src/shared.h | $(B)
	$(CLANG) $(BPFFLAGS) -c $< -o $@
$(B)/tired: cmd/tired.c $(B)/libtire.so | $(B)
	$(CC) $(CFLAGS) $(COMMON) cmd/tired.c -L$(B) -ltire -Wl,-rpath,'$$ORIGIN' -o $@

install: all   ## PREFIX=/usr/local
	install -d $(DESTDIR)$(PREFIX)/include $(DESTDIR)$(PREFIX)/lib $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/share/tire $(DESTDIR)$(PREFIX)/lib/pkgconfig
	install -m 644 include/tire.h $(DESTDIR)$(PREFIX)/include/tire.h
	install -m 644 $(B)/libtire.a $(DESTDIR)$(PREFIX)/lib/libtire.a
	install -m 755 $(B)/libtire.so.1 $(DESTDIR)$(PREFIX)/lib/libtire.so.1
	ln -sf libtire.so.1 $(DESTDIR)$(PREFIX)/lib/libtire.so
	install -m 755 $(B)/tired $(DESTDIR)$(PREFIX)/bin/tired
	if [ -f $(B)/xdp.o ]; then install -m 644 $(B)/xdp.o $(DESTDIR)$(PREFIX)/share/tire/xdp.o; fi
	printf 'prefix=$(PREFIX)\nName: tire\nDescription: Telemetry-Informed Routing Engine\nVersion: 1.0.0\nLibs: -L$${prefix}/lib -ltire\nCflags: -I$${prefix}/include\n' > $(DESTDIR)$(PREFIX)/lib/pkgconfig/tire.pc

# ---- tests --------------------------------------------------------------------------------------------------
# Kernel/engine tests link the library sources directly (internal headers) and are built once per compile-time SIMD tier.
HAS512 := $(shell grep -qw avx512f /proc/cpuinfo 2>/dev/null && echo 1)
HAS2   := $(shell grep -qw avx2 /proc/cpuinfo 2>/dev/null && grep -qw fma /proc/cpuinfo && echo 1)
TIERS   = scalar
FLAGS_scalar = -DTIRE_FORCE_SCALAR
FLAGS_avx2   = -mavx2 -mfma
FLAGS_avx512 = -mavx512f -mavx2 -mfma
ifeq ($(HAS2),1)
TIERS  += avx2
endif
ifeq ($(HAS512),1)
TIERS  += avx512
endif
TF       = -O2 $(COMMON) -Itests
TEST_LIB = src/api.c src/scorer.c src/lb.c src/xdp_stub.c
CORR     = score e2e oracle lb api

define TIER_RULES
$(B)/test_score_$(1):  tests/correctness/test_score.c  $(HDRS) | $(B)
	$(CC) $(TF) $(2) $$< -lm -o $$@
$(B)/test_e2e_$(1):    tests/correctness/test_e2e.c    $(TEST_LIB) $(HDRS) | $(B)
	$(CC) $(TF) $(2) tests/correctness/test_e2e.c $(TEST_LIB) -lm -o $$@
$(B)/test_oracle_$(1): tests/correctness/test_oracle.c $(TEST_LIB) $(HDRS) | $(B)
	$(CC) $(TF) $(2) tests/correctness/test_oracle.c $(TEST_LIB) -lm -o $$@
$(B)/test_lb_$(1):     tests/correctness/test_lb.c     $(TEST_LIB) $(HDRS) | $(B)
	$(CC) $(TF) $(2) tests/correctness/test_lb.c $(TEST_LIB) -lm -o $$@
$(B)/test_api_$(1):    tests/correctness/test_api.c    $(TEST_LIB) $(HDRS) | $(B)
	$(CC) $(TF) $(2) tests/correctness/test_api.c $(TEST_LIB) -lm -o $$@
endef
$(foreach t,$(TIERS),$(eval $(call TIER_RULES,$(t),$(FLAGS_$(t)))))

define RUN_RULE
test-$(1): $(foreach t,$(TIERS),$(B)/test_$(1)_$(t))
	@set -e; for t in $(foreach t,$(TIERS),$(B)/test_$(1)_$(t)); do echo "== $$$$t"; ./$$$$t; done
endef
$(foreach c,$(CORR),$(eval $(call RUN_RULE,$(c))))

test: $(foreach c,$(CORR),test-$(c)) lint   ## all correctness tests on every SIMD tier + style lint
test-neon: | $(B)   ## scoring kernels on aarch64 NEON via qemu-user (needs aarch64-linux-gnu-gcc + qemu-aarch64)
	aarch64-linux-gnu-gcc $(TF) -static tests/correctness/test_score.c -lm -o $(B)/test_score_neon
	qemu-aarch64 $(B)/test_score_neon

# ---- benchmarks (each writes a tidy CSV into $(RESULTS)/ ; see `make report`) -------------------------------------
BFLAGS = -O3 -march=native $(COMMON) -Itests -Wno-unused-function
$(RESULTS):; mkdir -p $@
$(B)/bench_ingest:  tests/bench/bench_ingest.c $(HDRS) | $(B)
	$(CC) $(BFLAGS) $< -lm -o $@
$(B)/bench_latency: tests/bench/bench_latency.c $(TEST_LIB) $(HDRS) | $(B)
	$(CC) $(BFLAGS) tests/bench/bench_latency.c $(TEST_LIB) -lm -o $@
$(B)/bench_lb:      tests/bench/bench_lb.c src/lb.c $(HDRS) | $(B)
	$(CC) $(BFLAGS) tests/bench/bench_lb.c src/lb.c -lm -o $@
$(B)/bench_quality: tests/bench/bench_quality.c src/scorer.c src/lb.c tests/sim/sim.h $(HDRS) | $(B)
	$(CC) $(BFLAGS) tests/bench/bench_quality.c src/scorer.c src/lb.c -lm -o $@
$(B)/telemetry_sender: tools/telemetry_sender.c src/shared.h | $(B)
	$(CC) -O2 -Wall -Isrc $< -lm -o $@

NCPU := $(shell nproc 2>/dev/null || echo 1)
WRITERS_DEFAULT := $(if $(filter 1,$(NCPU)),1,$(shell echo $$(( $(NCPU) - 1 ))))
bench-ingest: $(B)/bench_ingest $(RESULTS)    ## ingest protocol A/B                 (WRITERS=ncpu-1 HOT=64 SECS=2)
	./$< $(or $(WRITERS),$(WRITERS_DEFAULT)) $(or $(HOT),64) $(or $(SECS),2) $(RESULTS)/ingest.csv
bench-latency: $(B)/bench_latency $(RESULTS)  ## telemetry->score latency, spin vs sleep (>=2 free cores; ITERS=2000 CPU=-1)
	./$< $(or $(ITERS),2000) $(or $(CPU),-1) $(RESULTS)/latency.csv
bench-lb: $(B)/bench_lb $(RESULTS)            ## ns/ticket per strategy             (THREADS=1 SECS=1)
	./$< $(or $(THREADS),1) $(or $(SECS),1) $(RESULTS)/lb.csv
bench-quality: $(B)/bench_quality $(RESULTS)  ## simulated cluster vs industry baselines (SEEDS=1 SWEEP=none|report|clients|rho|all QUICK=1)
	./$< $(if $(QUICK),--quick) --seeds $(or $(SEEDS),1) --sweep $(or $(SWEEP),none) --csv $(RESULTS)/quality$(if $(filter-out none,$(SWEEP)),_$(SWEEP)).csv $(if $(SCENARIO),--scenario $(SCENARIO)) $(if $(CLIENTS),--clients $(CLIENTS)) $(if $(NODES),--nodes $(NODES))
bench: bench-lb bench-quality bench-ingest
examples: $(B)/frontend_loop                  ## minimal Router frontend using the public API
$(B)/frontend_loop: examples/frontend_loop.c $(B)/libtire.so | $(B)
	$(CC) $(CFLAGS) $(COMMON) $< -L$(B) -ltire -Wl,-rpath,'$$ORIGIN' -o $@
tools: $(B)/telemetry_sender                  ## UDP telemetry generator for the real XDP path

report:                                       ## run everything quick-but-multi-seed, then build graphs + report.md from the CSVs
	$(MAKE) bench-lb SECS=0.5
	$(MAKE) bench-quality SEEDS=$(or $(SEEDS),5) SWEEP=all QUICK=$(or $(QUICK),1)
	$(MAKE) bench-ingest SECS=1
	python3 tools/report.py $(RESULTS)
report-only:                                  ## rebuild graphs + report.md from existing CSVs in $(RESULTS)/
	python3 tools/report.py $(RESULTS)

# ---- style -------------------------------------------------------------------------------------------------------
SRCS = $(shell find src include cmd tests tools examples -name '*.c' -o -name '*.h')
format:                                       ## apply .clang-format (braces everywhere, one statement per line)
	clang-format -i $(SRCS)
lint:                                         ## fail on multiple statements/declarators per line or brace-less control flow
	python3 tools/lint_style.py $(SRCS)

clean:; rm -rf $(B)
help:
	@grep -E '^[a-zA-Z_-]+:.*##' $(MAKEFILE_LIST) | sed 's/:.*##/\t/' | sort
.PHONY: examples all lib install test test-neon $(foreach c,$(CORR),test-$(c)) bench bench-ingest bench-latency bench-lb bench-quality tools report report-only format lint clean help
