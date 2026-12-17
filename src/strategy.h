// Compile-time routing strategy selection. Build with -DVM_STRATEGY=VM_STRAT_<NAME> (default SP2C).
// There is deliberately no runtime dispatch in the production path.
#pragma once

#define VM_STRAT_SP2C 1   // sticky power-of-two-choices on scores (the proposed policy)
#define VM_STRAT_P2C 2    // power-of-two-choices, no stickiness (ablation; Envoy "least request, choices=2")
#define VM_STRAT_GREEDY 3 // global argmax of score (herding baseline)
#define VM_STRAT_RANDOM 4 // uniform over eligible nodes
#define VM_STRAT_RR 5     // round robin over eligible nodes
#define VM_STRAT_WRR 6    // smooth weighted round robin (nginx style), weight = score
#define VM_STRAT_WRAND 7  // weighted random, P(i) proportional to score
#define VM_STRAT_WRDV 8   // weighted rendezvous hashing keyed by request key

#ifndef VM_STRATEGY
#define VM_STRATEGY VM_STRAT_SP2C
#endif

#if VM_STRATEGY == VM_STRAT_SP2C
#define VM_STRATEGY_NAME "sp2c"
#elif VM_STRATEGY == VM_STRAT_P2C
#define VM_STRATEGY_NAME "p2c"
#elif VM_STRATEGY == VM_STRAT_GREEDY
#define VM_STRATEGY_NAME "greedy"
#elif VM_STRATEGY == VM_STRAT_RANDOM
#define VM_STRATEGY_NAME "random"
#elif VM_STRATEGY == VM_STRAT_RR
#define VM_STRATEGY_NAME "rr"
#elif VM_STRATEGY == VM_STRAT_WRR
#define VM_STRATEGY_NAME "wrr"
#elif VM_STRATEGY == VM_STRAT_WRAND
#define VM_STRATEGY_NAME "wrand"
#elif VM_STRATEGY == VM_STRAT_WRDV
#define VM_STRATEGY_NAME "wrdv"
#else
#error "unknown VM_STRATEGY"
#endif

// Weighted random needs a prefix-sum table; only pay for it when it is used.
#if VM_STRATEGY == VM_STRAT_WRAND || defined(VM_FORCE_CUM)
#define VM_NEEDS_CUM 1
#else
#define VM_NEEDS_CUM 0
#endif
