// Telemetry-write -> published-score latency through the PUBLIC API, for the busy-poll and fixed-sleep scorer.
// Each sample: toggle one node across its circuit breaker and time how long until the published score reflects it.
// Needs >= 2 free cores (scorer + this thread); on a 1-core box the numbers are meaningless.
// usage: bench_latency [iterations=2000] [scorer_cpu=-1] [csv-file]     csv: mode,event,iteration,latency_us
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "util.h"
#include "tire.h"

static int cmp(const void *a, const void *b) {
  double x = *(const double *)a;
  double y = *(const double *)b;
  return (x > y) - (x < y);
}

static void summarize(const char *label, double *v, int n) {
  double sorted[1];
  (void)sorted;
  double *c = malloc(sizeof(double) * (size_t)n);
  memcpy(c, v, sizeof(double) * (size_t)n);
  qsort(c, (size_t)n, sizeof(double), cmp);
  printf("  %-34s p50=%7.1f us  p99=%7.1f us  max=%8.1f us\n", label, c[n / 2], c[(int)(n * 0.99)], c[n - 1]);
  free(c);
}

static void run(const char *name, enum tire_wait_mode mode, int iters, int cpu, FILE *csv) {
  struct tire_config cfg;
  tire_config_default(&cfg);
  cfg.metrics_len = 2;
  cfg.node_timeout_ms = 100000;
  for (int m = 0; m < TIRE_MAX_METRICS; m++) {
    cfg.min[m] = 0;
    cfg.max[m] = 1e6f;
  }
  struct tire_options o;
  tire_options_default(&o);
  o.ingest = TIRE_INGEST_EXTERNAL;
  o.scorer_cpu = cpu;
  o.wait = mode;
  o.sleep_ns = 100000;
  o.min_publish_ns = 0;
  o.idle_park_ns = 1000000000; // never park while measuring
  o.initial_config = &cfg;
  tire_engine_t *ctx = NULL;
  if (tire_open(&o, &ctx) != TIRE_OK) {
    fprintf(stderr, "tire_open failed\n");
    exit(2);
  }
  uint16_t gen = tire_schema_generation(ctx);
  float v[TIRE_MAX_METRICS] = {10, 1};
  for (int n = 0; n < 64; n++) {
    v[0] = 10 + (float)n * 0.1f;
    tire_ingest(ctx, (uint16_t)n, gen, v, 2);
  }
  uint64_t until = tire_now_ns() + 400000000ULL;
  while (tire_now_ns() < until) {
    tire_cpu_relax();
  }
  float scores[TIRE_MAX_NODES];
  double *up = malloc(sizeof(double) * (size_t)iters);
  double *down = malloc(sizeof(double) * (size_t)iters);
  for (int i = 0; i < iters; i++) {
    for (int dir = 0; dir < 2; dir++) {
      v[0] = dir == 0 ? 1e9f : 10.0f; // 1e9 > max => breaker trips => score 0; 10 => eligible
      uint64_t t0 = tire_now_ns();
      while (tire_ingest(ctx, 0, gen, v, 2) != TIRE_OK) {
      }
      for (;;) {
        tire_get_scores(ctx, scores, NULL, NULL);
        if (dir == 0 ? scores[0] == 0.0f : scores[0] > 0.0f) {
          break;
        }
        if (tire_now_ns() - t0 > 100000000ULL) {
          break;
        }
      }
      double us = (double)(tire_now_ns() - t0) * 1e-3;
      (dir == 0 ? down : up)[i] = us;
      if (csv != NULL) {
        fprintf(csv, "%s,%s,%d,%.2f\n", name, dir == 0 ? "trip" : "recover", i, us);
      }
      uint64_t wait = tire_now_ns() + 300000;
      while (tire_now_ns() < wait) {
        tire_cpu_relax();
      }
    }
  }
  printf("%s\n", name);
  summarize("node trips breaker (score -> 0)", down, iters);
  summarize("node recovers (score -> >0)", up, iters);
  tire_close(ctx);
  free(up);
  free(down);
}

int main(int argc, char **argv) {
  int iters = argc > 1 ? atoi(argv[1]) : 2000;
  int cpu = argc > 2 ? atoi(argv[2]) : -1;
  FILE *csv = argc > 3 ? fopen(argv[3], "w") : NULL;
  if (csv != NULL) {
    fprintf(csv, "mode,event,iteration,latency_us\n");
  }
  run("sleep-100us", TIRE_WAIT_SLEEP, iters, cpu, csv);
  run("busy-poll", TIRE_WAIT_SPIN, iters, cpu, csv);
  if (csv != NULL) {
    fclose(csv);
  }
  return 0;
}
