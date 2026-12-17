// Consumer side of the score publisher: turns the latest published scores into 16-byte tickets.
// Each algorithm is a tiny always-inline "resolver" for ONE request; VM_DEFINE_ROUTER wraps it in the
// shared seqlock-validated batch loop, so every strategy pays exactly the same snapshot cost.
#include <math.h>
#include "router_algos.h"

struct vm_view {
  const struct vm_score_slot *s;
  uint32_t ec;
  uint32_t flags;
  float margin;
  uint16_t epoch;
  uint16_t lease;
};

#define VM_INLINE static inline __attribute__((always_inline))

void vm_route_state_init(struct vm_route_state *st, uint64_t seed) {
  memset(st, 0, sizeof(*st));
  st->rng = seed ? seed : 0x9E3779B97F4A7C15ULL;
}

VM_INLINE uint64_t splitmix64(uint64_t *s) {
  uint64_t z = (*s += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

// multiply-shift range reduction: uniform in [0, n) without a modulo
VM_INLINE uint32_t reduce32(uint32_t r, uint32_t n) {
  return (uint32_t)(((uint64_t)r * n) >> 32);
}

VM_INLINE uint32_t fmix32(uint32_t h) {
  h ^= h >> 16;
  h *= 0x85EBCA6Bu;
  h ^= h >> 13;
  h *= 0xC2B2AE35u;
  h ^= h >> 16;
  return h;
}

VM_INLINE float to_unit(uint32_t r) {
  return (float)(r >> 8) * (1.0f / 16777216.0f); // [0, 1)
}

VM_INLINE void fill_ticket(const struct vm_view *v, uint32_t primary, uint32_t backup, uint32_t extra_flags,
                           struct vm_ticket *t) {
  float ps = v->s->scores[primary & (NODES_CAP - 1)];
  if (!(ps > 0.0f)) {
    ps = 0.0f;
  }
  if (ps > 4e7f) {
    ps = 4e7f;
  }
  uint32_t flags = v->flags | extra_flags;
  if (backup == primary) {
    flags |= VM_FLAG_NO_BACKUP;
  }
  t->primary_node_index = (uint16_t)primary;
  t->backup_node_index = (uint16_t)backup;
  t->topology_epoch = v->epoch;
  t->lease_ttl_ms = v->lease;
  t->primary_score_fixed = (uint32_t)(ps * 100.0f + 0.5f);
  t->flags = flags;
}

VM_INLINE void empty_ticket(const struct vm_view *v, struct vm_ticket *t) {
  t->primary_node_index = NO_NODE;
  t->backup_node_index = NO_NODE;
  t->topology_epoch = v->epoch;
  t->lease_ttl_ms = v->lease;
  t->primary_score_fixed = 0;
  t->flags = v->flags | VM_FLAG_NO_NODE | VM_FLAG_DEGRADED | VM_FLAG_NO_BACKUP;
}

VM_INLINE uint32_t node_at(const struct vm_view *v, uint32_t idx) {
  return v->s->eligible_ids[idx] & (NODES_CAP - 1); // masked: slot may be torn until validated
}

// ---------------------------------------------------------------------------
// resolvers
// ---------------------------------------------------------------------------
VM_INLINE void resolve_random(const struct vm_view *v, struct vm_route_state *st, const struct vm_route_req *rq,
                              struct vm_ticket *out) {
  (void)rq;
  uint64_t r = splitmix64(&st->rng);
  uint32_t ia = reduce32((uint32_t)r, v->ec);
  uint32_t ib = ia;
  if (v->ec > 1) {
    ib = reduce32((uint32_t)(r >> 32), v->ec - 1);
    ib += (ib >= ia);
  }
  fill_ticket(v, node_at(v, ia), node_at(v, ib), 0, out);
}

VM_INLINE void resolve_rr(const struct vm_view *v, struct vm_route_state *st, const struct vm_route_req *rq,
                          struct vm_ticket *out) {
  (void)rq;
  uint32_t c = st->rr_cursor++;
  uint32_t ia = c % v->ec;
  uint32_t ib = (c + 1) % v->ec;
  fill_ticket(v, node_at(v, ia), node_at(v, ib), 0, out);
}

VM_INLINE void resolve_greedy(const struct vm_view *v, struct vm_route_state *st, const struct vm_route_req *rq,
                              struct vm_ticket *out) {
  (void)st;
  (void)rq;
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

VM_INLINE void resolve_p2c_common(const struct vm_view *v, struct vm_route_state *st, const struct vm_route_req *rq,
                                  struct vm_ticket *out, bool sticky) {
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
      extra = VM_FLAG_STICKY;
    }
  }
  fill_ticket(v, primary, backup, extra, out);
}

VM_INLINE void resolve_p2c(const struct vm_view *v, struct vm_route_state *st, const struct vm_route_req *rq,
                           struct vm_ticket *out) {
  resolve_p2c_common(v, st, rq, out, false);
}

VM_INLINE void resolve_sp2c(const struct vm_view *v, struct vm_route_state *st, const struct vm_route_req *rq,
                            struct vm_ticket *out) {
  resolve_p2c_common(v, st, rq, out, true);
}

// Smooth weighted round robin (nginx): every pick adds each weight to its running value, takes the
// largest, and subtracts the total from the winner. Deterministic, evenly interleaved, O(eligible).
VM_INLINE void resolve_wrr(const struct vm_view *v, struct vm_route_state *st, const struct vm_route_req *rq,
                           struct vm_ticket *out) {
  (void)rq;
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
VM_INLINE uint32_t cum_search(const float *cum, uint32_t ec, float r) {
  uint32_t lo = 0;
  uint32_t hi = ec - 1;
  while (lo < hi) {
    uint32_t mid = (lo + hi) >> 1;
    if (cum[mid] > r) {
      hi = mid;
    } else {
      lo = mid + 1;
    }
  }
  return lo;
}

VM_INLINE void resolve_wrand(const struct vm_view *v, struct vm_route_state *st, const struct vm_route_req *rq,
                             struct vm_ticket *out) {
  (void)rq;
  uint64_t r = splitmix64(&st->rng);
  float total = v->s->cum[v->ec - 1];
  uint32_t ia = cum_search(v->s->cum, v->ec, to_unit((uint32_t)r) * total);
  uint32_t ib = cum_search(v->s->cum, v->ec, to_unit((uint32_t)(r >> 32)) * total);
  if (ib == ia) {
    ib = (ia + 1 >= v->ec) ? 0 : ia + 1;
  }
  fill_ticket(v, node_at(v, ia), node_at(v, ib), 0, out);
}

// -ln(u) for u in (0, 1]: exponent extraction + degree-4 polynomial for log2 on [1,2). |err| < 1e-4.
VM_INLINE float fast_neg_ln(float u) {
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

// Weighted rendezvous (HRW): node i wins with probability w_i / sum(w) and, for a fixed key, keeps winning
// until its weight changes or it leaves. The runner-up is the natural, equally stable failover target.
VM_INLINE void resolve_wrdv(const struct vm_view *v, struct vm_route_state *st, const struct vm_route_req *rq,
                            struct vm_ticket *out) {
  (void)st;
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

// ---------------------------------------------------------------------------
// shared batch loop: one seqlock-validated snapshot per batch, retried if the slot was lapped
// ---------------------------------------------------------------------------
#define VM_DEFINE_ROUTER(NAME, RESOLVE)                                                                                \
  size_t vm_route_##NAME(const struct vm_score_publisher *p, struct vm_route_state *st,                                \
                         const struct vm_route_req *reqs, struct vm_ticket *out, size_t n) {                           \
    for (;;) {                                                                                                         \
      uint64_t cnt = __atomic_load_n(&p->publish_count, __ATOMIC_ACQUIRE);                                             \
      const struct vm_score_slot *s = &p->slots[cnt & VM_SCORE_RING_MASK];                                             \
      uint32_t s0 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);                                                        \
      if (s0 & 1) {                                                                                                    \
        vm_cpu_relax();                                                                                                \
        continue;                                                                                                      \
      }                                                                                                                \
      struct vm_view v;                                                                                                \
      v.s = s;                                                                                                         \
      v.ec = s->eligible_count > NODES_CAP ? NODES_CAP : s->eligible_count;                                            \
      v.flags = s->flags;                                                                                              \
      v.margin = s->sticky_margin;                                                                                     \
      v.epoch = s->topology_epoch;                                                                                     \
      v.lease = s->lease_ttl_ms;                                                                                       \
      for (size_t i = 0; i < n; i++) {                                                                                 \
        if (v.ec == 0) {                                                                                               \
          empty_ticket(&v, &out[i]);                                                                                   \
        } else {                                                                                                       \
          RESOLVE(&v, st, &reqs[i], &out[i]);                                                                          \
        }                                                                                                              \
      }                                                                                                                \
      __atomic_thread_fence(__ATOMIC_ACQUIRE);                                                                         \
      if (__atomic_load_n(&s->seq, __ATOMIC_RELAXED) == s0) {                                                          \
        return n;                                                                                                      \
      }                                                                                                                \
    }                                                                                                                  \
  }

VM_DEFINE_ROUTER(sp2c, resolve_sp2c)
VM_DEFINE_ROUTER(p2c, resolve_p2c)
VM_DEFINE_ROUTER(greedy, resolve_greedy)
VM_DEFINE_ROUTER(random, resolve_random)
VM_DEFINE_ROUTER(rr, resolve_rr)
VM_DEFINE_ROUTER(wrr, resolve_wrr)
VM_DEFINE_ROUTER(wrand, resolve_wrand)
VM_DEFINE_ROUTER(wrdv, resolve_wrdv)

const struct vm_strategy_desc vm_strategies[] = {
    {"sp2c", vm_route_sp2c}, {"p2c", vm_route_p2c}, {"greedy", vm_route_greedy}, {"random", vm_route_random},
    {"rr", vm_route_rr},     {"wrr", vm_route_wrr}, {"wrand", vm_route_wrand},   {"wrdv", vm_route_wrdv},
};
const size_t vm_strategies_len = sizeof(vm_strategies) / sizeof(vm_strategies[0]);
