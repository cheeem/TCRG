# VeloMatrix build. `make help` lists targets.
CC      ?= gcc
CLANG   ?= clang
MACH    := $(shell uname -m)
BPFARCH := $(shell echo $(MACH) | sed 's/x86_64/x86/;s/aarch64/arm64/')
B       = build

STRATS  = sp2c p2c greedy random rr wrr wrand wrdv
STRAT  ?= sp2c
UP      = $(shell echo $(1) | tr a-z A-Z)

WARN    = -Wall -Wextra -Wno-misleading-indentation
CFLAGS ?= -O3 -march=native -std=gnu11 $(WARN) -pthread -Isrc
BPFFLAGS = -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_$(BPFARCH) -Isrc -I/usr/include/$(MACH)-linux-gnu
TF      = -O2 -std=gnu11 $(WARN) -pthread -Isrc -Itests
HDRS    = $(wildcard src/*.h)
ENGINE  = src/engine.c src/router.c

all: $(B)/xdp.o $(B)/velomatrix
$(B):; mkdir -p $(B)

# ---- production binary: routing strategy fixed at compile time ------------------------------------------
$(B)/xdp.o: src/xdp.c src/shared.h | $(B)
	$(CLANG) $(BPFFLAGS) -c $< -o $@
$(B)/velomatrix: src/main.c $(ENGINE) $(HDRS) | $(B)
	$(CC) $(CFLAGS) -DVM_STRATEGY=VM_STRAT_$(call UP,$(STRAT)) src/main.c $(ENGINE) -lbpf -lm -o $@
$(B)/velomatrix-%: src/main.c $(ENGINE) $(HDRS) | $(B)
	$(CC) $(CFLAGS) -DVM_STRATEGY=VM_STRAT_$(call UP,$*) src/main.c $(ENGINE) -lbpf -lm -o $@
strategies: $(foreach s,$(STRATS),$(B)/velomatrix-$(s))   ## one binary per strategy (paper A/B builds)

# ---- correctness tests, once per compile-time SIMD tier the host supports -----------------------------------
HAS512 := $(shell grep -qw avx512f /proc/cpuinfo 2>/dev/null && echo 1)
HAS2   := $(shell grep -qw avx2 /proc/cpuinfo 2>/dev/null && grep -qw fma /proc/cpuinfo && echo 1)
TIERS   = scalar
FLAGS_scalar = -DVM_FORCE_SCALAR
FLAGS_avx2   = -mavx2 -mfma
FLAGS_avx512 = -mavx512f -mavx2 -mfma
ifeq ($(HAS2),1)
TIERS  += avx2
endif
ifeq ($(HAS512),1)
TIERS  += avx512
endif
CORR    = score engine oracle router

define TIER_RULES
$(B)/test_score_$(1):  tests/correctness/test_score.c  $(HDRS) | $(B)
	$(CC) $(TF) $(2) $$< -lm -o $$@
$(B)/test_engine_$(1): tests/correctness/test_engine.c $(ENGINE) $(HDRS) tests/common/fake_xdp.h | $(B)
	$(CC) $(TF) $(2) tests/correctness/test_engine.c $(ENGINE) -lm -o $$@
$(B)/test_oracle_$(1): tests/correctness/test_oracle.c $(ENGINE) $(HDRS) tests/common/fake_xdp.h | $(B)
	$(CC) $(TF) $(2) tests/correctness/test_oracle.c $(ENGINE) -lm -o $$@
$(B)/test_router_$(1): tests/correctness/test_router.c $(ENGINE) $(HDRS) | $(B)
	$(CC) $(TF) $(2) tests/correctness/test_router.c $(ENGINE) -lm -o $$@
endef
$(foreach t,$(TIERS),$(eval $(call TIER_RULES,$(t),$(FLAGS_$(t)))))

define RUN_RULE
test-$(1): $(foreach t,$(TIERS),$(B)/test_$(1)_$(t))
	@set -e; for t in $(foreach t,$(TIERS),$(B)/test_$(1)_$(t)); do echo "== $$$$t"; ./$$$$t; done
endef
$(foreach c,$(CORR),$(eval $(call RUN_RULE,$(c))))

test: test-score test-engine test-oracle test-router lint   ## all correctness tests, every SIMD tier, + style lint

test-neon: | $(B)   ## scoring kernels on aarch64 NEON via qemu-user (needs aarch64-linux-gnu-gcc + qemu-aarch64)
	aarch64-linux-gnu-gcc $(TF) -static tests/correctness/test_score.c -lm -o $(B)/test_score_neon
	qemu-aarch64 $(B)/test_score_neon

# ---- benchmarks ------------------------------------------------------------------------------------------
BFLAGS = -O3 -march=native -std=gnu11 $(WARN) -pthread -Isrc -Itests -Wno-unused-function
$(B)/bench_ingest:  tests/bench/bench_ingest.c $(HDRS) | $(B)
	$(CC) $(BFLAGS) $< -lm -o $@
$(B)/bench_latency: tests/bench/bench_latency.c $(ENGINE) $(HDRS) tests/common/fake_xdp.h | $(B)
	$(CC) $(BFLAGS) tests/bench/bench_latency.c $(ENGINE) -lm -o $@
$(B)/bench_router:  tests/bench/bench_router.c src/router.c $(HDRS) | $(B)
	$(CC) $(BFLAGS) tests/bench/bench_router.c src/router.c -lm -o $@
$(B)/bench_quality: tests/bench/bench_quality.c $(ENGINE) $(HDRS) tests/sim/sim.h tests/common/fake_xdp.h | $(B)
	$(CC) $(BFLAGS) -DVM_FORCE_CUM tests/bench/bench_quality.c $(ENGINE) -lm -o $@
$(B)/telemetry_sender: tools/telemetry_sender.c src/shared.h | $(B)
	$(CC) -O2 -Wall -Isrc $< -lm -o $@

bench-ingest: $(B)/bench_ingest      ## ingest protocol A/B: original vs CAS vs new layout   (WRITERS=4 HOT=64 SECS=2)
	./$< $(or $(WRITERS),4) $(or $(HOT),64) $(or $(SECS),2)
bench-latency: $(B)/bench_latency    ## telemetry->score latency, sleep vs spin (needs >= 2 free cores)
	./$< $(or $(ITERS),2000) $(or $(CPU),-1)
bench-router: $(B)/bench_router      ## ns/ticket per strategy               (THREADS=1 SECS=1)
	./$< $(or $(THREADS),1) $(or $(SECS),1)
bench-quality: $(B)/bench_quality    ## simulated cluster: strategies vs industry baselines (QUICK=1 for short runs, CSV=file)
	./$< $(if $(QUICK),--quick) $(if $(CSV),--csv $(CSV)) $(if $(SCENARIO),--scenario $(SCENARIO)) $(if $(CLIENTS),--clients $(CLIENTS)) $(if $(NODES),--nodes $(NODES))
bench: bench-router bench-quality bench-ingest
tools: $(B)/telemetry_sender          ## UDP telemetry generator for the real XDP path

# ---- style ---------------------------------------------------------------------------------------------------
SRCS = $(shell find src tests tools -name '*.c' -o -name '*.h')
format:                              ## apply .clang-format (braces everywhere, one statement per line)
	clang-format -i $(SRCS)
lint:                                ## fail on multiple statements/declarators per line or brace-less control flow
	python3 tools/lint_style.py $(SRCS)

clean:; rm -rf $(B)
help:
	@grep -E '^[a-zA-Z_-]+:.*##' $(MAKEFILE_LIST) | sed 's/:.*##/\t/' | sort
.PHONY: all strategies test test-neon test-score test-engine test-oracle test-router bench bench-ingest bench-latency bench-router bench-quality tools format lint clean help
