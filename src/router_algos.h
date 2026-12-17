// Every routing algorithm, exposed directly. Production code should include router.h (compile-time pick).
// Tests and benchmarks include this header to run all strategies side by side in one binary.
#pragma once
#include <stddef.h>
#include "engine.h"

#define NO_NODE 0xFFFF

struct vm_ticket {
  uint16_t primary_node_index;
  uint16_t backup_node_index;
  uint16_t topology_epoch;
  uint16_t lease_ttl_ms;
  uint32_t primary_score_fixed; // score * 100
  uint32_t flags;
} __attribute__((packed));
_Static_assert(sizeof(struct vm_ticket) == 16, "ticket must be 16 bytes");

struct vm_route_req {
  uint64_t key;       // stable per-flow/session key (used by rendezvous hashing)
  uint16_t last_node; // previous primary of this client/session, NO_NODE if none (used by sticky P2C)
};

// One per transport thread. Never shared.
struct vm_route_state {
  uint64_t rng;
  uint32_t rr_cursor;
  float wrr_cur[NODES_CAP] __attribute__((aligned(64))); // smooth-WRR running weights, by node id
} __attribute__((aligned(64)));

void vm_route_state_init(struct vm_route_state *st, uint64_t seed);

typedef size_t (*vm_route_fn)(const struct vm_score_publisher *pub, struct vm_route_state *st,
                              const struct vm_route_req *reqs, struct vm_ticket *out, size_t n);

size_t vm_route_sp2c(const struct vm_score_publisher *, struct vm_route_state *, const struct vm_route_req *,
                     struct vm_ticket *, size_t);
size_t vm_route_p2c(const struct vm_score_publisher *, struct vm_route_state *, const struct vm_route_req *,
                    struct vm_ticket *, size_t);
size_t vm_route_greedy(const struct vm_score_publisher *, struct vm_route_state *, const struct vm_route_req *,
                       struct vm_ticket *, size_t);
size_t vm_route_random(const struct vm_score_publisher *, struct vm_route_state *, const struct vm_route_req *,
                       struct vm_ticket *, size_t);
size_t vm_route_rr(const struct vm_score_publisher *, struct vm_route_state *, const struct vm_route_req *,
                   struct vm_ticket *, size_t);
size_t vm_route_wrr(const struct vm_score_publisher *, struct vm_route_state *, const struct vm_route_req *,
                    struct vm_ticket *, size_t);
size_t vm_route_wrand(const struct vm_score_publisher *, struct vm_route_state *, const struct vm_route_req *,
                      struct vm_ticket *, size_t);
size_t vm_route_wrdv(const struct vm_score_publisher *, struct vm_route_state *, const struct vm_route_req *,
                     struct vm_ticket *, size_t);

struct vm_strategy_desc {
  const char *name;
  vm_route_fn fn;
};
extern const struct vm_strategy_desc vm_strategies[];
extern const size_t vm_strategies_len;
