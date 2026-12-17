// User-space stand-in for xdp.c: identical seqlock/CAS/test-before-set protocol, so the engine can be
// tested without root or a NIC.
#pragma once
#include "shared.h"

// Returns false if dropped (stale schema, bad node id, or lost the seqlock race), like xdp.c.
static inline bool fake_xdp_write(struct vm_ingress *g, uint32_t node, uint16_t schema_gen, const float *vals) {
  if (schema_gen != (uint16_t)__atomic_load_n(&g->schema_gen, __ATOMIC_RELAXED) || node >= NODES_CAP) {
    return false;
  }
  uint32_t tile = node >> 4;
  uint32_t lane = node & 15;
  uint32_t *sp = &g->seq[tile][lane];
  uint32_t s = __atomic_load_n(sp, __ATOMIC_RELAXED);
  if (s & 1) {
    return false;
  }
  if (!__atomic_compare_exchange_n(sp, &s, s + 1, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
    return false;
  }
  for (int i = 0; i < METRICS_CAP; i++) {
    g->nodes[node].m[i] = vals[i];
  }
  __atomic_store_n(sp, s + 2, __ATOMIC_RELEASE);
  uint64_t ab = 1ULL << (node & 63);
  uint64_t db = 1ULL << (tile & 63);
  uint64_t *aw = &g->alive_nodes[node >> 6];
  uint64_t *dw = &g->dirty_tiles[tile >> 6];
  if (!(__atomic_load_n(aw, __ATOMIC_RELAXED) & ab)) {
    __atomic_fetch_or(aw, ab, __ATOMIC_SEQ_CST);
  }
  if (!(__atomic_load_n(dw, __ATOMIC_RELAXED) & db)) {
    __atomic_fetch_or(dw, db, __ATOMIC_SEQ_CST);
  }
  return true;
}
