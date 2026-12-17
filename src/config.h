// Immutable config snapshots published through a 4-slot ring (control plane -> scorer).
#pragma once
#include <string.h>
#include <math.h>
#include "shared.h"
#include "util.h"

#define CONFIG_RING_SLOTS 4
#define CONFIG_RING_MASK (CONFIG_RING_SLOTS - 1)

struct vm_cfg {
  uint64_t schema_gen; // bumped when metric slots are remapped/added/removed -> cold re-seed
  uint64_t policy_gen; // bumped on any other change -> full re-score, state preserved
  uint32_t metrics_len;
  uint32_t node_timeout_ms;    // node is dropped after this long without telemetry
  uint32_t baseline_period_ms; // fleet EWMA + liveness epoch (default 50)
  uint32_t lease_healthy_ms;
  uint32_t lease_degraded_ms;
  uint32_t schema_settle_ms; // after a schema change, wait this long for nodes to re-report before cold start

  float lambda_outlier; // lambda: ONE-SIDED quadratic penalty on bad-direction z
  float gamma_spike;    // gamma : quadratic penalty on bad-direction deviation from the node's own trend
  float base_score;     // B0
  float fleet_alpha;    // EWMA alpha for fleet mean/variance (per baseline period)
  float z_clip;         // |z| clamp: bounds influence of any one metric
  float trend_tau_ms;   // time constant of per-node trend (spike memory)
  float std_floor_rel;  // sigma >= std_floor_rel * |mean|
  float sticky_margin;  // additive score margin for sticky routing
  float degraded_ratio; // cluster degraded if eligible < ratio * active
  float _rsvd_f[3];

  float weight[METRICS_CAP] __attribute__((aligned(64)));  // >0: higher is better, <0: lower is better
  float bad_dir[METRICS_CAP] __attribute__((aligned(64))); // derived: -sign(weight)
  float min[METRICS_CAP] __attribute__((aligned(64)));     // circuit breaker (finite)
  float max[METRICS_CAP] __attribute__((aligned(64)));
  float std_floor_abs[METRICS_CAP] __attribute__((aligned(64)));
} __attribute__((aligned(64)));

static inline void vm_cfg_defaults(struct vm_cfg *c) {
  memset(c, 0, sizeof(*c));
  c->schema_gen = 1;
  c->policy_gen = 1;
  c->metrics_len = METRICS_CAP;
  c->node_timeout_ms = 1000;
  c->baseline_period_ms = 50;
  c->lease_healthy_ms = 250;
  c->lease_degraded_ms = 25;
  c->schema_settle_ms = 100;
  c->lambda_outlier = 0.15f;
  c->gamma_spike = 0.25f;
  c->base_score = 100.0f;
  c->fleet_alpha = 0.05f;
  c->z_clip = 6.0f;
  c->trend_tau_ms = 500.0f;
  c->std_floor_rel = 0.01f;
  c->sticky_margin = 5.0f; // score units (z-units * |w|), NOT a ratio of base_score
  c->degraded_ratio = 0.5f;
  for (int m = 0; m < METRICS_CAP; m++) {
    c->weight[m] = -1.0f;
    c->min[m] = -1e30f;
    c->max[m] = 1e30f;
    c->std_floor_abs[m] = 1e-3f;
  }
}

// Derives bad_dir and guarantees the invariants the SIMD kernels rely on:
// finite breaker bounds (=> in-range implies finite), sane clamps.
static inline void vm_cfg_finalize(struct vm_cfg *c) {
  if (c->metrics_len > METRICS_CAP) {
    c->metrics_len = METRICS_CAP;
  }
  if (!(c->z_clip > 0.0f)) {
    c->z_clip = 6.0f;
  }
  if (!(c->trend_tau_ms > 0.0f)) {
    c->trend_tau_ms = 500.0f;
  }
  if (c->baseline_period_ms == 0) {
    c->baseline_period_ms = 50;
  }
  for (int m = 0; m < METRICS_CAP; m++) {
    float w = c->weight[m];
    c->bad_dir[m] = (w < 0.0f) ? 1.0f : (w > 0.0f ? -1.0f : 0.0f);
    if (!isfinite(c->min[m])) {
      c->min[m] = -1e30f;
    }
    if (!isfinite(c->max[m])) {
      c->max[m] = 1e30f;
    }
    if (!(c->std_floor_abs[m] > 0.0f)) {
      c->std_floor_abs[m] = 1e-6f;
    }
  }
}

struct vm_cfg_slot {
  uint32_t seq;      // per-slot seqlock (detects a writer lapping a slow reader)
  struct vm_cfg cfg; // aligned(64) -> starts on the next line
} __attribute__((aligned(64)));

struct vm_cfg_store {
  uint64_t publish_count __attribute__((aligned(64))); // monotonic; slot = count & MASK. Never aliases.
  uint32_t writer_busy;                                // non-blocking try-lock for control-plane writers
  struct vm_cfg_slot slots[CONFIG_RING_SLOTS] __attribute__((aligned(64)));
};

enum vm_cfg_change {
  VM_CFG_POLICY = 0,
  VM_CFG_SCHEMA = 1
};

static inline void vm_cfg_store_init(struct vm_cfg_store *s, const struct vm_cfg *initial) {
  memset(s, 0, sizeof(*s));
  struct vm_cfg tmp = *initial;
  vm_cfg_finalize(&tmp);
  if (!tmp.schema_gen) {
    tmp.schema_gen = 1;
  }
  if (!tmp.policy_gen) {
    tmp.policy_gen = 1;
  }
  s->slots[0].cfg = tmp;
}

// Control plane. Never blocks: returns false if another publisher is mid-flight.
static inline bool vm_cfg_publish(struct vm_cfg_store *s, const struct vm_cfg *next, enum vm_cfg_change kind) {
  if (__atomic_exchange_n(&s->writer_busy, 1, __ATOMIC_ACQUIRE)) {
    return false;
  }
  uint64_t cnt = __atomic_load_n(&s->publish_count, __ATOMIC_RELAXED);
  const struct vm_cfg *cur = &s->slots[cnt & CONFIG_RING_MASK].cfg;
  struct vm_cfg tmp = *next;
  tmp.schema_gen = cur->schema_gen + (kind == VM_CFG_SCHEMA ? 1 : 0);
  tmp.policy_gen = cur->policy_gen + 1;
  vm_cfg_finalize(&tmp);

  struct vm_cfg_slot *dst = &s->slots[(cnt + 1) & CONFIG_RING_MASK];
  uint32_t sq = __atomic_load_n(&dst->seq, __ATOMIC_RELAXED);
  __atomic_store_n(&dst->seq, sq + 1, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  memcpy(&dst->cfg, &tmp, sizeof(tmp));
  __atomic_store_n(&dst->seq, sq + 2, __ATOMIC_RELEASE);
  __atomic_store_n(&s->publish_count, cnt + 1, __ATOMIC_RELEASE);
  __atomic_store_n(&s->writer_busy, 0, __ATOMIC_RELEASE);
  return true;
}

// Scorer side: tear-free copy of the newest snapshot. Returns the publish_count it belongs to.
static inline uint64_t vm_cfg_read(const struct vm_cfg_store *s, struct vm_cfg *dst) {
  for (;;) {
    uint64_t cnt = __atomic_load_n(&s->publish_count, __ATOMIC_ACQUIRE);
    const struct vm_cfg_slot *sl = &s->slots[cnt & CONFIG_RING_MASK];
    uint32_t s0 = __atomic_load_n(&sl->seq, __ATOMIC_ACQUIRE);
    if (s0 & 1) {
      vm_cpu_relax();
      continue;
    }
    memcpy(dst, &sl->cfg, sizeof(*dst));
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&sl->seq, __ATOMIC_RELAXED) == s0) {
      return cnt;
    }
  }
}
