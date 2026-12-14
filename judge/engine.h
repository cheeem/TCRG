#pragma once
#include <pthread.h>
#include "shared.h"
#include "config.h"
#include "publisher.h"
#include "util.h"

#define VM_STEP_WORKED  1u   // something was processed (don't idle)
#define VM_STEP_CHANGED 2u   // scores changed (publish)

struct vm_engine {
  struct vm_cfg cfg;                                   // private immutable snapshot
  struct vm_ingress *ing;
  const struct vm_cfg_store *cfg_store;
  uint64_t cfg_seen;

  // Per-node smoothed history: the "prev" of the old design, but time-constant based (spike memory).
  float trend[TILES_LEN][METRICS_CAP][TILE_WIDTH] __attribute__((aligned(64)));
  float mean[METRICS_CAP]        __attribute__((aligned(64)));
  float variance[METRICS_CAP]    __attribute__((aligned(64)));
  float inv_std[METRICS_CAP]     __attribute__((aligned(64)));
  float scores[NODES_CAP]        __attribute__((aligned(64)));
  uint16_t eligible_ids[NODES_CAP] __attribute__((aligned(64)));

  uint64_t active[NODE_MASK_WORDS];       // scorer-private effective membership (liveness applied)
  uint64_t force_tiles[TILE_MASK_WORDS];  // tiles to re-score regardless of dirty (joins, leaves, retries)
  uint64_t tile_ts[TILES_LEN];
  uint16_t prev_ok[TILES_LEN];            // lanes whose trend is valid
  uint16_t valid[TILES_LEN];              // lanes that passed the breaker last pass (baseline population)
  uint8_t  miss[NODES_CAP];

  uint32_t eligible_count, active_count;
  uint64_t next_epoch_ns;
  bool initialized, need_cold, need_full, need_baseline, active_dirty;

  // stats
  uint64_t st_tiles, st_cold_starts, st_full_sweeps, st_snapshot_retries, st_publishes, st_joins, st_leaves;
};

void     vm_engine_init(struct vm_engine *e, struct vm_ingress *ing, const struct vm_cfg_store *cs);
unsigned vm_engine_step(struct vm_engine *e, uint64_t now_ns);
void     vm_engine_publish(struct vm_engine *e, struct vm_publisher *pub, uint64_t now_ns);

// ---- scorer thread -----------------------------------------------------------
enum vm_wait_mode { VM_WAIT_SPIN = 0, VM_WAIT_SLEEP = 1 };

struct vm_runtime_opts {
  int cpu;                    // -1: don't pin
  enum vm_wait_mode wait;
  uint32_t sleep_ns;          // VM_WAIT_SLEEP: fixed cadence (old design: 100000)
  uint32_t min_publish_ns;    // coalesce bursts: at most one publish per interval (0 = every change)
  uint32_t idle_park_ns;      // VM_WAIT_SPIN: after this long with no work, park with nanosleep ...
  uint32_t park_sleep_ns;     // ... of this length, until work shows up again
};

struct vm_runtime {
  pthread_t th;
  struct vm_engine *engine;
  struct vm_publisher *pub;
  struct vm_runtime_opts opts;
  int run;
};

static inline void vm_runtime_opts_default(struct vm_runtime_opts *o) {
  o->cpu = -1; o->wait = VM_WAIT_SPIN; o->sleep_ns = 100000;
  o->min_publish_ns = 10000; o->idle_park_ns = 2000000; o->park_sleep_ns = 50000;
}

int  vm_runtime_start(struct vm_runtime *rt, struct vm_ingress *ing, struct vm_cfg_store *cs,
                      struct vm_publisher *pub, const struct vm_runtime_opts *opts);
void vm_runtime_stop(struct vm_runtime *rt);
