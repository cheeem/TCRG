// Routing-quality benchmark on a simulated cluster. Compares TIRE strategies (global telemetry ->
// scorer scores -> LB API) with policies representing common industry practice:
//   random / round robin / static-weighted RR   (nginx, HAProxy, Envoy ROUND_ROBIN: no feedback at all)
//   least-request P2C                            (Envoy LEAST_REQUEST, choice_count = 2: per-proxy in-flight counts)
//   peak-EWMA P2C                                (Linkerd: per-proxy latency EWMA x (in-flight + 1))
//   static-weight rendezvous hashing             (ring-hash / Maglev class: session affinity, capacity weights only)
//   JSQ oracle                                   (perfect global instantaneous queue lengths: lower bound)
// Baselines run as K independent client-side proxies (sidecar model) with passive outlier ejection
// (5 consecutive failures -> 30 s), like Envoy. TIRE policies share one telemetry-derived score table.
// usage: bench_quality [--quick] [--csv file] [--scenario name] [--clients K] [--nodes N]
#define _GNU_SOURCE
#include <stdio.h>
#include <time.h>
#include "lb.h"
#include "score.h"
#include "sim/sim.h"

#define MAXC 64
#define SESS 32
#define MAXEV (1 << 21)

enum kind {
  K_JSQ,
  K_RANDOM,
  K_RR,
  K_WRR,
  K_LEASTREQ,
  K_PEAKEWMA,
  K_CHASH,
  K_VM
};

struct policy {
  const char *name;
  enum kind kind;
  enum tire_lb_strategy tire_strat;
};

struct client_state {
  uint32_t cursor;
  float wcur[NODES_CAP];
  int inflight[NODES_CAP];
  double ewma[NODES_CAP];
  double ewma_t[NODES_CAP];
  int consec[NODES_CAP];
  double eject_until[NODES_CAP];
  struct tire_lb_state vst;
};

struct ev {
  double t;
  int client;
  int node;
  double lat;
  bool failed;
};

struct scenario {
  const char *name;
  double report_ms;
  double rho;
  int event;       // 0 none, 1 gray failure, 2 crash
  double frac;     // fraction of nodes affected
  double event_at; // seconds after warmup
};

struct result {
  double mean, p50, p99, p999, post_p99, fail_pct, cv, max_util, switch_pct, recover_ms;
};

static struct ev *heap;
static size_t heap_n;

static void heap_push(struct ev e) {
  size_t i = heap_n++;
  heap[i] = e;
  while (i > 0) {
    size_t p = (i - 1) / 2;
    if (heap[p].t <= heap[i].t) {
      break;
    }
    struct ev tmp = heap[p];
    heap[p] = heap[i];
    heap[i] = tmp;
    i = p;
  }
}

static struct ev heap_pop(void) {
  struct ev top = heap[0];
  heap[0] = heap[--heap_n];
  size_t i = 0;
  for (;;) {
    size_t l = 2 * i + 1;
    size_t r = l + 1;
    size_t m = i;
    if (l < heap_n && heap[l].t < heap[m].t) {
      m = l;
    }
    if (r < heap_n && heap[r].t < heap[m].t) {
      m = r;
    }
    if (m == i) {
      break;
    }
    struct ev tmp = heap[m];
    heap[m] = heap[i];
    heap[i] = tmp;
    i = m;
  }
  return top;
}

static int cmp_d(const void *a, const void *b) {
  double x = *(const double *)a;
  double y = *(const double *)b;
  return (x > y) - (x < y);
}

static double pct(double *v, size_t n, double p) {
  if (n == 0) {
    return NAN;
  }
  return v[(size_t)((double)(n - 1) * p)];
}

static double hrw_static(struct sim_cluster *c, uint64_t key, int skip_rank, double now, struct client_state *cs) {
  (void)skip_rank;
  (void)now;
  (void)cs;
  double best = -1.0;
  int bn = 0;
  for (int i = 0; i < c->n; i++) {
    uint64_t h = key * 0x9E3779B97F4A7C15ULL + (uint64_t)i * 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 31;
    h *= 0x94D049BB133111EBULL;
    h ^= h >> 29;
    double u = ((double)(h >> 11) + 0.5) / 9007199254740992.0;
    double v = c->nodes[i].mu / -log(u);
    if (v > best) {
      best = v;
      bn = i;
    }
  }
  return bn;
}

static int base_pick(const struct policy *p, struct sim_cluster *c, struct sim_tire *vm, struct client_state *cs,
                     uint64_t key, int last, double now, int attempt) {
  int n = c->n;
  switch (p->kind) {
  case K_JSQ: {
    int best = -1;
    uint32_t bq = 0;
    uint32_t off = rng_below(&c->rng, (uint32_t)n);
    for (int k = 0; k < n; k++) {
      int i = (int)((off + (uint32_t)k) % (uint32_t)n);
      if (c->nodes[i].dead) {
        continue;
      }
      uint32_t q = sim_qlen(&c->nodes[i], now);
      if (best < 0 || q * c->nodes[i].slow < bq * c->nodes[best].slow || (best >= 0 && q == bq && false)) {
        best = i;
        bq = q;
      }
    }
    return best < 0 ? 0 : best;
  }
  case K_RANDOM:
    return (int)rng_below(&c->rng, (uint32_t)n);
  case K_RR:
    return (int)(cs->cursor++ % (uint32_t)n);
  case K_WRR: {
    float total = 0.0f;
    float bw = -INFINITY;
    int bi = 0;
    for (int i = 0; i < n; i++) {
      float w = (float)c->nodes[i].mu;
      cs->wcur[i] += w;
      total += w;
      if (cs->wcur[i] > bw) {
        bw = cs->wcur[i];
        bi = i;
      }
    }
    cs->wcur[bi] -= total;
    return bi;
  }
  case K_LEASTREQ: {
    int a = (int)rng_below(&c->rng, (uint32_t)n);
    int b = (int)rng_below(&c->rng, (uint32_t)n);
    return cs->inflight[b] < cs->inflight[a] ? b : a;
  }
  case K_PEAKEWMA: {
    int a = (int)rng_below(&c->rng, (uint32_t)n);
    int b = (int)rng_below(&c->rng, (uint32_t)n);
    double ca = (cs->ewma[a] > 0 ? cs->ewma[a] : 0.001) * (cs->inflight[a] + 1);
    double cb = (cs->ewma[b] > 0 ? cs->ewma[b] : 0.001) * (cs->inflight[b] + 1);
    return cb < ca ? b : a;
  }
  case K_CHASH:
    return (int)hrw_static(c, key + (uint64_t)attempt * 7919ULL, 0, now, cs);
  case K_VM: {
    struct tire_lb_request rq = {.key = key, .last_node = last < 0 ? TIRE_NO_NODE : (uint16_t)last};
    struct tire_ticket t;
    tire_lb_batch(vm->pub, &cs->vst, p->tire_strat, &rq, &t, 1);
    if (t.primary_node_index == TIRE_NO_NODE || t.primary_node_index >= n) {
      return (int)rng_below(&c->rng, (uint32_t)n);
    }
    return t.primary_node_index;
  }
  }
  return 0;
}

static void run(const struct policy *p, const struct scenario *sc, int N, int K, double measure_s, uint64_t seed,
                struct result *out) {
  const double warmup = 1.5;
  struct sim_cluster *c = malloc(sizeof(*c));
  sim_cluster_init(c, N, 200.0, sc->report_ms / 1000.0, seed);
  struct sim_tire vm;
  sim_tire_init(&vm, sc->report_ms / 1000.0);
  struct client_state *cs = aligned_alloc(64, (sizeof(*cs) * MAXC + 63) & ~63UL);
  memset(cs, 0, sizeof(*cs) * MAXC);
  for (int i = 0; i < K; i++) {
    tire_lb_state_init(&cs[i].vst, seed * 31 + (uint64_t)i + 1);
    cs[i].cursor = (uint32_t)i * 7u;
  }
  uint16_t *last = malloc(sizeof(uint16_t) * MAXC * SESS);
  for (int i = 0; i < MAXC * SESS; i++) {
    last[i] = TIRE_NO_NODE;
  }
  heap_n = 0;

  double cap = 0.0;
  for (int i = 0; i < N; i++) {
    cap += c->nodes[i].mu;
  }
  double lambda = sc->rho * cap;
  // choose the nodes the event will hit (same for every policy: same seed)
  int affected = (int)(sc->frac * N);
  int *victims = malloc(sizeof(int) * (size_t)N);
  for (int i = 0; i < N; i++) {
    victims[i] = i;
  }
  struct sim_rng vr = {.s = seed * 7919 + 13};
  for (int i = N - 1; i > 0; i--) {
    int j = (int)rng_below(&vr, (uint32_t)(i + 1));
    int tmp = victims[i];
    victims[i] = victims[j];
    victims[j] = tmp;
  }

  size_t cap_req = (size_t)(lambda * measure_s * 1.2) + 1024;
  double *lat = malloc(sizeof(double) * cap_req);
  double *post = malloc(sizeof(double) * cap_req);
  size_t nlat = 0;
  size_t npost = 0;
  size_t nb = (size_t)(measure_s / 0.1) + 2;
  uint32_t *b_tot = calloc(nb, sizeof(uint32_t));
  uint32_t *b_fail = calloc(nb, sizeof(uint32_t));
  uint64_t failed_total = 0;
  uint64_t switches = 0;
  uint64_t repeats = 0;
  bool event_done = false;

  double t_end = warmup + measure_s;
  double t = 0.0;
  struct sim_rng arr = {.s = seed * 104729 + 3};
  uint64_t ctr = 0;
  while (t < t_end) {
    t += rng_exp(&arr) / lambda;
    while (heap_n > 0 && heap[0].t <= t) {
      struct ev e = heap_pop();
      struct client_state *s = &cs[e.client];
      s->inflight[e.node]--;
      double dt = e.t - s->ewma_t[e.node];
      double a = 1.0 - exp(-dt / 10.0);
      s->ewma[e.node] = s->ewma[e.node] > 0 ? s->ewma[e.node] * (1.0 - a) + e.lat * a : e.lat;
      s->ewma_t[e.node] = e.t;
      if (e.failed) {
        if (++s->consec[e.node] >= 5) {
          s->eject_until[e.node] = e.t + 30.0;
        }
      } else {
        s->consec[e.node] = 0;
      }
    }
    sim_emit_reports(c, t, vm.ing, vm.gen);
    sim_tire_tick(&vm, t);
    if (!event_done && sc->event != 0 && t >= warmup + sc->event_at) {
      event_done = true;
      for (int i = 0; i < affected; i++) {
        if (sc->event == 1) {
          c->nodes[victims[i]].slow = 8.0;
        } else {
          c->nodes[victims[i]].dead = true;
        }
      }
    }
    int client = (int)rng_below(&arr, (uint32_t)K);
    int sess = (int)rng_below(&arr, SESS);
    uint64_t key = (uint64_t)(client * SESS + sess) + 1;
    uint16_t *lp = &last[client * SESS + sess];
    struct client_state *s = &cs[client];
    int node;
    bool warm = t < warmup;
    if (warm) {
      struct policy jsq = {"jsq", K_JSQ, TIRE_LB_SP2C};
      node = base_pick(&jsq, c, &vm, s, key, -1, t, 0);
    } else {
      node = base_pick(p, c, &vm, s, key, *lp == TIRE_NO_NODE ? -1 : (int)*lp, t, 0);
      if (p->kind != K_VM && p->kind != K_JSQ) {
        for (int attempt = 1; attempt < 4 && t < s->eject_until[node]; attempt++) {
          node = base_pick(p, c, &vm, s, key, -1, t, attempt);
        }
      }
    }
    bool failed;
    double l = sim_dispatch(c, node, t, &failed);
    s->inflight[node]++;
    struct ev e = {.t = t + l, .client = client, .node = node, .lat = l, .failed = failed};
    if (heap_n < MAXEV - 1) {
      heap_push(e);
    }
    ctr++;
    if (!warm) {
      double ms = l * 1000.0;
      lat[nlat++] = ms;
      size_t b = (size_t)((t - warmup) / 0.1);
      b_tot[b]++;
      if (failed) {
        failed_total++;
        b_fail[b]++;
      }
      if (event_done) {
        post[npost++] = ms;
      }
      if (*lp != TIRE_NO_NODE) {
        repeats++;
        switches += (*lp != node);
      }
    }
    *lp = (uint16_t)node;
  }

  qsort(lat, nlat, sizeof(double), cmp_d);
  qsort(post, npost, sizeof(double), cmp_d);
  double sum = 0.0;
  for (size_t i = 0; i < nlat; i++) {
    sum += lat[i];
  }
  out->mean = sum / (double)nlat;
  out->p50 = pct(lat, nlat, 0.50);
  out->p99 = pct(lat, nlat, 0.99);
  out->p999 = pct(lat, nlat, 0.999);
  out->post_p99 = pct(post, npost, 0.99);
  out->fail_pct = 100.0 * (double)failed_total / (double)nlat;
  out->switch_pct = repeats ? 100.0 * (double)switches / (double)repeats : 0.0;

  double us = 0.0;
  double us2 = 0.0;
  double umax = 0.0;
  int cnt = 0;
  for (int i = 0; i < N; i++) {
    if (c->nodes[i].dead) {
      continue;
    }
    double u = c->nodes[i].busy_total / (warmup + measure_s);
    us += u;
    us2 += u * u;
    umax = u > umax ? u : umax;
    cnt++;
  }
  double mu_u = us / cnt;
  out->cv = sqrt(fmax(0.0, us2 / cnt - mu_u * mu_u)) / mu_u;
  out->max_util = umax;

  out->recover_ms = NAN;
  if (sc->event == 2) {
    size_t b0 = (size_t)(sc->event_at / 0.1);
    for (size_t b = b0; b + 3 < nb; b++) {
      bool ok = true;
      for (size_t k = 0; k < 3; k++) {
        ok = ok && (b_tot[b + k] == 0 || (double)b_fail[b + k] / b_tot[b + k] < 0.01);
      }
      if (ok) {
        out->recover_ms = (double)(b - b0) * 100.0;
        break;
      }
    }
  }
  (void)ctr;
  free(lat);
  free(post);
  free(b_tot);
  free(b_fail);
  free(victims);
  free(last);
  free(cs);
  sim_tire_free(&vm);
  free(c);
}

struct bench_case {
  const char *scenario;
  const char *sweep;
  double sweep_value;
  struct scenario sc;
  int clients;
};

static void add_case(struct bench_case *cases, size_t *n, const char *name, const char *sweep, double value,
                     struct scenario sc, int clients) {
  cases[*n].scenario = name;
  cases[*n].sweep = sweep;
  cases[*n].sweep_value = value;
  cases[*n].sc = sc;
  cases[*n].clients = clients;
  (*n)++;
}

int main(int argc, char **argv) {
  bool quick = false;
  const char *csv = NULL;
  const char *only = NULL;
  const char *sweep = "none";
  int K = 16;
  int N = 128;
  int seeds = 1;
  for (int i = 1; i < argc; i++) {
    bool has_value = i + 1 < argc;
    if (!strcmp(argv[i], "--quick")) {
      quick = true;
    } else if (!strcmp(argv[i], "--csv") && has_value) {
      csv = argv[++i];
    } else if (!strcmp(argv[i], "--scenario") && has_value) {
      only = argv[++i];
    } else if (!strcmp(argv[i], "--sweep") && has_value) {
      sweep = argv[++i];
    } else if (!strcmp(argv[i], "--clients") && has_value) {
      K = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--nodes") && has_value) {
      N = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--seeds") && has_value) {
      seeds = atoi(argv[++i]);
    } else {
      fprintf(stderr,
              "usage: %s [--quick] [--seeds S] [--csv file] [--scenario name] [--sweep none|report|clients|rho|all]\n"
              "          [--clients K] [--nodes N]\n",
              argv[0]);
      return 2;
    }
  }
  if (K > MAXC) {
    K = MAXC;
  }
  if (seeds < 1) {
    seeds = 1;
  }
  heap = malloc(sizeof(struct ev) * MAXEV);
  double measure = quick ? 2.0 : 6.0;

  struct bench_case cases[64];
  size_t ncases = 0;
  bool base = !strcmp(sweep, "none") || !strcmp(sweep, "all");
  if (base) {
    add_case(cases, &ncases, "steady", "none", 0, (struct scenario){"steady", 50.0, 0.80, 0, 0.0, 0.0}, K);
    add_case(cases, &ncases, "stale-telemetry", "none", 0,
             (struct scenario){"stale-telemetry", 250.0, 0.80, 0, 0.0, 0.0}, K);
    add_case(cases, &ncases, "gray-failure", "none", 0,
             (struct scenario){"gray-failure", 50.0, 0.70, 1, 0.10, measure / 3.0}, K);
    add_case(cases, &ncases, "crash", "none", 0, (struct scenario){"crash", 50.0, 0.70, 2, 0.05, measure / 3.0}, K);
  }
  if (!strcmp(sweep, "report") || !strcmp(sweep, "all")) {
    const double vals[] = {10, 25, 50, 100, 250, 500};
    for (size_t i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
      add_case(cases, &ncases, "sweep-report-ms", "report_ms", vals[i],
               (struct scenario){"sweep-report-ms", vals[i], 0.80, 0, 0.0, 0.0}, K);
    }
  }
  if (!strcmp(sweep, "clients") || !strcmp(sweep, "all")) {
    const int vals[] = {1, 4, 16, 64};
    for (size_t i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
      add_case(cases, &ncases, "sweep-clients", "clients", vals[i],
               (struct scenario){"sweep-clients", 50.0, 0.80, 0, 0.0, 0.0}, vals[i]);
    }
  }
  if (!strcmp(sweep, "rho") || !strcmp(sweep, "all")) {
    const double vals[] = {0.5, 0.6, 0.7, 0.8, 0.9, 0.95};
    for (size_t i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
      add_case(cases, &ncases, "sweep-load", "rho", vals[i],
               (struct scenario){"sweep-load", 50.0, vals[i], 0, 0.0, 0.0}, K);
    }
  }

  struct policy pols[] = {
      {"jsq-oracle", K_JSQ, TIRE_LB_SP2C},
      {"random", K_RANDOM, TIRE_LB_SP2C},
      {"round-robin", K_RR, TIRE_LB_SP2C},
      {"wrr-static", K_WRR, TIRE_LB_SP2C},
      {"least-request-p2c", K_LEASTREQ, TIRE_LB_SP2C},
      {"peak-ewma-p2c", K_PEAKEWMA, TIRE_LB_SP2C},
      {"hrw-static", K_CHASH, TIRE_LB_SP2C},
  };
  size_t nbase = sizeof(pols) / sizeof(pols[0]);
  size_t total = nbase + TIRE_LB_STRATEGY_COUNT;
  struct policy *all = malloc(sizeof(struct policy) * total);
  memcpy(all, pols, sizeof(pols));
  char(*names)[32] = malloc(32 * TIRE_LB_STRATEGY_COUNT);
  for (int i = 0; i < TIRE_LB_STRATEGY_COUNT; i++) {
    snprintf(names[i], 32, "tire-%s", tire_lb_strategy_name((enum tire_lb_strategy)i));
    all[nbase + (size_t)i].name = names[i];
    all[nbase + (size_t)i].kind = K_VM;
    all[nbase + (size_t)i].tire_strat = (enum tire_lb_strategy)i;
  }

  FILE *f = csv ? fopen(csv, "w") : NULL;
  if (f) {
    fprintf(f, "scenario,sweep,sweep_value,policy,seed,nodes,clients,mean_ms,p50_ms,p99_ms,p999_ms,post_event_p99_ms,"
               "fail_pct,util_cv,util_max,switch_pct,recover_ms\n");
  }
  printf("nodes=%d measured=%.0fs per run (warmup 1.5s), seeds=%d, engine kernel tier: %s\n", N, measure, seeds,
         TIRE_SIMD_NAME);
  for (size_t c = 0; c < ncases; c++) {
    const struct bench_case *bc = &cases[c];
    if (only && strcmp(only, bc->scenario) != 0) {
      continue;
    }
    printf("\n== %s", bc->scenario);
    if (strcmp(bc->sweep, "none") != 0) {
      printf(" [%s=%g]", bc->sweep, bc->sweep_value);
    }
    printf(" (report %.0f ms, rho %.2f, clients %d, event %d)  -- mean over %d seed(s)\n", bc->sc.report_ms, bc->sc.rho,
           bc->clients, bc->sc.event, seeds);
    printf("%-18s %8s %8s %9s %9s %10s %7s %6s %6s %8s %9s\n", "policy", "mean", "p50", "p99", "p99.9", "post-p99",
           "fail%", "cv", "maxU", "switch%", "recov_ms");
    for (size_t p = 0; p < total; p++) {
      struct result acc;
      memset(&acc, 0, sizeof(acc));
      int recov_n = 0;
      for (int sd = 1; sd <= seeds; sd++) {
        struct result r;
        run(&all[p], &bc->sc, N, bc->clients, measure, (uint64_t)sd * 12345u, &r);
        acc.mean += r.mean / seeds;
        acc.p50 += r.p50 / seeds;
        acc.p99 += r.p99 / seeds;
        acc.p999 += r.p999 / seeds;
        acc.post_p99 += isnan(r.post_p99) ? 0.0 : r.post_p99 / seeds;
        acc.fail_pct += r.fail_pct / seeds;
        acc.cv += r.cv / seeds;
        acc.max_util += r.max_util / seeds;
        acc.switch_pct += r.switch_pct / seeds;
        if (!isnan(r.recover_ms)) {
          acc.recover_ms += r.recover_ms;
          recov_n++;
        }
        if (f) {
          fprintf(f, "%s,%s,%g,%s,%d,%d,%d,%.4f,%.4f,%.4f,%.4f,%.4f,%.5f,%.5f,%.4f,%.3f,%.0f\n", bc->scenario,
                  bc->sweep, bc->sweep_value, all[p].name, sd, N, bc->clients, r.mean, r.p50, r.p99, r.p999, r.post_p99,
                  r.fail_pct, r.cv, r.max_util, r.switch_pct, r.recover_ms);
        }
      }
      printf("%-18s %8.2f %8.2f %9.2f %9.2f %10.2f %7.3f %6.3f %6.2f %8.1f ", all[p].name, acc.mean, acc.p50, acc.p99,
             acc.p999, bc->sc.event ? acc.post_p99 : NAN, acc.fail_pct, acc.cv, acc.max_util, acc.switch_pct);
      if (recov_n == 0) {
        printf("%9s\n", "-");
      } else {
        printf("%9.0f\n", acc.recover_ms / recov_n);
      }
      fflush(stdout);
    }
  }
  if (f) {
    fclose(f);
  }
  return 0;
}
