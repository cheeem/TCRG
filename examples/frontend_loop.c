// Minimal Router frontend: the user-defined egress loop on top of TIRE's load balancing API.
// Telemetry here is synthetic (external ingest); in production TIRE_INGEST_XDP receives it in the kernel instead.
//   cc examples/frontend_loop.c -Iinclude -Lbuild -ltire -Wl,-rpath,$PWD/build -o frontend_loop
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "tire.h"

int main(void) {
  struct tire_config cfg;
  tire_config_default(&cfg);
  cfg.metrics_len = 3; // queue depth, cpu, latency ms: all "lower is better" (default weight -1)
  cfg.max[1] = 1.0f;   // cpu is a fraction: above 1.0 the circuit breaker trips

  struct tire_options opts;
  tire_options_default(&opts);
  opts.ingest = TIRE_INGEST_EXTERNAL;
  opts.wait = TIRE_WAIT_SLEEP;
  opts.min_publish_ns = 0;
  opts.initial_config = &cfg;

  tire_engine_t *engine = NULL;
  if (tire_open(&opts, &engine) != TIRE_OK) {
    return 1;
  }
  tire_lb_t *lb = NULL;
  struct tire_lb_options lbo;
  tire_lb_options_default(&lbo);
  lbo.strategy = TIRE_LB_SP2C;
  tire_lb_open(engine, &lbo, &lb);

  uint16_t gen = tire_schema_generation(engine);
  uint16_t last_node[8];
  memset(last_node, 0xFF, sizeof(last_node)); // TIRE_NO_NODE for every flow
  for (int round = 0; round < 300; round++) {
    for (int n = 0; n < 16; n++) { // 16 backends report; node 5 is struggling
      float m[3] = {n == 5 ? 40.0f : 3.0f + (float)(n % 4), 0.4f, n == 5 ? 90.0f : 10.0f};
      tire_ingest(engine, (uint16_t)n, gen, m, 3);
    }
    usleep(2000);
    if (round % 100 == 99) {
      struct tire_lb_request req[8];
      struct tire_ticket t[8];
      for (int f = 0; f < 8; f++) {
        req[f].key = (uint64_t)f + 1; // flow id
        req[f].last_node = last_node[f];
      }
      tire_lb_get_batch(lb, req, t, 8);
      printf("round %d:", round + 1);
      for (int f = 0; f < 8; f++) {
        last_node[f] = t[f].primary_node_index;
        printf(" %u/%u", t[f].primary_node_index, t[f].backup_node_index);
      }
      printf("   (primary/backup per flow; node 5 should be avoided)\n");
    }
  }
  tire_lb_close(lb);
  tire_close(engine);
  return 0;
}
