#define _GNU_SOURCE
#include <stdlib.h>
#include <sched.h>
#include <sys/prctl.h>
#include "scorer.h"
#include "score.h"

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------
static inline uint16_t tile_active(const struct tire_scorer *e, unsigned t) {
  return (uint16_t)(e->active[t >> 2] >> ((t & 3) * 16));
}
static inline void bump(uint64_t *counter) {
  __atomic_store_n(counter, *counter + 1, __ATOMIC_RELAXED);
}

static inline void mark_tile(struct tire_scorer *e, unsigned t) {
  e->force_tiles[t >> 6] |= 1ULL << (t & 63);
}

static void active_tiles(const struct tire_scorer *e, uint64_t out[TILE_MASK_WORDS]) {
  memset(out, 0, sizeof(uint64_t) * TILE_MASK_WORDS);
  for (unsigned t = 0; t < TILES_LEN; t++) {
    if (tile_active(e, t)) {
      out[t >> 6] |= 1ULL << (t & 63);
    }
  }
}

__attribute__((noinline, cold)) static void node_join(struct tire_scorer *e, unsigned n) {
  e->active[n >> 6] |= 1ULL << (n & 63);
  e->miss[n] = 0;
  e->prev_ok[n >> 4] &= (uint16_t) ~(1u << (n & 15)); // fresh lane: trend := x, zero velocity
  mark_tile(e, n >> 4);
  e->active_dirty = true;
  bump(&e->st_joins);
}
__attribute__((noinline, cold)) static void node_leave(struct tire_scorer *e, unsigned n) {
  e->active[n >> 6] &= ~(1ULL << (n & 63));
  mark_tile(e, n >> 4);
  e->active_dirty = true;
  bump(&e->st_leaves);
}

// Tear-free copy of one tile (16 nodes x 64 B) from the shared matrix.
static inline bool tile_snapshot(const struct tire_ingress *g, unsigned tile, float aos[TILE_WIDTH][METRICS_CAP]) {
  const uint32_t *sq = g->seq[tile];
  for (int attempt = 0; attempt < 4096; attempt++) { // bounded: a wedged counter must not hang the scorer
    uint32_t s0[TILE_WIDTH];
    uint32_t odd = 0;
    for (int l = 0; l < TILE_WIDTH; l++) {
      s0[l] = __atomic_load_n(&sq[l], __ATOMIC_RELAXED);
      odd |= s0[l];
    }
    if (odd & 1u) {
      tire_cpu_relax();
      continue;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    memcpy(aos, g->nodes[tile * TILE_WIDTH].m, sizeof(float) * METRICS_CAP * TILE_WIDTH);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint32_t diff = 0;
    for (int l = 0; l < TILE_WIDTH; l++) {
      diff |= s0[l] ^ __atomic_load_n(&sq[l], __ATOMIC_RELAXED);
    }
    if (!diff) {
      return true;
    }
  }
  return false;
}

static inline void process_tile(struct tire_scorer *e, unsigned tile, uint64_t now) {
  uint16_t act = tile_active(e, tile);
  float *sc = &e->scores[tile * TILE_WIDTH];
  if (!act) {
    memset(sc, 0, sizeof(float) * TILE_WIDTH);
    e->prev_ok[tile] = 0;
    e->valid[tile] = 0;
    return;
  }

  float aos[TILE_WIDTH][METRICS_CAP] __attribute__((aligned(64)));
  float cur[METRICS_CAP][TILE_WIDTH] __attribute__((aligned(64)));
  if (!tile_snapshot(e->ing, tile, aos)) {
    mark_tile(e, tile);
    bump(&e->st_snapshot_retries);
    return;
  }
  tire_transpose_tile(aos, cur);

  float alpha = 1.0f;
  if (e->tile_ts[tile]) {
    alpha = -expm1f(-((float)(now - e->tile_ts[tile]) * 1e-6f) / e->cfg.trend_tau_ms);
  }
  e->tile_ts[tile] = now;
  uint16_t v = tire_score_tile(cur, e->trend[tile], &e->cfg, e->mean, e->inv_std, act, e->prev_ok[tile], alpha, sc);
  e->valid[tile] = e->prev_ok[tile] = v;
  bump(&e->st_tiles);
}

static unsigned run_tiles(struct tire_scorer *e, const uint64_t todo[TILE_MASK_WORDS], uint64_t now) {
  unsigned n = 0;
  for (unsigned w = 0; w < TILE_MASK_WORDS; w++) {
    uint64_t bits = todo[w];
    while (bits) {
      unsigned t = w * 64 + (unsigned)__builtin_ctzll(bits);
      bits &= bits - 1;
      process_tile(e, t, now);
      n++;
    }
  }
  return n;
}

// Fleet baseline over nodes that are active AND passed the breaker (so NaN / sentinel / dead
// values can never poison mean/variance). Two-pass: E[x^2]-E[x]^2 in float32 cancels badly.
// Runs every 50 ms on <= 8K floats, so it is deliberately plain scalar code.
__attribute__((noinline, cold)) static void update_baselines(struct tire_scorer *e, bool first) {
  uint32_t n = 0;
  for (unsigned t = 0; t < TILES_LEN; t++) {
    n += (uint32_t)__builtin_popcount(e->valid[t]);
  }
  if (n == 0) {
    return;
  }
  const float alpha = e->cfg.fleet_alpha;
  for (uint32_t m = 0; m < e->cfg.metrics_len; m++) {
    double sum = 0;
    for (unsigned t = 0; t < TILES_LEN; t++) {
      for (unsigned v = e->valid[t]; v; v &= v - 1) {
        sum += e->trend[t][m][__builtin_ctz(v)];
      }
    }
    double mu = sum / n, ss = 0;
    for (unsigned t = 0; t < TILES_LEN; t++) {
      for (unsigned v = e->valid[t]; v; v &= v - 1) {
        double d = e->trend[t][m][__builtin_ctz(v)] - mu;
        ss += d * d;
      }
    }
    float var = (float)(ss / n);
    if (first) {
      e->mean[m] = (float)mu;
      e->variance[m] = var;
    } else {
      e->mean[m] = (1.0f - alpha) * e->mean[m] + alpha * (float)mu;
      if (n >= 2) {
        e->variance[m] = (1.0f - alpha) * e->variance[m] + alpha * var;
      }
    }
    float sigma = sqrtf(e->variance[m]);
    sigma = fmaxf(sigma, e->cfg.std_floor_abs[m]);
    sigma = fmaxf(sigma, e->cfg.std_floor_rel * fabsf(e->mean[m]));
    e->inv_std[m] = 1.0f / sigma;
  }
}

// Cold start / schema change: all trends re-seeded from live data, baselines re-initialised, two sweeps
// (pass 1 discovers which lanes are valid + seeds trends; pass 2 scores with real baselines).
__attribute__((noinline, cold)) static void cold_start(struct tire_scorer *e, const uint64_t extra[TILE_MASK_WORDS],
                                                       uint64_t now) {
  memset(e->prev_ok, 0, sizeof(e->prev_ok));
  memset(e->tile_ts, 0, sizeof(e->tile_ts));
  for (int m = 0; m < METRICS_CAP; m++) {
    e->mean[m] = 0.0f;
    e->variance[m] = 0.0f;
    e->inv_std[m] = 1.0f;
  }
  uint64_t mask[TILE_MASK_WORDS];
  for (int pass = 0; pass < 2; pass++) {
    active_tiles(e, mask);
    for (unsigned w = 0; w < TILE_MASK_WORDS; w++) {
      mask[w] |= extra[w];
    }
    run_tiles(e, mask, now);
    if (pass == 0) {
      update_baselines(e, true);
    }
  }
  e->initialized = true;
  bump(&e->st_cold_starts);
}

// Fleet liveness epoch: nodes that stayed silent for node_timeout_ms are dropped.
__attribute__((noinline, cold)) static void liveness_epoch(struct tire_scorer *e) {
  uint32_t limit = e->cfg.node_timeout_ms / e->cfg.baseline_period_ms;
  if (limit < 1) {
    limit = 1;
  }
  if (limit > 255) {
    limit = 255;
  }
  for (unsigned w = 0; w < NODE_MASK_WORDS; w++) {
    uint64_t alive = __atomic_exchange_n(&e->ing->alive_nodes[w], 0ULL, __ATOMIC_ACQ_REL);
    uint64_t act = e->active[w];
    for (uint64_t b = alive & ~act; b; b &= b - 1) {
      node_join(e, w * 64 + (unsigned)__builtin_ctzll(b));
    }
    for (uint64_t b = alive & act; b; b &= b - 1) {
      e->miss[w * 64 + __builtin_ctzll(b)] = 0;
    }
    for (uint64_t b = act & ~alive; b; b &= b - 1) {
      unsigned n = w * 64 + (unsigned)__builtin_ctzll(b);
      if (++e->miss[n] >= limit) {
        node_leave(e, n);
      }
    }
  }
}

// A schema change invalidates every stored metric (slots were remapped). Order matters:
//  1. publish the new generation so XDP starts rejecting late old-schema packets,
//  2. forget membership and discard liveness bits, so no old-schema sample can be scored,
//  3. wait schema_settle_ms for nodes to re-report under the new schema, then cold-start.
__attribute__((noinline, cold)) static void adopt_schema(struct tire_scorer *e, const struct tire_cfg *nc,
                                                         uint64_t now) {
  __atomic_store_n(&e->ing->schema_gen, (uint32_t)(nc->schema_gen & 0xFFFF), __ATOMIC_RELEASE);
  for (unsigned w = 0; w < NODE_MASK_WORDS; w++) {
    e->active[w] = 0;
    __atomic_exchange_n(&e->ing->alive_nodes[w], 0ULL, __ATOMIC_ACQ_REL);
  }
  memset(e->miss, 0, sizeof(e->miss));
  memset(e->prev_ok, 0, sizeof(e->prev_ok));
  memset(e->valid, 0, sizeof(e->valid));
  memset(e->scores, 0, sizeof(e->scores));
  e->active_count = 0;
  e->active_dirty = true;
  e->initialized = false;
  e->need_cold = true;
  e->cold_not_before_ns = now + (uint64_t)nc->schema_settle_ms * 1000000ULL;
}

// ---------------------------------------------------------------------------
// public engine API
// ---------------------------------------------------------------------------
void tire_scorer_init(struct tire_scorer *e, struct tire_ingress *ing, const struct tire_cfg_store *cs) {
  memset(e, 0, sizeof(*e));
  e->ing = ing;
  e->cfg_store = cs;
  e->cfg_seen = UINT64_MAX;
  for (int m = 0; m < METRICS_CAP; m++) {
    e->inv_std[m] = 1.0f;
  }
  e->need_cold = true;
}

unsigned tire_scorer_step(struct tire_scorer *e, uint64_t now) {
  unsigned res = 0;
  struct tire_ingress *g = e->ing;

  // 1. immutable config snapshot (one acquire load when nothing changed)
  if (__atomic_load_n(&e->cfg_store->publish_count, __ATOMIC_ACQUIRE) != e->cfg_seen) {
    struct tire_cfg nc;
    e->cfg_seen = tire_cfg_read(e->cfg_store, &nc);
    if (nc.schema_gen != e->cfg.schema_gen) {
      adopt_schema(e, &nc, now);
    } else if (nc.policy_gen != e->cfg.policy_gen) {
      e->need_full = true;
    }
    e->cfg = nc;
    if (!e->next_epoch_ns) {
      e->next_epoch_ns = now;
    }
    res |= TIRE_STEP_WORKED | TIRE_STEP_CHANGED;
  }

  // 2. fast-path joins: a node's first packet is scored on the next pass, not at the next epoch
  for (unsigned w = 0; w < NODE_MASK_WORDS; w++) {
    uint64_t nj = __atomic_load_n(&g->alive_nodes[w], __ATOMIC_RELAXED) & ~e->active[w];
    for (; nj; nj &= nj - 1) {
      node_join(e, w * 64 + (unsigned)__builtin_ctzll(nj));
      res |= TIRE_STEP_WORKED;
    }
  }

  // 3. 50 ms epoch: liveness + fleet baseline refresh (=> every active tile must be re-scored)
  if (now >= e->next_epoch_ns) {
    e->next_epoch_ns = now + (uint64_t)e->cfg.baseline_period_ms * 1000000ULL;
    liveness_epoch(e);
    e->need_baseline = true;
  }

  // 4. dirty tiles. Poll with a plain load; an unconditional exchange would steal the line from XDP cores on every
  // spin.
  uint64_t todo[TILE_MASK_WORDS];
  for (unsigned w = 0; w < TILE_MASK_WORDS; w++) {
    uint64_t d = 0;
    if (__atomic_load_n(&g->dirty_tiles[w], __ATOMIC_RELAXED)) {
      d = __atomic_exchange_n(&g->dirty_tiles[w], 0ULL, __ATOMIC_ACQ_REL);
    }
    todo[w] = d | e->force_tiles[w];
    e->force_tiles[w] = 0;
  }
  if (e->active_dirty) {
    uint32_t c = 0;
    for (unsigned w = 0; w < NODE_MASK_WORDS; w++) {
      c += (uint32_t)__builtin_popcountll(e->active[w]);
    }
    e->active_count = c;
    e->active_dirty = false;
    res |= TIRE_STEP_CHANGED | TIRE_STEP_WORKED;
  }

  if (e->active_count > 0 && (!e->initialized || e->need_cold) && now >= e->cold_not_before_ns) {
    cold_start(e, todo, now);
    e->need_cold = e->need_full = e->need_baseline = false;
    return res | TIRE_STEP_WORKED | TIRE_STEP_CHANGED;
  }
  if (!e->initialized) {
    return res; // nobody has checked in yet
  }

  if (e->need_baseline) {
    update_baselines(e, false);
    e->need_baseline = false;
    e->need_full = true;
  }
  if (e->need_full) {
    uint64_t at[TILE_MASK_WORDS];
    active_tiles(e, at);
    for (unsigned w = 0; w < TILE_MASK_WORDS; w++) {
      todo[w] |= at[w];
    }
    e->need_full = false;
    bump(&e->st_full_sweeps);
  }
  if (run_tiles(e, todo, now)) {
    res |= TIRE_STEP_WORKED | TIRE_STEP_CHANGED;
  }
  return res;
}

void tire_scorer_publish(struct tire_scorer *e, struct tire_score_publisher *pub, uint64_t now) {
  uint32_t n = 0;
  for (uint32_t i = 0; i < NODES_CAP; i++) {
    e->eligible_ids[n] = (uint16_t)i;
    n += e->scores[i] > 0.0f; // branchless compaction
  }
  e->eligible_count = n;
  float acc = 0.0f;
  for (uint32_t i = 0; i < n; i++) {
    acc += e->scores[e->eligible_ids[i]];
    e->cusum[i] = acc;
  }
  const float *cusum = e->cusum;
  bool degraded = (n == 0) || ((float)n < e->cfg.degraded_ratio * (float)e->active_count);
  uint32_t flags = degraded ? TIRE_TICKET_DEGRADED : 0;
  uint16_t lease = (uint16_t)(degraded ? e->cfg.lease_degraded_ms : e->cfg.lease_healthy_ms);
  tire_score_publish(pub, e->scores, e->eligible_ids, cusum, n, e->active_count, flags, lease, e->cfg.sticky_margin, now);
  bump(&e->st_publishes);
}

// ---------------------------------------------------------------------------
// scorer thread
// ---------------------------------------------------------------------------
static void *scorer_main(void *arg) {
  struct tire_runtime *rt = arg;
  const struct tire_runtime_opts *o = &rt->opts;
  if (o->cpu >= 0) {
    cpu_set_t cs;
    CPU_ZERO(&cs);
    CPU_SET(o->cpu, &cs);
    pthread_setaffinity_np(pthread_self(), sizeof(cs), &cs);
  }
  prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);

  uint64_t last_pub = 0;
  uint64_t idle_since = tire_now_ns();
  bool pending = true; // publish the (empty) initial state once config is loaded
  while (__atomic_load_n(&rt->run, __ATOMIC_RELAXED)) {
    uint64_t now = tire_now_ns();
    unsigned r = tire_scorer_step(rt->scorer, now);
    if (r & TIRE_STEP_CHANGED) {
      pending = true;
    }
    if (pending && now - last_pub >= o->min_publish_ns) {
      tire_scorer_publish(rt->scorer, rt->pub, now);
      last_pub = now;
      pending = false;
      r |= TIRE_STEP_WORKED;
    }
    if (r & TIRE_STEP_WORKED) {
      idle_since = now;
      continue;
    }
    if (o->wait == TIRE_WAIT_SLEEP) {
      struct timespec ts = {0, (long)o->sleep_ns};
      clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
    } else if (!pending && now - idle_since > o->idle_park_ns) {
      struct timespec ts = {0, (long)o->park_sleep_ns};
      clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
    } else {
      tire_cpu_relax();
    }
  }
  return NULL;
}

int tire_runtime_start(struct tire_runtime *rt, struct tire_ingress *ing, struct tire_cfg_store *cs,
                       struct tire_score_publisher *pub, const struct tire_runtime_opts *opts) {
  memset(rt, 0, sizeof(*rt));
  rt->scorer = aligned_alloc(64, (sizeof(struct tire_scorer) + 63) & ~63UL);
  if (!rt->scorer) {
    return -1;
  }
  tire_scorer_init(rt->scorer, ing, cs);
  rt->pub = pub;
  rt->opts = *opts;
  rt->run = 1;
  return pthread_create(&rt->th, NULL, scorer_main, rt);
}

void tire_runtime_stop(struct tire_runtime *rt) {
  __atomic_store_n(&rt->run, 0, __ATOMIC_RELAXED);
  pthread_join(rt->th, NULL);
  free(rt->scorer);
  rt->scorer = NULL;
}
