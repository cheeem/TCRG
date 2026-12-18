// Discrete-event model of a service cluster plus Hubble/Cilium-style telemetry, used to evaluate routing
// policies "in a vacuum" (no real cluster). Every node is a FIFO single-server queue with exponential service.
// Telemetry is what a per-node agent would export each period: in-flight flows, CPU, mean latency of the
// window, 5xx rate, memory, TCP retransmits. It is written into the engine through the same seqlock/CAS
// protocol as xdp.c (fake_xdp_write), and the engine runs on the simulated clock, so runs are deterministic.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "scorer.h"
#include "ingress_write.h"

#define SIM_QMAX 512
#define SIM_TIMEOUT_S 1.0
#define SIM_METRICS 6

struct sim_rng {
  uint64_t s;
};

static inline uint64_t rng_next(struct sim_rng *r) {
  uint64_t x = r->s;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  r->s = x;
  return x * 0x2545F4914F6CDD1DULL;
}

static inline double rng_u01(struct sim_rng *r) {
  return ((double)(rng_next(r) >> 11) + 0.5) * (1.0 / 9007199254740992.0);
}

static inline double rng_exp(struct sim_rng *r) {
  return -log(rng_u01(r));
}

static inline uint32_t rng_below(struct sim_rng *r, uint32_t n) {
  return (uint32_t)(((rng_next(r) >> 32) * (uint64_t)n) >> 32);
}

struct sim_node {
  double mu;   // nominal service rate, requests/s
  double slow; // gray-failure slowdown multiplier (1 = healthy)
  bool dead;   // crashed: never answers, never reports
  double free_at;
  double dep[SIM_QMAX]; // departure times of requests still in the system (ring)
  uint32_t head;
  uint32_t count;
  double busy_total; // sum of service times scheduled (utilisation numerator)
  double win_work;
  double win_lat;
  uint32_t win_n;
  uint32_t win_err;
  double last_report;
  uint64_t served;
};

struct sim_cluster {
  int n;
  struct sim_node nodes[NODES_CAP];
  struct sim_rng rng;
  double report_period;
  int report_cursor;
  double next_report;
};

static void sim_cluster_init(struct sim_cluster *c, int n, double mu_base, double report_period, uint64_t seed) {
  memset(c, 0, sizeof(*c));
  c->n = n;
  c->rng.s = seed ? seed : 1;
  c->report_period = report_period;
  c->next_report = 0.0;
  static const double classes[3] = {1.0, 2.0, 4.0}; // heterogeneous fleet: small / medium / large machines
  for (int i = 0; i < n; i++) {
    c->nodes[i].mu = mu_base * classes[rng_below(&c->rng, 3)];
    c->nodes[i].slow = 1.0;
  }
}

static inline void sim_pop(struct sim_node *nd, double now) {
  while (nd->count > 0 && nd->dep[nd->head] <= now) {
    nd->head = (nd->head + 1) % SIM_QMAX;
    nd->count--;
  }
}

static inline uint32_t sim_qlen(struct sim_node *nd, double now) {
  sim_pop(nd, now);
  return nd->count;
}

// Returns response latency in seconds; *failed set for crashed / overloaded nodes.
static double sim_dispatch(struct sim_cluster *c, int node, double now, bool *failed) {
  struct sim_node *nd = &c->nodes[node];
  *failed = false;
  if (nd->dead) {
    *failed = true;
    return SIM_TIMEOUT_S;
  }
  sim_pop(nd, now);
  if (nd->count >= SIM_QMAX) {
    *failed = true;
    nd->win_err++;
    return 0.005; // fast 503
  }
  double service = rng_exp(&c->rng) * nd->slow / nd->mu;
  double start = nd->free_at > now ? nd->free_at : now;
  double dep = start + service;
  nd->free_at = dep;
  nd->dep[(nd->head + nd->count) % SIM_QMAX] = dep;
  nd->count++;
  nd->busy_total += service;
  nd->win_work += service;
  nd->win_lat += dep - now;
  nd->win_n++;
  nd->served++;
  return dep - now;
}

// ---- telemetry (what a Hubble-style agent would export) ----------------------------------------------
static inline float sim_noise(struct sim_rng *r) {
  return 1.0f + 0.04f * (float)(rng_u01(r) - 0.5);
}

static void sim_node_metrics(struct sim_cluster *c, int node, double now, float *m) {
  struct sim_node *nd = &c->nodes[node];
  double window = now - nd->last_report;
  if (window < 1e-6) {
    window = c->report_period;
  }
  double q = (double)sim_qlen(nd, now);
  double cpu = nd->win_work / window;
  if (cpu > 1.0) {
    cpu = 1.0;
  }
  double lat_ms = nd->win_n ? nd->win_lat / nd->win_n * 1000.0 : 0.0;
  double err = (nd->win_n + nd->win_err) ? (double)nd->win_err / (nd->win_n + nd->win_err) : 0.0;
  memset(m, 0, sizeof(float) * METRICS_CAP);
  m[0] = (float)q * sim_noise(&c->rng);
  m[1] = (float)cpu * sim_noise(&c->rng);
  m[2] = (float)lat_ms * sim_noise(&c->rng);
  m[3] = (float)err;
  m[4] = (float)(0.3 + 0.002 * q) * sim_noise(&c->rng);
  m[5] = (float)(err * 50.0 + 0.1 * q / 50.0);
  nd->win_work = 0.0;
  nd->win_lat = 0.0;
  nd->win_n = 0;
  nd->win_err = 0;
  nd->last_report = now;
}

// Nodes report round-robin, evenly phased across the period.
static void sim_emit_reports(struct sim_cluster *c, double now, struct tire_ingress *ing, uint16_t gen) {
  while (now >= c->next_report) {
    int node = c->report_cursor;
    c->report_cursor = (c->report_cursor + 1) % c->n;
    c->next_report += c->report_period / c->n;
    if (c->nodes[node].dead) {
      continue;
    }
    float m[METRICS_CAP];
    sim_node_metrics(c, node, now, m);
    tire_ingress_write(ing, (uint32_t)node, gen, m);
  }
}

// ---- engine glue on the simulated clock -------------------------------------------------------------
struct sim_tire {
  struct tire_ingress *ing;
  struct tire_cfg_store *cs;
  struct tire_score_publisher *pub;
  struct tire_scorer *eng;
  uint64_t last_pub_ns;
  uint64_t min_pub_ns;
  bool pending;
  uint16_t gen;
};

static void sim_tire_init(struct sim_tire *vm, double report_period) {
  memset(vm, 0, sizeof(*vm));
  vm->ing = aligned_alloc(64, (sizeof(*vm->ing) + 63) & ~63UL);
  vm->cs = aligned_alloc(64, (sizeof(*vm->cs) + 63) & ~63UL);
  vm->pub = aligned_alloc(64, (sizeof(*vm->pub) + 63) & ~63UL);
  vm->eng = aligned_alloc(64, (sizeof(*vm->eng) + 63) & ~63UL);
  memset(vm->ing, 0, sizeof(*vm->ing));
  memset(vm->pub, 0, sizeof(*vm->pub));
  struct tire_cfg cfg;
  tire_cfg_defaults(&cfg);
  cfg.metrics_len = SIM_METRICS;
  const float w[SIM_METRICS] = {-1.0f, -0.5f, -1.0f, -2.0f, -0.25f, -0.5f};
  for (int m = 0; m < METRICS_CAP; m++) {
    cfg.weight[m] = m < SIM_METRICS ? w[m] : 0.0f;
    cfg.min[m] = 0.0f;
    cfg.max[m] = 1e6f;
  }
  cfg.max[1] = 1.0f; // cpu is a fraction
  cfg.max[3] = 0.5f; // >50% errors trips the breaker
  uint32_t timeout = (uint32_t)(report_period * 1000.0 * 6.0);
  cfg.node_timeout_ms = timeout < 500 ? 500 : timeout;
  tire_cfg_store_init(vm->cs, &cfg);
  vm->gen = 1;
  tire_scorer_init(vm->eng, vm->ing, vm->cs);
  vm->min_pub_ns = 100000; // coalesce publishes to one per 100 us of simulated time
}

static void sim_tire_free(struct sim_tire *vm) {
  free(vm->ing);
  free(vm->cs);
  free(vm->pub);
  free(vm->eng);
}

static inline uint64_t sim_ns(double t) {
  return 1000000000ULL + (uint64_t)(t * 1e9);
}

static inline void sim_tire_tick(struct sim_tire *vm, double t) {
  uint64_t ns = sim_ns(t);
  unsigned r = tire_scorer_step(vm->eng, ns);
  if (r & TIRE_STEP_CHANGED) {
    vm->pending = true;
  }
  if (vm->pending && ns - vm->last_pub_ns >= vm->min_pub_ns) {
    tire_scorer_publish(vm->eng, vm->pub, ns);
    vm->last_pub_ns = ns;
    vm->pending = false;
  }
}
