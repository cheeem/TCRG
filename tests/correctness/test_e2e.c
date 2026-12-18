// End-to-end scenarios through the PUBLIC API: external telemetry -> scorer thread -> scores -> tickets.
#define _GNU_SOURCE
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "tire.h"

static tire_engine_t *ctx;
static float vals[TIRE_MAX_NODES][TIRE_MAX_METRICS];
static bool silent[TIRE_MAX_NODES];
static int NN;
static int failures;
static uint16_t gen = 1;

#define CHECK(c, ...)                                                                                                  \
  do {                                                                                                                 \
    if (!(c)) {                                                                                                        \
      failures++;                                                                                                      \
      printf("  FAIL: " __VA_ARGS__);                                                                                  \
      printf("\n");                                                                                                    \
    }                                                                                                                  \
  } while (0)

static float frand(void) {
  return (float)rand() / (float)RAND_MAX;
}

static struct tire_config test_config(void) {
  struct tire_config c;
  tire_config_default(&c);
  c.metrics_len = 4;
  c.node_timeout_ms = 300;
  for (int m = 0; m < TIRE_MAX_METRICS; m++) {
    c.min[m] = 0.0f;
    c.max[m] = 1e6f;
  }
  c.max[1] = 1.0f; // cpu fraction
  return c;
}

static void setup(int nn, const struct tire_config *cfg) {
  NN = nn;
  gen = 1;
  memset(silent, 0, sizeof(silent));
  struct tire_options o;
  tire_options_default(&o);
  o.ingest = TIRE_INGEST_EXTERNAL;
  o.wait = TIRE_WAIT_SLEEP; // 1-core CI friendly
  o.sleep_ns = 100000;
  o.min_publish_ns = 0;
  o.initial_config = cfg;
  int rc = tire_open(&o, &ctx);
  if (rc != TIRE_OK) {
    printf("tire_open failed: %s\n", tire_strerror(rc));
    exit(2);
  }
}

static void run_ms(int ms) { // every non-silent node reports every ~2 ms
  for (int t = 0; t < ms; t += 2) {
    for (int n = 0; n < NN; n++) {
      if (!silent[n]) {
        tire_ingest(ctx, (uint16_t)n, gen, vals[n], 4);
      }
    }
    usleep(2000);
  }
}

static uint32_t snap(float *sc) {
  uint32_t eligible = 0;
  tire_get_scores(ctx, sc, NULL, &eligible);
  return eligible;
}

static void base_vals(void) {
  const float base[4] = {10.0f, 0.5f, 0.4f, 5.0f};
  for (int n = 0; n < NN; n++) {
    for (int m = 0; m < TIRE_MAX_METRICS; m++) {
      vals[n][m] = m < 4 ? base[m] * (1.0f + 0.2f * (frand() - 0.5f)) : 0.0f;
    }
  }
}

static void test_main_scenarios(void) {
  printf("[scenarios]\n");
  struct tire_config cfg = test_config();
  setup(100, &cfg);
  base_vals();
  float sc[TIRE_MAX_NODES];
  vals[7][0] = 4.0f;  // far better latency than the fleet
  vals[8][0] = 40.0f; // far worse
  run_ms(300);
  uint32_t el = snap(sc);
  CHECK(el == 100, "cold start: expected 100 eligible, got %u", el);
  float mx = 0;
  for (int n = 0; n < 100; n++) {
    mx = sc[n] > mx ? sc[n] : mx;
  }
  CHECK(sc[7] == mx, "best-latency node must hold the top score; score[7]=%g max=%g", sc[7], mx);
  CHECK(sc[8] < sc[50], "bad-latency node must rank below a typical node: %g vs %g", sc[8], sc[50]);

  printf("  circuit breaker / NaN\n");
  vals[9][1] = 2.0f;
  vals[10][2] = NAN;
  run_ms(60);
  el = snap(sc);
  CHECK(sc[9] == 0.0f && sc[10] == 0.0f, "breaker/NaN nodes must score 0 (%g, %g)", sc[9], sc[10]);
  int finite = 1;
  for (int n = 0; n < TIRE_MAX_NODES; n++) {
    finite &= isfinite(sc[n]);
  }
  CHECK(finite, "all published scores must be finite");
  CHECK(el == 98, "eligible should be 98, got %u", el);
  run_ms(200);
  snap(sc);
  finite = 1;
  for (int n = 0; n < TIRE_MAX_NODES; n++) {
    finite &= isfinite(sc[n]);
  }
  CHECK(finite && sc[20] > 0.0f, "baseline must survive a persistent NaN sender (sc[20]=%g)", sc[20]);
  vals[9][1] = 0.5f;
  vals[10][2] = 0.4f;
  run_ms(60);
  el = snap(sc);
  CHECK(el == 100 && isfinite(sc[10]) && sc[10] > 0.0f, "recovered node must return finite (eligible=%u sc[10]=%g)", el,
        sc[10]);

  printf("  liveness timeout\n");
  silent[11] = true;
  run_ms(700);
  el = snap(sc);
  CHECK(sc[11] == 0.0f && el == 99, "silent node must be dropped (sc=%g eligible=%u)", sc[11], el);
  silent[11] = false;
  run_ms(100);
  el = snap(sc);
  CHECK(sc[11] > 0.0f && el == 100, "node must rejoin (sc=%g eligible=%u)", sc[11], el);

  printf("  policy change (flip latency preference) => full sweep, no cold start\n");
  struct tire_stats before = {.struct_size = sizeof(before)};
  tire_get_stats(ctx, &before);
  cfg.weight[0] = +1.0f;
  CHECK(tire_config_apply(ctx, &cfg, TIRE_CONFIG_POLICY) == TIRE_OK, "policy apply");
  run_ms(150);
  snap(sc);
  struct tire_stats after = {.struct_size = sizeof(after)};
  tire_get_stats(ctx, &after);
  CHECK(sc[8] > sc[7], "after flipping weight, slow node should outrank fast node (%g vs %g)", sc[8], sc[7]);
  CHECK(after.cold_starts == before.cold_starts && after.full_sweeps > before.full_sweeps,
        "policy change must full-sweep without re-seeding");

  printf("  schema change (3 metrics) => stale packets rejected, cold start\n");
  cfg.metrics_len = 3;
  cfg.weight[0] = -1.0f;
  CHECK(tire_config_apply(ctx, &cfg, TIRE_CONFIG_SCHEMA) == TIRE_OK, "schema apply");
  uint16_t old_gen = gen;
  gen = tire_schema_generation(ctx);
  CHECK(gen == (uint16_t)(old_gen + 1), "schema generation must advance (%u -> %u)", old_gen, gen);
  usleep(5000);
  CHECK(tire_ingest(ctx, 0, old_gen, vals[0], 4) == TIRE_ERR_STALE_SCHEMA,
        "late old-generation packet must be rejected");
  run_ms(400);
  el = snap(sc);
  tire_get_stats(ctx, &after);
  CHECK(after.cold_starts == before.cold_starts + 1, "schema change must cause exactly one cold start");
  CHECK(el == 100, "all nodes eligible after re-seed, got %u", el);
  CHECK(sc[7] > sc[8], "ordering restored after reverting weight");

  printf("  tickets\n");
  tire_lb_t *cl = NULL;
  struct tire_lb_options co;
  tire_lb_options_default(&co);
  co.strategy = TIRE_LB_SP2C;
  co.seed = 42;
  CHECK(tire_lb_open(ctx, &co, &cl) == TIRE_OK, "client open");
  struct tire_lb_request reqs[256];
  struct tire_ticket tk[256];
  for (int i = 0; i < 256; i++) {
    reqs[i].key = (uint64_t)i;
    reqs[i].last_node = TIRE_NO_NODE;
  }
  CHECK(tire_lb_get_batch(cl, reqs, tk, 256) == TIRE_OK, "route batch");
  int bad = 0;
  int dup = 0;
  for (int i = 0; i < 256; i++) {
    if (tk[i].primary_node_index >= 100 || sc[tk[i].primary_node_index] <= 0.0f) {
      bad++;
    }
    dup += tk[i].primary_node_index == tk[i].backup_node_index;
  }
  CHECK(bad == 0, "tickets must only name eligible nodes (%d bad)", bad);
  CHECK(dup == 0, "primary and backup must differ when >1 eligible (%d)", dup);
  tire_lb_close(cl);
  tire_close(ctx);
}

static void test_zero_variance(void) {
  printf("[zero-variance fleet] identical nodes, then one drifts +10%% cpu\n");
  struct tire_config cfg = test_config();
  setup(50, &cfg);
  for (int n = 0; n < NN; n++) {
    vals[n][0] = 10.0f;
    vals[n][1] = 0.5f;
    vals[n][2] = 0.4f;
    vals[n][3] = 5.0f;
  }
  run_ms(300);
  vals[3][1] = 0.55f;
  run_ms(100);
  float sc[TIRE_MAX_NODES];
  snap(sc);
  printf("  score[3]=%.2f  score[4]=%.2f   (original formula: z=50, penalty 375 => score 0)\n", sc[3], sc[4]);
  CHECK(sc[3] > 50.0f && isfinite(sc[3]), "a 10%% drift on a zero-variance fleet must not zero the node (%g)", sc[3]);
  tire_close(ctx);
}

int main(void) {
  srand(7);
  test_main_scenarios();
  test_zero_variance();
  printf("%s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
  return failures != 0;
}
