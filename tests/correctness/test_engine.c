// End-to-end engine tests: fake XDP writer -> scorer thread -> publisher ring -> ticket API.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "engine.h"
#include "score.h"
#include "common/fake_xdp.h"
#include "router_algos.h"

static struct vm_ingress *ing;
static struct vm_cfg_store *cs;
static struct vm_score_publisher *pub;
static struct vm_runtime rt;
static float vals[NODES_CAP][METRICS_CAP];
static bool silent[NODES_CAP];
static int NN;
static int failures;
static uint16_t cur_gen = 1;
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

static void setup(int nn, struct vm_cfg *cfg) {
  NN = nn;
  cur_gen = 1;
  memset(silent, 0, sizeof(silent));
  ing = aligned_alloc(64, (sizeof(*ing) + 63) & ~63UL);
  memset(ing, 0, sizeof(*ing));
  cs = aligned_alloc(64, (sizeof(*cs) + 63) & ~63UL);
  pub = aligned_alloc(64, (sizeof(*pub) + 63) & ~63UL);
  memset(pub, 0, sizeof(*pub));
  vm_cfg_store_init(cs, cfg);
  struct vm_runtime_opts o;
  vm_runtime_opts_default(&o);
  o.wait = VM_WAIT_SLEEP;
  o.sleep_ns = 100000;
  o.min_publish_ns = 0; // 1-core CI friendly
  if (vm_runtime_start(&rt, ing, cs, pub, &o)) {
    perror("start");
    exit(2);
  }
}
static void teardown(void) {
  vm_runtime_stop(&rt);
  free(ing);
  free(cs);
  free(pub);
}

static void run_ms(int ms) { // keep every non-silent node reporting every ~2 ms
  for (int t = 0; t < ms; t += 2) {
    for (int n = 0; n < NN; n++) {
      if (!silent[n]) {
        fake_xdp_write(ing, (uint32_t)n, cur_gen, vals[n]);
      }
    }
    usleep(2000);
  }
}
static uint32_t snap(float *sc) {
  uint32_t a;
  return vm_score_copy(pub, sc, &a);
}
static void base_vals(void) {
  const float base[4] = {10.0f, 0.5f, 0.4f, 5.0f};
  for (int n = 0; n < NN; n++) {
    for (int m = 0; m < METRICS_CAP; m++) {
      vals[n][m] = m < 4 ? base[m] * (1.0f + 0.2f * (frand() - 0.5f)) : 0.0f;
    }
  }
}
static struct vm_cfg test_cfg(void) {
  struct vm_cfg c;
  vm_cfg_defaults(&c);
  c.metrics_len = 4;
  c.node_timeout_ms = 300;
  for (int m = 0; m < METRICS_CAP; m++) {
    c.min[m] = 0.0f;
    c.max[m] = 1e6f;
  }
  c.max[1] = 1.0f; // cpu fraction
  return c;
}

static void test_main_scenarios(void) {
  printf("[scenarios] kernel tier: %s\n", VM_SIMD_NAME);
  struct vm_cfg cfg = test_cfg();
  setup(100, &cfg);
  base_vals();
  float sc[NODES_CAP];
  vals[7][0] = 4.0f;  // far better latency than the fleet
  vals[8][0] = 40.0f; // far worse
  run_ms(200);
  uint32_t el = snap(sc);
  CHECK(el == 100, "cold start: expected 100 eligible, got %u", el);
  float mx = 0;
  for (int n = 0; n < 100; n++) {
    if (sc[n] > mx) {
      mx = sc[n];
    }
  }
  CHECK(sc[7] == mx, "best-latency node must hold the top score (one-sided penalty); score[7]=%g max=%g", sc[7], mx);
  CHECK(sc[8] < sc[50], "bad-latency node must rank below a typical node: %g vs %g", sc[8], sc[50]);

  printf("  circuit breaker / NaN\n");
  vals[9][1] = 2.0f;
  vals[10][2] = NAN;
  run_ms(60);
  el = snap(sc);
  CHECK(sc[9] == 0.0f && sc[10] == 0.0f, "breaker/NaN nodes must score 0 (%g, %g)", sc[9], sc[10]);
  int finite = 1;
  for (int n = 0; n < NODES_CAP; n++) {
    finite &= isfinite(sc[n]);
  }
  CHECK(finite, "all published scores must be finite (NaN telemetry poisoned something)");
  CHECK(el == 98, "eligible should be 98, got %u", el);
  run_ms(200); // several baseline epochs with the NaN node still sending
  snap(sc);
  finite = 1;
  for (int n = 0; n < NODES_CAP; n++) {
    finite &= isfinite(sc[n]);
  }
  CHECK(finite && sc[20] > 0.0f, "baseline must survive persistent NaN sender (sc[20]=%g)", sc[20]);
  vals[9][1] = 0.5f;
  vals[10][2] = 0.4f; // recover
  run_ms(60);
  el = snap(sc);
  CHECK(el == 100 && isfinite(sc[10]) && sc[10] > 0.0f, "recovered node must come back finite (eligible=%u sc[10]=%g)",
        el, sc[10]);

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
  uint64_t cold0 = rt.engine->st_cold_starts;
  uint64_t sweeps0 = rt.engine->st_full_sweeps;
  cfg.weight[0] = +1.0f;
  vm_cfg_publish(cs, &cfg, VM_CFG_POLICY);
  run_ms(150);
  snap(sc);
  CHECK(sc[8] > sc[7], "after flipping weight, slow node should now outrank fast node (%g vs %g)", sc[8], sc[7]);
  CHECK(rt.engine->st_cold_starts == cold0 && rt.engine->st_full_sweeps > sweeps0,
        "policy change must full-sweep without re-seeding");

  printf("  schema change (3 metrics) => cold start, trends re-seeded\n");
  cfg.metrics_len = 3;
  cfg.weight[0] = -1.0f;
  vm_cfg_publish(cs, &cfg, VM_CFG_SCHEMA);
  cur_gen++;
  usleep(5000);
  CHECK(!fake_xdp_write(ing, 0, (uint16_t)(cur_gen - 1), vals[0]),
        "late packet with the old schema generation must be rejected");
  run_ms(400);
  el = snap(sc);
  CHECK(rt.engine->st_cold_starts == cold0 + 1, "schema change must trigger exactly one cold start (%lu)",
        (unsigned long)(rt.engine->st_cold_starts - cold0));
  CHECK(el == 100, "all nodes eligible after re-seed, got %u", el);
  CHECK(sc[7] > sc[8], "ordering restored after reverting weight");

  printf("  tickets\n");
  struct vm_route_state st;
  vm_route_state_init(&st, 42);
  struct vm_route_req reqs[256];
  struct vm_ticket tk[256];
  for (int i = 0; i < 256; i++) {
    reqs[i].key = (uint64_t)i;
    reqs[i].last_node = NO_NODE;
  }
  vm_route_sp2c(pub, &st, reqs, tk, 256);
  int bad = 0;
  int dup = 0;
  for (int i = 0; i < 256; i++) {
    if (tk[i].primary_node_index >= 100 || sc[tk[i].primary_node_index] <= 0.0f) {
      bad++;
    }
    if (tk[i].primary_node_index == tk[i].backup_node_index) {
      dup++;
    }
  }
  CHECK(bad == 0, "tickets must only name eligible nodes (%d bad)", bad);
  CHECK(dup == 0, "primary and backup must differ when >1 eligible (%d)", dup);
  teardown();
}

static void test_zero_variance(void) {
  printf("[zero-variance fleet] identical nodes, then one drifts +10%% cpu\n");
  struct vm_cfg cfg = test_cfg();
  setup(50, &cfg);
  for (int n = 0; n < NN; n++) {
    vals[n][0] = 10.0f;
    vals[n][1] = 0.5f;
    vals[n][2] = 0.4f;
    vals[n][3] = 5.0f;
  }
  run_ms(150);
  vals[3][1] = 0.55f;
  run_ms(100);
  float sc[NODES_CAP];
  snap(sc);
  printf("  score[3]=%.2f  score[4]=%.2f   (old formula: sigma^-1 = 1000 => z=50, penalty 375 => score 0)\n", sc[3],
         sc[4]);
  CHECK(sc[3] > 50.0f && isfinite(sc[3]), "a 10%% drift on a zero-variance fleet must not zero the node (%g)", sc[3]);
  teardown();
}

int main(void) {
  srand(7);
  test_main_scenarios();
  test_zero_variance();
  printf("%s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
  return failures != 0;
}
