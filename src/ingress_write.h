// User-space implementation of the XDP writer protocol (same CAS seqlock, schema check and test-before-set as
// xdp.c). Used by tire_ingest() for external telemetry, and by tests and simulations.
#pragma once
#include "shared.h"

enum tire_ingress_result {
  TIRE_INGRESS_OK = 0,
  TIRE_INGRESS_STALE_SCHEMA = 1,
  TIRE_INGRESS_BAD_NODE = 2,
  TIRE_INGRESS_BUSY = 3 // lost the per-node seqlock race (or the node is mid-write); sample dropped like in XDP
};

static inline int tire_ingress_write(struct tire_ingress *g, uint32_t node, uint16_t schema_gen, const float *metrics) {
  if (node >= NODES_CAP) {
    return TIRE_INGRESS_BAD_NODE;
  }
  if (schema_gen != (uint16_t)__atomic_load_n(&g->schema_gen, __ATOMIC_RELAXED)) {
    return TIRE_INGRESS_STALE_SCHEMA;
  }
  uint32_t tile = node >> 4;
  uint32_t lane = node & 15;
  uint32_t *sp = &g->seq[tile][lane];
  uint32_t s = __atomic_load_n(sp, __ATOMIC_RELAXED);
  if (s & 1) {
    return TIRE_INGRESS_BUSY;
  }
  if (!__atomic_compare_exchange_n(sp, &s, s + 1, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
    return TIRE_INGRESS_BUSY;
  }
  for (int i = 0; i < METRICS_CAP; i++) {
    g->nodes[node].m[i] = metrics[i];
  }
  __atomic_store_n(sp, s + 2, __ATOMIC_RELEASE);
  uint64_t abit = 1ULL << (node & 63);
  uint64_t dbit = 1ULL << (tile & 63);
  uint64_t *aw = &g->alive_nodes[node >> 6];
  uint64_t *dw = &g->dirty_tiles[tile >> 6];
  if (!(__atomic_load_n(aw, __ATOMIC_RELAXED) & abit)) {
    __atomic_fetch_or(aw, abit, __ATOMIC_SEQ_CST);
  }
  if (!(__atomic_load_n(dw, __ATOMIC_RELAXED) & dbit)) {
    __atomic_fetch_or(dw, dbit, __ATOMIC_SEQ_CST);
  }
  return TIRE_INGRESS_OK;
}
