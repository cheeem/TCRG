CC      ?= gcc
CLANG   ?= clang
MACH    := $(shell uname -m)
BPFARCH := $(shell echo $(MACH) | sed 's/x86_64/x86/;s/aarch64/arm64/')
CFLAGS  ?= -O3 -march=native -std=gnu11 -Wall -Wextra -Wno-misleading-indentation -pthread -Isrc
BPFFLAGS = -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_$(BPFARCH) -Isrc -I/usr/include/$(MACH)-linux-gnu
B       = build

all: $(B)/xdp.o $(B)/velomatrix
$(B):; mkdir -p $(B)

$(B)/xdp.o: src/xdp.c src/shared.h | $(B)
	$(CLANG) $(BPFFLAGS) -c $< -o $@
$(B)/velomatrix: src/main.c src/engine.c src/*.h | $(B)
	$(CC) $(CFLAGS) src/main.c src/engine.c -lbpf -lm -o $@

# ---- tests: build the scorer once per compile-time SIMD tier the host supports ----
HAS512 := $(shell grep -qw avx512f /proc/cpuinfo 2>/dev/null && echo 1)
HAS2   := $(shell grep -qw avx2 /proc/cpuinfo 2>/dev/null && grep -qw fma /proc/cpuinfo && echo 1)
T = $(B)/test_score_scalar $(B)/test_engine_scalar
ifeq ($(HAS2),1)
T += $(B)/test_score_avx2 $(B)/test_engine_avx2
endif
ifeq ($(HAS512),1)
T += $(B)/test_score_avx512 $(B)/test_engine_avx512
endif
TF = -O2 -std=gnu11 -Wall -Wextra -Wno-misleading-indentation -pthread -Isrc -Itests
$(B)/test_score_scalar: tests/test_score.c src/*.h | $(B); $(CC) $(TF) -DVM_FORCE_SCALAR $< -lm -o $@
$(B)/test_score_avx2:   tests/test_score.c src/*.h | $(B); $(CC) $(TF) -mavx2 -mfma $< -lm -o $@
$(B)/test_score_avx512: tests/test_score.c src/*.h | $(B); $(CC) $(TF) -mavx512f -mavx2 -mfma $< -lm -o $@
$(B)/test_engine_scalar: tests/test_engine.c src/engine.c src/*.h tests/fake_xdp.h | $(B); $(CC) $(TF) -DVM_FORCE_SCALAR tests/test_engine.c src/engine.c -lm -o $@
$(B)/test_engine_avx2:   tests/test_engine.c src/engine.c src/*.h tests/fake_xdp.h | $(B); $(CC) $(TF) -mavx2 -mfma tests/test_engine.c src/engine.c -lm -o $@
$(B)/test_engine_avx512: tests/test_engine.c src/engine.c src/*.h tests/fake_xdp.h | $(B); $(CC) $(TF) -mavx512f -mavx2 -mfma tests/test_engine.c src/engine.c -lm -o $@
test: $(T); @set -e; for t in $(T); do echo "== $$t"; ./$$t; done

# ---- NEON check (cross-compile + qemu-user) ----
test-neon: | $(B)
	aarch64-linux-gnu-gcc $(TF) -static tests/test_score.c -lm -o $(B)/test_score_neon
	qemu-aarch64 $(B)/test_score_neon

# ---- benchmarks ----
bench: $(B)/bench_ingest $(B)/bench_latency
$(B)/bench_ingest:  bench/bench_ingest.c src/*.h | $(B); $(CC) $(TF) -O3 -march=native $< -lm -o $@
$(B)/bench_latency: bench/bench_latency.c src/engine.c src/*.h tests/fake_xdp.h | $(B); $(CC) $(TF) -O3 -march=native bench/bench_latency.c src/engine.c -lm -o $@

clean:; rm -rf $(B)
.PHONY: all test test-neon bench clean
