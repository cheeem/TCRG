// What TCP / QUIC / UDP / WebTransport workers include. The strategy is fixed at compile time
// (-DVM_STRATEGY=VM_STRAT_...), so the call below is a direct call with no dispatch.
#pragma once
#include "router_algos.h"
#include "strategy.h"

// n tickets resolved against ONE consistent score snapshot.
static inline __attribute__((always_inline)) size_t vm_route_batch(const struct vm_score_publisher *pub,
                                                                   struct vm_route_state *st,
                                                                   const struct vm_route_req *reqs,
                                                                   struct vm_ticket *out, size_t n) {
#if VM_STRATEGY == VM_STRAT_SP2C
  return vm_route_sp2c(pub, st, reqs, out, n);
#elif VM_STRATEGY == VM_STRAT_P2C
  return vm_route_p2c(pub, st, reqs, out, n);
#elif VM_STRATEGY == VM_STRAT_GREEDY
  return vm_route_greedy(pub, st, reqs, out, n);
#elif VM_STRATEGY == VM_STRAT_RANDOM
  return vm_route_random(pub, st, reqs, out, n);
#elif VM_STRATEGY == VM_STRAT_RR
  return vm_route_rr(pub, st, reqs, out, n);
#elif VM_STRATEGY == VM_STRAT_WRR
  return vm_route_wrr(pub, st, reqs, out, n);
#elif VM_STRATEGY == VM_STRAT_WRAND
  return vm_route_wrand(pub, st, reqs, out, n);
#elif VM_STRATEGY == VM_STRAT_WRDV
  return vm_route_wrdv(pub, st, reqs, out, n);
#endif
}

static inline __attribute__((always_inline)) struct vm_ticket
vm_route_one(const struct vm_score_publisher *pub, struct vm_route_state *st, const struct vm_route_req *req) {
  struct vm_ticket t;
  vm_route_batch(pub, st, req, &t, 1);
  return t;
}
