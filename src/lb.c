// Consumer side of the score publisher. Every strategy is a small inline "resolver" for ONE request; the batch
// function below takes the snapshot once and runs the selected resolver over the whole batch.
#include <math.h>
#include "lb.h"

struct tire_view {
  const struct tire_score_slot *s;
  uint32_t ec;
  uint32_t flags;
  float margin;
  uint16_t epoch;
  uint16_t lease;
};

void tire_lb_state_init(struct tire_lb_state *st, uint64_t seed) {
  memset(st, 0, sizeof(*st));
  st->rng = seed ? seed : 0x9E3779B97F4A7C15ULL;
}

static inline uint64_t splitmix64(uint64_t *s) {
  uint64_t z = (*s += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

// multiply-shift range reduction: uniform in [0, n) without a modulo
static inline uint32_t reduce32(uint32_t r, uint32_t n) {
  return (uint32_t)(((uint64_t)r * n) >> 32);
}

static inline uint32_t fmix32(uint32_t h) {
  h ^= h >> 16;
  h *= 0x85EBCA6Bu;
  h ^= h >> 13;
  h *= 0xC2B2AE35u;
  h ^= h >> 16;
  return h;
}

static inline float to_unit(uint32_t r) {
  return (float)(r >> 8) * (1.0f / 16777216.0f); // [0, 1)
}

static inline void fill_ticket(const struct tire_view *v, uint32_t primary, uint32_t backup, uint32_t extra_flags,
                               struct tire_ticket *t) {
  float ps = v->s->scores[primary & (NODES_CAP - 1)];
  if (!(ps > 0.0f)) {
    ps = 0.0f;
  }
  if (ps > 4e7f) {
    ps = 4e7f;
  }
  uint32_t flags = v->flags | extra_flags;
  if (backup == primary) {
    flags |= TIRE_TICKET_NO_BACKUP;
  }
  t->primary_node_index = (uint16_t)primary;
  t->backup_node_index = (uint16_t)backup;
  t->topology_epoch = v->epoch;
  t->lease_ttl_ms = v->lease;
  t->primary_score_fixed = (uint32_t)(ps * 100.0f + 0.5f);
  t->flags = flags;
}

static inline void empty_ticket(const struct tire_view *v, struct tire_ticket *t) {
  t->primary_node_index = TIRE_NO_NODE;
  t->backup_node_index = TIRE_NO_NODE;
  t->topology_epoch = v->epoch;
  t->lease_ttl_ms = v->lease;
  t->primary_score_fixed = 0;
  t->flags = v->flags | TIRE_TICKET_NO_NODE | TIRE_TICKET_DEGRADED | TIRE_TICKET_NO_BACKUP;
}

static inline uint32_t node_at(const struct tire_view *v, uint32_t idx) {
  return v->s->eligible_ids[idx] & (NODES_CAP - 1); // masked: the slot may be torn until validated
}

// ---------------------------------------------------------------------------------------------------------
// resolvers
// ---------------------------------------------------------------------------------------------------------
static inline void resolve_random(const struct tire_view *v, struct tire_lb_state *st, struct tire_ticket *out) {
  uint64_t r = splitmix64(&st->rng);
  uint32_t ia = reduce32((uint32_t)r, v->ec);
  uint32_t ib = ia;
  if (v->ec > 1) {
    ib = reduce32((uint32_t)(r >> 32), v->ec - 1);
    ib += (ib >= ia);
  }
  fill_ticket(v, node_at(v, ia), node_at(v, ib), 0, out);
}

static inline void resolve_rr(const struct tire_view *v, struct tire_lb_state *st, struct tire_ticket *out) {
  uint32_t c = st->rr_cursor++;
  uint32_t ia = c % v->ec;
  uint32_t ib = (c + 1) % v->ec;
  fill_ticket(v, node_at(v, ia), node_at(v, ib), 0, out);
}

static inline void resolve_greedy(const struct tire_view *v, struct tire_ticket *out) {
  float b1 = -1.0f;
  float b2 = -1.0f;
  uint32_t n1 = node_at(v, 0);
  uint32_t n2 = n1;
  for (uint32_t i = 0; i < v->ec; i++) {
    uint32_t node = node_at(v, i);
    float sc = v->s->scores[node];
    if (sc > b1) {
      b2 = b1;
      n2 = n1;
      b1 = sc;
      n1 = node;
    } else if (sc > b2) {
      b2 = sc;
      n2 = node;
    }
  }
  fill_ticket(v, n1, n2, 0, out);
}

// Power of two choices; `sticky` keeps the client's previous node while it is eligible and within the margin.
static inline void resolve_p2c(const struct tire_view *v, struct tire_lb_state *st, const struct tire_lb_request *rq,
                               struct tire_ticket *out, bool sticky) {
  uint64_t r = splitmix64(&st->rng);
  uint32_t ia = reduce32((uint32_t)r, v->ec);
  uint32_t ib = ia;
  if (v->ec > 1) {
    ib = reduce32((uint32_t)(r >> 32), v->ec - 1); // drawn from [0, ec-1), shifted past ia => distinct
    ib += (ib >= ia);
  }
  uint32_t na = node_at(v, ia);
  uint32_t nb = node_at(v, ib);
  float sa = v->s->scores[na];
  float sb = v->s->scores[nb];
  uint32_t best = (sa >= sb) ? na : nb;
  uint32_t second = (sa >= sb) ? nb : na;
  float best_score = (sa >= sb) ? sa : sb;

  uint32_t primary = best;
  uint32_t backup = second;
  uint32_t extra = 0;
  if (sticky && rq->last_node < NODES_CAP) {
    float ls = v->s->scores[rq->last_node];
    if (ls > 0.0f && ls + v->margin >= best_score) { // additive hysteresis: independent of base_score
      primary = rq->last_node;
      backup = (best != primary) ? best : second;
      extra = TIRE_TICKET_STICKY;
    }
  }
  fill_ticket(v, primary, backup, extra, out);
}

// Smooth weighted round robin (nginx): every pick adds each weight to its running value, takes the largest,
// and subtracts the total from the winner. Deterministic, evenly interleaved, O(eligible).
static inline void resolve_wrr(const struct tire_view *v, struct tire_lb_state *st, struct tire_ticket *out) {
  float total = 0.0f;
  float b1 = -INFINITY;
  float b2 = -INFINITY;
  uint32_t n1 = node_at(v, 0);
  uint32_t n2 = n1;
  for (uint32_t i = 0; i < v->ec; i++) {
    uint32_t node = node_at(v, i);
    float w = v->s->scores[node];
    float c = st->wrr_cur[node] + w;
    st->wrr_cur[node] = c;
    total += w;
    if (c > b1) {
      b2 = b1;
      n2 = n1;
      b1 = c;
      n1 = node;
    } else if (c > b2) {
      b2 = c;
      n2 = node;
    }
  }
  st->wrr_cur[n1] -= total;
  fill_ticket(v, n1, n2, 0, out);
}

// first index whose prefix sum exceeds r
static inline uint32_t cusum_search(const float *cusum, uint32_t ec, float r) {
  uint32_t lo = 0;
  uint32_t hi = ec - 1;
  while (lo < hi) {
    uint32_t mid = (lo + hi) >> 1;
    if (cusum[mid] > r) {
      hi = mid;
    } else {
      lo = mid + 1;
    }
  }
  return lo;
}

static inline void resolve_wrand(const struct tire_view *v, struct tire_lb_state *st, struct tire_ticket *out) {
  uint64_t r = splitmix64(&st->rng);
  float total = v->s->cusum[v->ec - 1];
  uint32_t ia = cusum_search(v->s->cusum, v->ec, to_unit((uint32_t)r) * total);
  uint32_t ib = cusum_search(v->s->cusum, v->ec, to_unit((uint32_t)(r >> 32)) * total);
  if (ib == ia) {
    ib = (ia + 1 >= v->ec) ? 0 : ia + 1;
  }
  fill_ticket(v, node_at(v, ia), node_at(v, ib), 0, out);
}

// -ln(u) for u in (0, 1]: exponent extraction + degree-4 polynomial for log2 on [1,2). |err| < 1e-4.
static inline float fast_neg_ln(float u) {
  uint32_t bits;
  memcpy(&bits, &u, sizeof(bits));
  float e = (float)((int32_t)(bits >> 23) - 127);
  bits = (bits & 0x007FFFFFu) | 0x3F800000u;
  float m;
  memcpy(&m, &bits, sizeof(m));
  float p = -0.08001088f;
  p = p * m + 0.63551112f;
  p = p * m - 2.09940228f;
  p = p * m + 4.04961689f;
  p = p * m - 2.50561466f;
  return -(e + p) * 0.69314718f;
}

// Weighted rendezvous (HRW): node i wins with probability w_i / sum(w) and, for a fixed key, keeps winning until
// its weight changes or it leaves. The runner-up is the natural, equally stable failover target.
static inline void resolve_wrdv(const struct tire_view *v, const struct tire_lb_request *rq, struct tire_ticket *out) {
  float val[NODES_CAP] __attribute__((aligned(64)));
  uint32_t kh = fmix32((uint32_t)rq->key ^ (uint32_t)(rq->key >> 32));
  for (uint32_t i = 0; i < NODES_CAP; i++) {
    uint32_t h = fmix32(kh + (i + 1) * 0x9E3779B1u);
    float u = ((float)(h >> 8) + 0.5f) * (1.0f / 16777216.0f); // (0, 1)
    val[i] = v->s->scores[i] / fast_neg_ln(u);                 // = -w / ln(u); 0 for ineligible nodes
  }
  float b1 = -1.0f;
  float b2 = -1.0f;
  uint32_t n1 = 0;
  uint32_t n2 = 0;
  for (uint32_t i = 0; i < NODES_CAP; i++) {
    float x = val[i];
    if (x > b1) {
      b2 = b1;
      n2 = n1;
      b1 = x;
      n1 = i;
    } else if (x > b2) {
      b2 = x;
      n2 = i;
    }
  }
  fill_ticket(v, n1, n2, 0, out);
}

// ---------------------------------------------------------------------------------------------------------
// batch entry point
// ---------------------------------------------------------------------------------------------------------
size_t tire_lb_batch(const struct tire_score_publisher *p, struct tire_lb_state *st, enum tire_lb_strategy strategy,
                     const struct tire_lb_request *reqs, struct tire_ticket *out, size_t n) {
  for (;;) {
    uint64_t cnt = __atomic_load_n(&p->publish_count, __ATOMIC_ACQUIRE);
    const struct tire_score_slot *s = &p->slots[cnt & TIRE_SCORE_RING_MASK];
    uint32_t s0 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
    if (s0 & 1) {
      tire_cpu_relax();
      continue;
    }
    struct tire_view v;
    v.s = s;
    v.ec = s->eligible_count > NODES_CAP ? NODES_CAP : s->eligible_count;
    v.flags = s->flags;
    v.margin = s->sticky_margin;
    v.epoch = s->topology_epoch;
    v.lease = s->lease_ttl_ms;

    if (v.ec == 0) {
      for (size_t i = 0; i < n; i++) {
        empty_ticket(&v, &out[i]);
      }
    } else {
      switch (strategy) {
      case TIRE_LB_SP2C:
        for (size_t i = 0; i < n; i++) {
          resolve_p2c(&v, st, &reqs[i], &out[i], true);
        }
        break;
      case TIRE_LB_P2C:
        for (size_t i = 0; i < n; i++) {
          resolve_p2c(&v, st, &reqs[i], &out[i], false);
        }
        break;
      case TIRE_LB_GREEDY:
        for (size_t i = 0; i < n; i++) {
          resolve_greedy(&v, &out[i]);
        }
        break;
      case TIRE_LB_RANDOM:
        for (size_t i = 0; i < n; i++) {
          resolve_random(&v, st, &out[i]);
        }
        break;
      case TIRE_LB_RR:
        for (size_t i = 0; i < n; i++) {
          resolve_rr(&v, st, &out[i]);
        }
        break;
      case TIRE_LB_WRR:
        for (size_t i = 0; i < n; i++) {
          resolve_wrr(&v, st, &out[i]);
        }
        break;
      case TIRE_LB_WRAND:
        for (size_t i = 0; i < n; i++) {
          resolve_wrand(&v, st, &out[i]);
        }
        break;
      case TIRE_LB_WRDV:
        for (size_t i = 0; i < n; i++) {
          resolve_wrdv(&v, &reqs[i], &out[i]);
        }
        break;
      case TIRE_LB_STRATEGY_COUNT:
        break;
      }
    }

    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&s->seq, __ATOMIC_RELAXED) == s0) {
      return n;
    }
  }
}

static const char *const strategy_names[TIRE_LB_STRATEGY_COUNT] = {"sp2c", "p2c", "greedy", "random",
                                                                   "rr",   "wrr", "wrand",  "wrdv"};

TIRE_API const char *tire_lb_strategy_name(enum tire_lb_strategy strategy) {
  if ((unsigned)strategy >= TIRE_LB_STRATEGY_COUNT) {
    return "unknown";
  }
  return strategy_names[strategy];
}

TIRE_API int tire_lb_strategy_parse(const char *name, enum tire_lb_strategy *out) {
  if (name == NULL || out == NULL) {
    return TIRE_ERR_INVALID_ARGUMENT;
  }
  for (int i = 0; i < TIRE_LB_STRATEGY_COUNT; i++) {
    if (strcmp(name, strategy_names[i]) == 0) {
      *out = (enum tire_lb_strategy)i;
      return TIRE_OK;
    }
  }
  return TIRE_ERR_INVALID_ARGUMENT;
}
