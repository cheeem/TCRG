// Scorer -> client publication ring + Sticky Power-of-Two-Choices ticket resolver.
#pragma once
#include <string.h>
#include "shared.h"
#include "util.h"

#define SCORE_RING_SLOTS 4
#define SCORE_RING_MASK  (SCORE_RING_SLOTS - 1)
#define NO_NODE          0xFFFF

#define VM_FLAG_STICKY    (1u << 0)
#define VM_FLAG_DEGRADED  (1u << 1)
#define VM_FLAG_NO_BACKUP (1u << 2)
#define VM_FLAG_NO_NODE   (1u << 3)   // nothing eligible: primary == NO_NODE

struct vm_pub_slot {
  uint32_t seq;               // per-slot seqlock: readers detect being lapped, no timing assumptions
  uint32_t eligible_count;
  uint32_t active_count;
  uint32_t flags;             // VM_FLAG_DEGRADED for the cluster
  uint64_t publish_ns;
  float    sticky_margin;
  uint16_t topology_epoch;
  uint16_t lease_ttl_ms;
  float    scores[NODES_CAP]        __attribute__((aligned(64)));  // 0 == ineligible
  uint16_t eligible_ids[NODES_CAP]  __attribute__((aligned(64)));  // compact list of score > 0
} __attribute__((aligned(64)));

struct vm_publisher {
  uint64_t publish_count __attribute__((aligned(64)));   // alone on its line; slot = count & MASK
  uint32_t topology_epoch;                               // control plane -> scorer -> slot header
  struct vm_pub_slot slots[SCORE_RING_SLOTS] __attribute__((aligned(64)));
};

struct vm_ticket {
  uint16_t primary_node_index;
  uint16_t backup_node_index;
  uint16_t topology_epoch;
  uint16_t lease_ttl_ms;
  uint32_t primary_score_fixed;   // score * 100
  uint32_t flags;
} __attribute__((packed));
_Static_assert(sizeof(struct vm_ticket) == 16, "ticket must be 16 bytes");

struct vm_client { uint64_t rng; };   // one per transport thread (no shared RNG state)

static inline void vm_client_init(struct vm_client *c, uint64_t seed) { c->rng = seed ? seed : 0x9E3779B97F4A7C15ULL; }

static inline void vm_set_topology_epoch(struct vm_publisher *p, uint16_t e) {
  __atomic_store_n(&p->topology_epoch, e, __ATOMIC_RELAXED);
}

// ---- writer (single scorer thread) --------------------------------------
static inline void vm_publish(struct vm_publisher *p, const float *scores, const uint16_t *ids,
                              uint32_t n_eligible, uint32_t n_active, uint32_t flags,
                              uint16_t lease_ms, float sticky_margin, uint64_t now_ns) {
  uint64_t cnt = __atomic_load_n(&p->publish_count, __ATOMIC_RELAXED);
  struct vm_pub_slot *s = &p->slots[(cnt + 1) & SCORE_RING_MASK];
  uint32_t sq = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
  __atomic_store_n(&s->seq, sq + 1, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  memcpy(s->scores, scores, sizeof(float) * NODES_CAP);
  memcpy(s->eligible_ids, ids, sizeof(uint16_t) * n_eligible);
  s->eligible_count = n_eligible; s->active_count = n_active; s->flags = flags;
  s->publish_ns = now_ns; s->sticky_margin = sticky_margin; s->lease_ttl_ms = lease_ms;
  s->topology_epoch = (uint16_t)__atomic_load_n(&p->topology_epoch, __ATOMIC_RELAXED);
  __atomic_store_n(&s->seq, sq + 2, __ATOMIC_RELEASE);
  __atomic_store_n(&p->publish_count, cnt + 1, __ATOMIC_RELEASE);
}

// ---- reader helpers ---------------------------------------------------------
static inline uint64_t vm_splitmix64(uint64_t *s) {
  uint64_t z = (*s += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

// Tear-free copy of the latest scores (diagnostics/tests; the hot path is vm_get_ticket_batch).
static inline uint32_t vm_pub_copy_scores(const struct vm_publisher *p, float *dst, uint32_t *active) {
  for (;;) {
    uint64_t cnt = __atomic_load_n(&p->publish_count, __ATOMIC_ACQUIRE);
    const struct vm_pub_slot *s = &p->slots[cnt & SCORE_RING_MASK];
    uint32_t s0 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
    if (s0 & 1) { vm_cpu_relax(); continue; }
    memcpy(dst, s->scores, sizeof(float) * NODES_CAP);
    uint32_t ec = s->eligible_count, ac = s->active_count;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&s->seq, __ATOMIC_RELAXED) == s0) { if (active) *active = ac; return ec; }
  }
}

// Resolve n tickets against ONE consistent slot. last_nodes[i] (optional) is the client's
// previous primary for request i (NO_NODE if none). Wait-free except for the retry if the
// slot was overwritten mid-batch (needs a reader stalled for >= 3 publishes; detected, not assumed away).
static inline size_t vm_get_ticket_batch(const struct vm_publisher *p, struct vm_client *cl,
                                         const uint16_t *last_nodes, struct vm_ticket *out, size_t n) {
  for (;;) {
    uint64_t cnt = __atomic_load_n(&p->publish_count, __ATOMIC_ACQUIRE);
    const struct vm_pub_slot *s = &p->slots[cnt & SCORE_RING_MASK];
    uint32_t s0 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
    if (s0 & 1) { vm_cpu_relax(); continue; }

    uint32_t ec = s->eligible_count; if (ec > NODES_CAP) ec = NODES_CAP;   // may be torn until validated
    uint32_t base_flags = s->flags;
    float margin = s->sticky_margin;
    uint16_t epoch = s->topology_epoch, lease = s->lease_ttl_ms;
    uint64_t rng = cl->rng;

    for (size_t i = 0; i < n; i++) {
      struct vm_ticket t;
      t.topology_epoch = epoch; t.lease_ttl_ms = lease;
      if (ec == 0) {
        t.primary_node_index = NO_NODE; t.backup_node_index = NO_NODE;
        t.primary_score_fixed = 0; t.flags = base_flags | VM_FLAG_NO_NODE | VM_FLAG_DEGRADED | VM_FLAG_NO_BACKUP;
        out[i] = t; continue;
      }
      uint64_t r = vm_splitmix64(&rng);
      // multiply-shift range reduction (no modulo); ib drawn from [0, ec-1) then shifted past ia => distinct
      uint32_t ia = (uint32_t)(((r & 0xFFFFFFFFULL) * ec) >> 32);
      uint32_t ib = ia;
      if (ec > 1) { ib = (uint32_t)(((r >> 32) * (ec - 1)) >> 32); ib += (ib >= ia); }
      uint32_t na = s->eligible_ids[ia] & (NODES_CAP - 1), nb = s->eligible_ids[ib] & (NODES_CAP - 1);
      float sa = s->scores[na], sb = s->scores[nb];
      uint32_t best = (sa >= sb) ? na : nb, second = (sa >= sb) ? nb : na;
      float bs = (sa >= sb) ? sa : sb;

      uint32_t primary = best, backup = second, flags = base_flags;
      uint32_t last = last_nodes ? last_nodes[i] : NO_NODE;
      if (last < NODES_CAP) {
        float ls = s->scores[last];
        if (ls > 0.0f && ls + margin >= bs) {           // additive hysteresis: unit-independent of base_score
          primary = last; backup = (best != last) ? best : second; flags |= VM_FLAG_STICKY;
        }
      }
      if (backup == primary) flags |= VM_FLAG_NO_BACKUP;
      float ps = s->scores[primary];
      if (!(ps > 0.0f)) ps = 0.0f; if (ps > 4e7f) ps = 4e7f;
      t.primary_node_index = (uint16_t)primary; t.backup_node_index = (uint16_t)backup;
      t.primary_score_fixed = (uint32_t)(ps * 100.0f + 0.5f); t.flags = flags;
      out[i] = t;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&s->seq, __ATOMIC_RELAXED) != s0) continue;   // lapped: redo the batch
    cl->rng = rng;
    return n;
  }
}

static inline struct vm_ticket vm_get_ticket(const struct vm_publisher *p, struct vm_client *cl, uint16_t last_node) {
  struct vm_ticket t; vm_get_ticket_batch(p, cl, &last_node, &t, 1); return t;
}
