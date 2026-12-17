// Telemetry-write -> published-score latency: fixed 100us sleep cadence vs busy-poll (pause) scorer.
// Needs >= 2 free cores (scorer + this thread); on a 1-core box the numbers are meaningless.
// usage: bench_latency [iterations=2000] [scorer_cpu=-1]
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include "engine.h"
#include "fake_xdp.h"

static int cmp(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return (x > y) - (x < y);
}
static void pct(const char *label, double *v, int n) {
  qsort(v, (size_t)n, sizeof(double), cmp);
  printf("  %-34s p50=%7.1f us  p99=%7.1f us  max=%8.1f us\n", label, v[n / 2], v[(int)(n * 0.99)], v[n - 1]);
}

static void run(const char *name, enum vm_wait_mode mode, int iters, int cpu) {
  struct vm_ingress *ing = aligned_alloc(64, (sizeof(*ing) + 63) & ~63UL);
  memset(ing, 0, sizeof(*ing));
  struct vm_cfg_store *cs = aligned_alloc(64, (sizeof(*cs) + 63) & ~63UL);
  struct vm_publisher *pub = aligned_alloc(64, (sizeof(*pub) + 63) & ~63UL);
  memset(pub, 0, sizeof(*pub));
  struct vm_cfg cfg;
  vm_cfg_defaults(&cfg);
  cfg.metrics_len = 2;
  cfg.node_timeout_ms = 100000;
  for (int m = 0; m < METRICS_CAP; m++) {
    cfg.min[m] = 0;
    cfg.max[m] = 1e6f;
  }
  vm_cfg_store_init(cs, &cfg);
  struct vm_runtime_opts o;
  vm_runtime_opts_default(&o);
  o.cpu = cpu;
  o.wait = mode;
  o.sleep_ns = 100000;
  o.min_publish_ns = 0;
  o.idle_park_ns = 1000000000; // never park while measuring
  struct vm_runtime rt;
  vm_runtime_start(&rt, ing, cs, pub, &o);
  float v[METRICS_CAP] = {10, 1};
  for (int n = 0; n < 64; n++) {
    v[0] = 10 + n * 0.1f;
    fake_xdp_write(ing, (uint32_t)n, v);
  }
  uint64_t until = vm_now_ns() + 300000000ULL;
  while (vm_now_ns() < until) {
    vm_cpu_relax();
  }

  double *up = malloc(sizeof(double) * (size_t)iters), *down = malloc(sizeof(double) * (size_t)iters);
  for (int i = 0; i < iters; i++) {
    for (int dir = 0; dir < 2; dir++) {
      v[0] = dir == 0 ? 1e9f : 10.0f; // 1e9 > max => breaker trips => score 0; 10 => eligible
      uint64_t t0 = vm_now_ns();
      while (!fake_xdp_write(ing, 0, v)) {
      }
      for (;;) {
        uint64_t cnt = __atomic_load_n(&pub->publish_count, __ATOMIC_ACQUIRE);
        float s = *(volatile float *)&pub->slots[cnt & SCORE_RING_MASK].scores[0];
        if (dir == 0 ? s == 0.0f : s > 0.0f) {
          break;
        }
        if (vm_now_ns() - t0 > 100000000ULL) {
          break;
        }
      }
      (dir == 0 ? down : up)[i] = (double)(vm_now_ns() - t0) * 1e-3;
      uint64_t wait = vm_now_ns() + 300000;
      while (vm_now_ns() < wait) {
        vm_cpu_relax(); // inter-arrival gap
      }
    }
  }
  printf("%s\n", name);
  pct("node trips breaker (score -> 0)", down, iters);
  pct("node recovers (score -> >0)", up, iters);
  vm_runtime_stop(&rt);
  free(ing);
  free(cs);
  free(pub);
  free(up);
  free(down);
}

int main(int argc, char **argv) {
  int iters = argc > 1 ? atoi(argv[1]) : 2000;
  int cpu = argc > 2 ? atoi(argv[2]) : -1;
  run("sleep 100us cadence (timerslack=1)", VM_WAIT_SLEEP, iters, cpu);
  run("busy-poll with pause", VM_WAIT_SPIN, iters, cpu);
  return 0;
}
