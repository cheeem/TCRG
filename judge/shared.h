// Kernel <-> user ABI. Included by both xdp.c (BPF target) and user space.
#pragma once
#ifdef __BPF__
#include <linux/types.h>
typedef __u16 uint16_t;
typedef __u32 uint32_t;
typedef __u64 uint64_t;
#else
#include <stdint.h>
#include <stdbool.h>
#endif

#define NODES_CAP        512                          // power of two, multiple of 64
#define TILE_WIDTH       16                           // 16 floats = 64 B = one cache line
#define TILES_LEN        (NODES_CAP / TILE_WIDTH)
#define NODE_MASK_WORDS  (NODES_CAP / 64)
#define TILE_MASK_WORDS  ((TILES_LEN + 63) / 64)      // 1 bit per TILE (not per node)
#define METRICS_CAP      16                           // floats per node == one cache line
#define TELEMETRY_PORT   9999

_Static_assert((NODES_CAP & (NODES_CAP - 1)) == 0, "NODES_CAP must be a power of two");
_Static_assert(NODES_CAP % 64 == 0, "NODES_CAP must be a multiple of 64");
_Static_assert(NODES_CAP <= 65535, "node ids travel as uint16_t in tickets");
_Static_assert(METRICS_CAP == TILE_WIDTH, "node slot == 1 cache line, transposed 16x16 per tile");

// Wire format (host byte order, as in the original spec). Packed: the payload
// sits at offset 42 in an Ethernet/IPv4/UDP frame and is not 4-byte aligned.
struct vm_wire_packet {
  uint32_t node_id;
  float    metrics[METRICS_CAP];
} __attribute__((packed));

// One node's metrics: exactly one cache line. The XDP writer touches ONE line
// of payload instead of 16 (AoSoA), and nodes never false-share with each other.
struct vm_node_slot {
  float m[METRICS_CAP];
} __attribute__((aligned(64)));

// Single BPF_MAP_TYPE_ARRAY entry (BPF_F_MMAPABLE), mmap'd MAP_SHARED into the scorer.
struct vm_ingress {
  // 1 bit per TILE. XDP sets (test-before-set), scorer exchanges. 8 B for <=64 tiles.
  uint64_t dirty_tiles[TILE_MASK_WORDS] __attribute__((aligned(64)));
  // 1 bit per node: "heard from this node recently". XDP sets, scorer clears each epoch.
  // Replaces the old write-once `active` mask so dead nodes can be detected.
  uint64_t alive_nodes[NODE_MASK_WORDS] __attribute__((aligned(64)));
  // Per-node seqlock, 16 x u32 = one cache line per tile. Even = idle, odd = write in progress.
  uint32_t seq[TILES_LEN][TILE_WIDTH]   __attribute__((aligned(64)));
  struct vm_node_slot nodes[NODES_CAP]  __attribute__((aligned(64)));
} __attribute__((aligned(64)));
