// Internal routing layer: turns the latest published scores into tickets. The public entry points
// (tire_lb_get / tire_lb_get_batch) wrap tire_lb_batch(); tests and benchmarks may call it directly with any strategy.
#pragma once
#include "scorer.h"
#include "tire.h"

// One per transport thread. Never shared.
struct tire_lb_state {
  uint64_t rng;
  uint32_t rr_cursor;
  float wrr_cur[NODES_CAP] __attribute__((aligned(64))); // smooth-WRR running weights, by node id
} __attribute__((aligned(64)));

void tire_lb_state_init(struct tire_lb_state *st, uint64_t seed);

// Resolves n requests against ONE seqlock-validated snapshot of the publisher (retried if the slot is lapped).
// The strategy is a plain enum: one well-predicted switch per batch, and it folds away when the caller passes a
// constant.
size_t tire_lb_batch(const struct tire_score_publisher *pub, struct tire_lb_state *st, enum tire_lb_strategy strategy,
                     const struct tire_lb_request *reqs, struct tire_ticket *out, size_t n);
