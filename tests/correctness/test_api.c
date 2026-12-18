// Contract test for the public C API: argument validation, ABI checks, lifecycle, every strategy end to end.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "tire.h"

static int failures;

#define CHECK(c, ...)                                                                                                  \
  do {                                                                                                                 \
    if (!(c)) {                                                                                                        \
      failures++;                                                                                                      \
      printf("  FAIL: " __VA_ARGS__);                                                                                  \
      printf("\n");                                                                                                    \
    }                                                                                                                  \
  } while (0)

static tire_engine_t *open_external(void) {
  struct tire_options o;
  tire_options_default(&o);
  o.ingest = TIRE_INGEST_EXTERNAL;
  o.wait = TIRE_WAIT_SLEEP;
  o.min_publish_ns = 0;
  struct tire_config cfg;
  tire_config_default(&cfg);
  cfg.metrics_len = 3;
  cfg.node_timeout_ms = 2000;
  o.initial_config = &cfg;
  tire_engine_t *ctx = NULL;
  int rc = tire_open(&o, &ctx);
  if (rc != TIRE_OK) {
    printf("tire_open failed: %s\n", tire_strerror(rc));
    exit(2);
  }
  return ctx;
}

static void test_validation(void) {
  printf("[validation]\n");
  CHECK(tire_api_version() == TIRE_API_VERSION, "version");
  CHECK(strlen(tire_strerror(TIRE_ERR_BUSY)) > 0 && strlen(tire_strerror(-4242)) > 0, "strerror");
  tire_engine_t *ctx = NULL;
  struct tire_options o;
  tire_options_default(&o);
  CHECK(tire_open(NULL, &ctx) == TIRE_ERR_INVALID_ARGUMENT, "NULL options");
  CHECK(tire_open(&o, NULL) == TIRE_ERR_INVALID_ARGUMENT, "NULL out");
  CHECK(tire_open(&o, &ctx) == TIRE_ERR_INVALID_ARGUMENT, "XDP ingest without ifname must be rejected");
  o.ingest = TIRE_INGEST_EXTERNAL;
  o.struct_size = 4;
  CHECK(tire_open(&o, &ctx) == TIRE_ERR_ABI_MISMATCH, "short struct_size must be an ABI mismatch");
  o.struct_size = sizeof(o);
  o.default_strategy = (enum tire_lb_strategy)99;
  CHECK(tire_open(&o, &ctx) == TIRE_ERR_INVALID_ARGUMENT, "bad strategy");
  o.default_strategy = TIRE_LB_SP2C;
  struct tire_config bad;
  tire_config_default(&bad);
  bad.metrics_len = 0;
  o.initial_config = &bad;
  CHECK(tire_open(&o, &ctx) == TIRE_ERR_INVALID_ARGUMENT, "metrics_len 0");
  tire_close(NULL);
  tire_lb_close(NULL);

  enum tire_lb_strategy s;
  CHECK(tire_lb_strategy_parse("wrdv", &s) == TIRE_OK && s == TIRE_LB_WRDV, "parse wrdv");
  CHECK(tire_lb_strategy_parse("nope", &s) == TIRE_ERR_INVALID_ARGUMENT, "parse unknown");
  for (int i = 0; i < TIRE_LB_STRATEGY_COUNT; i++) {
    enum tire_lb_strategy back;
    CHECK(tire_lb_strategy_parse(tire_lb_strategy_name((enum tire_lb_strategy)i), &back) == TIRE_OK &&
              back == (enum tire_lb_strategy)i,
          "name round trip %d", i);
  }
}

static void test_lifecycle_and_ingest(void) {
  printf("[lifecycle / ingest]\n");
  tire_engine_t *ctx = open_external();
  float m[3] = {1.0f, 0.5f, 2.0f};
  CHECK(tire_ingest(ctx, TIRE_MAX_NODES, 1, m, 3) == TIRE_ERR_BAD_NODE ||
            tire_ingest(ctx, TIRE_MAX_NODES, 1, m, 3) == TIRE_ERR_STALE_SCHEMA,
        "node id out of range must be rejected");
  CHECK(tire_ingest(ctx, 0, 1, m, 0) == TIRE_ERR_INVALID_ARGUMENT, "zero metrics");
  CHECK(tire_ingest(ctx, 0, 1, m, TIRE_MAX_METRICS + 1) == TIRE_ERR_INVALID_ARGUMENT, "too many metrics");
  CHECK(tire_ingest(ctx, 0, 1, NULL, 3) == TIRE_ERR_INVALID_ARGUMENT, "NULL metrics");

  tire_lb_t *cl = NULL;
  struct tire_lb_options co;
  tire_lb_options_default(&co);
  co.strategy = (enum tire_lb_strategy)99;
  CHECK(tire_lb_open(ctx, &co, &cl) == TIRE_ERR_INVALID_ARGUMENT, "bad client strategy");
  co.struct_size = 2;
  co.strategy = TIRE_LB_P2C;
  CHECK(tire_lb_open(ctx, &co, &cl) == TIRE_ERR_ABI_MISMATCH, "client struct_size");
  CHECK(tire_lb_open(ctx, NULL, &cl) == TIRE_OK, "client with default options");
  CHECK(tire_lb_get_batch(cl, NULL, NULL, 0) == TIRE_OK, "empty batch is a no-op");
  struct tire_ticket t;
  struct tire_lb_request rq = {.key = 1, .last_node = TIRE_NO_NODE};
  CHECK(tire_lb_get(cl, &rq, &t) == TIRE_OK && (t.flags & TIRE_TICKET_NO_NODE) && t.primary_node_index == TIRE_NO_NODE,
        "empty fleet must give a NO_NODE ticket");
  tire_lb_close(cl);
  tire_close(ctx);
}

static void test_all_strategies(void) {
  printf("[every strategy end to end]\n");
  tire_engine_t *ctx = open_external();
  uint16_t gen = tire_schema_generation(ctx);
  float sc[TIRE_MAX_NODES];
  uint32_t eligible = 0;
  for (int round = 0; round < 400 && eligible < 30; round++) {
    for (int n = 0; n < 30; n++) {
      float m[3] = {5.0f + (float)(n % 7), 0.3f + 0.01f * (float)(n % 5), 1.0f + (float)(n % 3)};
      tire_ingest(ctx, (uint16_t)n, gen, m, 3);
    }
    usleep(2000);
    tire_get_scores(ctx, sc, NULL, &eligible);
  }
  CHECK(eligible == 30, "30 nodes should become eligible (got %u)", eligible);
  struct tire_stats st = {.struct_size = sizeof(st)};
  tire_get_stats(ctx, &st);
  CHECK(st.ingest_ok > 0 && st.cold_starts == 1 && st.active_nodes == 30, "stats (ok=%lu cold=%lu active=%u)",
        (unsigned long)st.ingest_ok, (unsigned long)st.cold_starts, st.active_nodes);

  for (int s = 0; s < TIRE_LB_STRATEGY_COUNT; s++) {
    tire_lb_t *cl = NULL;
    struct tire_lb_options co;
    tire_lb_options_default(&co);
    co.strategy = (enum tire_lb_strategy)s;
    co.seed = 9;
    CHECK(tire_lb_open(ctx, &co, &cl) == TIRE_OK, "open %s", tire_lb_strategy_name((enum tire_lb_strategy)s));
    struct tire_lb_request reqs[128];
    struct tire_ticket tk[128];
    for (int i = 0; i < 128; i++) {
      reqs[i].key = (uint64_t)i * 7919;
      reqs[i].last_node = TIRE_NO_NODE;
    }
    tire_lb_get_batch(cl, reqs, tk, 128);
    int bad = 0;
    for (int i = 0; i < 128; i++) {
      bad += tk[i].primary_node_index >= 30 || sc[tk[i].primary_node_index] <= 0.0f;
    }
    CHECK(bad == 0, "%s produced %d invalid tickets", tire_lb_strategy_name((enum tire_lb_strategy)s), bad);
    tire_lb_close(cl);
  }
  tire_set_topology_epoch(ctx, 77);
  tire_lb_t *cl = NULL;
  tire_lb_open(ctx, NULL, &cl);
  struct tire_lb_request rq = {.key = 5, .last_node = TIRE_NO_NODE};
  struct tire_ticket t;
  usleep(5000);
  tire_lb_get(cl, &rq, &t);
  usleep(2000);
  tire_ingest(ctx, 0, gen, (float[]){5.0f, 0.3f, 1.0f}, 3);
  usleep(5000);
  tire_lb_get(cl, &rq, &t);
  CHECK(t.topology_epoch == 77, "topology epoch must reach tickets (%u)", t.topology_epoch);
  tire_lb_close(cl);
  tire_close(ctx);
}

int main(void) {
  test_validation();
  test_lifecycle_and_ingest();
  test_all_strategies();
  printf("%s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
  return failures != 0;
}
