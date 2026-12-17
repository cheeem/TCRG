#pragma once
#include <pthread.h>
#include <string.h>
#include "shared.h"
#include "config.h"
#include "strategy.h"
#include "util.h"

#define VM_STEP_WORKED 1u  // something was processed (don't idle)
#define VM_STEP_CHANGED 2u // scores changed (publish)

// ---------------------------------------------------------------------------
// Score publisher: scorer -> transport threads, 4-slot ring. (Data structure only; the consumer
// side, i.e. everything that turns a slot into a routing ticket, lives in router.c.)
// ---------------------------------------------------------------------------
#define VM_SCORE_RING_SLOTS 4
#define VM_SCORE_RING_MASK (VM_SCORE_RING_SLOTS - 1)

#define VM_FLAG_STICKY (1u << 0)
#define VM_FLAG_DEGRADED (1u << 1)
#define VM_FLAG_NO_BACKUP (1u << 2)
#define VM_FLAG_NO_NODE (1u << 3)

struct vm_score_slot {
  uint32_t seq; // per-slot seqlock: a reader detects being lapped, no timing assumptions
  uint32_t eligible_count;
  uint32_t active_count;
  uint32_t flags;
  uint64_t publish_ns;
  float sticky_margin;
  uint16_t topology_epoch;
  uint16_t lease_ttl_ms;
  float scores[NODES_CAP] __attribute__((aligned(64)));          // 0 == ineligible
  uint16_t eligible_ids[NODES_CAP] __attribute__((aligned(64))); // compact list of score > 0
  float cum[NODES_CAP] __attribute__((aligned(64)));             // prefix sums of scores in list order (VM_NEEDS_CUM)
} __attribute__((aligned(64)));

struct vm_score_publisher {
  uint64_t publish_count __attribute__((aligned(64))); // alone on its line; slot = count & MASK
  uint32_t topology_epoch;
  struct vm_score_slot slots[VM_SCORE_RING_SLOTS] __attribute__((aligned(64)));
};

static inline void vm_set_topology_epoch(struct vm_score_publisher *p, uint16_t epoch) {
  __atomic_store_n(&p->topology_epoch, epoch, __ATOMIC_RELAXED);
}

// Single writer (the scorer). `cum` may be NULL when no strategy needs it.
static inline __attribute__((always_inline)) void vm_score_publish(struct vm_score_publisher *p, const float *scores,
                                                                   const uint16_t *ids, const float *cum,
                                                                   uint32_t n_eligible, uint32_t n_active,
                                                                   uint32_t flags, uint16_t lease_ms,
                                                                   float sticky_margin, uint64_t now_ns) {
  uint64_t cnt = __atomic_load_n(&p->publish_count, __ATOMIC_RELAXED);
  struct vm_score_slot *s = &p->slots[(cnt + 1) & VM_SCORE_RING_MASK];
  uint32_t sq = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
  __atomic_store_n(&s->seq, sq + 1, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  memcpy(s->scores, scores, sizeof(float) * NODES_CAP);
  memcpy(s->eligible_ids, ids, sizeof(uint16_t) * n_eligible);
  if (cum != NULL) {
    memcpy(s->cum, cum, sizeof(float) * n_eligible);
  }
  s->eligible_count = n_eligible;
  s->active_count = n_active;
  s->flags = flags;
  s->publish_ns = now_ns;
  s->sticky_margin = sticky_margin;
  s->lease_ttl_ms = lease_ms;
  s->topology_epoch = (uint16_t)__atomic_load_n(&p->topology_epoch, __ATOMIC_RELAXED);
  __atomic_store_n(&s->seq, sq + 2, __ATOMIC_RELEASE);
  __atomic_store_n(&p->publish_count, cnt + 1, __ATOMIC_RELEASE);
}

// Tear-free copy of the latest scores (diagnostics and tests; transports use router.h).
static inline uint32_t vm_score_copy(const struct vm_score_publisher *p, float *dst, uint32_t *active) {
  for (;;) {
    uint64_t cnt = __atomic_load_n(&p->publish_count, __ATOMIC_ACQUIRE);
    const struct vm_score_slot *s = &p->slots[cnt & VM_SCORE_RING_MASK];
    uint32_t s0 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
    if (s0 & 1) {
      vm_cpu_relax();
      continue;
    }
    memcpy(dst, s->scores, sizeof(float) * NODES_CAP);
    uint32_t ec = s->eligible_count;
    uint32_t ac = s->active_count;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&s->seq, __ATOMIC_RELAXED) == s0) {
      if (active != NULL) {
        *active = ac;
      }
      return ec;
    }
  }
}

struct vm_engine {
  struct vm_cfg cfg; // private immutable snapshot
  struct vm_ingress *ing;
  const struct vm_cfg_store *cfg_store;
  uint64_t cfg_seen;

  // Per-node smoothed history: the "prev" of the old design, but time-constant based (spike memory).
  float trend[TILES_LEN][METRICS_CAP][TILE_WIDTH] __attribute__((aligned(64)));
  float mean[METRICS_CAP] __attribute__((aligned(64)));
  float variance[METRICS_CAP] __attribute__((aligned(64)));
  float inv_std[METRICS_CAP] __attribute__((aligned(64)));
  float scores[NODES_CAP] __attribute__((aligned(64)));
  uint16_t eligible_ids[NODES_CAP] __attribute__((aligned(64)));
  float cum[NODES_CAP] __attribute__((aligned(64)));

  uint64_t active[NODE_MASK_WORDS];      // scorer-private effective membership (liveness applied)
  uint64_t force_tiles[TILE_MASK_WORDS]; // tiles to re-score regardless of dirty (joins, leaves, retries)
  uint64_t tile_ts[TILES_LEN];
  uint16_t prev_ok[TILES_LEN]; // lanes whose trend is valid
  uint16_t valid[TILES_LEN];   // lanes that passed the breaker last pass (baseline population)
  uint8_t miss[NODES_CAP];

  uint32_t eligible_count;
  uint32_t active_count;
  uint64_t next_epoch_ns;
  uint64_t cold_not_before_ns;
  bool initialized;
  bool need_cold;
  bool need_full;
  bool need_baseline;
  bool active_dirty;

  // stats
  uint64_t st_tiles;
  uint64_t st_cold_starts;
  uint64_t st_full_sweeps;
  uint64_t st_snapshot_retries;
  uint64_t st_publishes;
  uint64_t st_joins;
  uint64_t st_leaves;
};

void vm_engine_init(struct vm_engine *e, struct vm_ingress *ing, const struct vm_cfg_store *cs);
unsigned vm_engine_step(struct vm_engine *e, uint64_t now_ns);
void vm_engine_publish(struct vm_engine *e, struct vm_score_publisher *pub, uint64_t now_ns);

// ---- scorer thread -----------------------------------------------------------
enum vm_wait_mode {
  VM_WAIT_SPIN = 0,
  VM_WAIT_SLEEP = 1
};

struct vm_runtime_opts {
  int cpu; // -1: don't pin
  enum vm_wait_mode wait;
  uint32_t sleep_ns;       // VM_WAIT_SLEEP: fixed cadence (old design: 100000)
  uint32_t min_publish_ns; // coalesce bursts: at most one publish per interval (0 = every change)
  uint32_t idle_park_ns;   // VM_WAIT_SPIN: after this long with no work, park with nanosleep ...
  uint32_t park_sleep_ns;  // ... of this length, until work shows up again
};

struct vm_runtime {
  pthread_t th;
  struct vm_engine *engine;
  struct vm_score_publisher *pub;
  struct vm_runtime_opts opts;
  int run;
};

static inline void vm_runtime_opts_default(struct vm_runtime_opts *o) {
  o->cpu = -1;
  o->wait = VM_WAIT_SPIN;
  o->sleep_ns = 100000;
  o->min_publish_ns = 10000;
  o->idle_park_ns = 2000000;
  o->park_sleep_ns = 50000;
}

int vm_runtime_start(struct vm_runtime *rt, struct vm_ingress *ing, struct vm_cfg_store *cs,
                     struct vm_score_publisher *pub, const struct vm_runtime_opts *opts);
void vm_runtime_stop(struct vm_runtime *rt);
