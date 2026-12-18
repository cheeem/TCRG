// TIRE XDP ingest: parse telemetry, publish it into the shared matrix, drop the packet.
// Build: clang -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_<arch>   (see Makefile)
#include <linux/bpf.h>
#include <linux/in.h>
#include <linux/if_ether.h>
#include <linux/ip.h>
#include <linux/udp.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_endian.h>
#include "shared.h"

struct {
  __uint(type, BPF_MAP_TYPE_ARRAY);
  __uint(map_flags, BPF_F_MMAPABLE); // required for mmap(); the original map lacked it
  __uint(max_entries, 1);
  __type(key, __u32);
  __type(value, struct tire_ingress);
} state_map SEC(".maps");

// Release store for the seqlock "write finished" marker. BPF bytecode is arch independent,
// so pick the cheapest form that is still correct on the arch we were built for.
#if defined(__BPF_FEATURE_LOAD_ACQ_STORE_REL) /* clang >= 20, -mcpu=v4 */
#define TIRE_STORE_RELEASE(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#elif defined(__TARGET_ARCH_x86) /* TSO: compiler barrier + plain store IS a release store */
#define TIRE_STORE_RELEASE(p, v)                                                                                       \
  do {                                                                                                                 \
    __asm__ __volatile__("" ::: "memory");                                                                             \
    *(volatile __typeof__(*(p)) *)(p) = (v);                                                                           \
  } while (0)
#else /* weakly ordered JIT target: use a fully ordered cmpxchg */
#define TIRE_STORE_RELEASE(p, v) ((void)__sync_val_compare_and_swap((p), (v) - 1, (v)))
#endif

#define LOAD_ONCE(p) (*(volatile __typeof__(*(p)) *)(p))

SEC("xdp")
int tire_xdp_ingest(struct xdp_md *ctx) {
  void *data = (void *)(long)ctx->data;
  void *data_end = (void *)(long)ctx->data_end;

  struct ethhdr *eth = data;
  if ((void *)(eth + 1) > data_end) {
    return XDP_PASS;
  }
  if (eth->h_proto != bpf_htons(ETH_P_IP)) {
    return XDP_PASS; // (no VLAN / IPv6 handling)
  }
  struct iphdr *ip = (void *)(eth + 1);
  if ((void *)(ip + 1) > data_end) {
    return XDP_PASS;
  }
  if (ip->protocol != IPPROTO_UDP) {
    return XDP_PASS;
  }
  if (ip->frag_off & bpf_htons(0x3FFF)) {
    return XDP_PASS; // fragments: leave to the stack
  }
  __u32 ihl = ip->ihl * 4;
  if (ihl < sizeof(*ip)) {
    return XDP_PASS;
  }
  struct udphdr *udp = (void *)ip + ihl;
  if ((void *)(udp + 1) > data_end) {
    return XDP_PASS;
  }
  if (udp->dest != bpf_htons(TELEMETRY_PORT)) {
    return XDP_PASS;
  }

  const struct tire_wire_packet *pkt = (const void *)(udp + 1);
  if ((const void *)(pkt + 1) > data_end) {
    return XDP_PASS;
  }

  __u32 zero = 0;
  struct tire_ingress *g = bpf_map_lookup_elem(&state_map, &zero);
  if (!g) {
    return XDP_DROP;
  }

  // Reject late packets from before a schema change (their metric slots mean something else now).
  if (pkt->schema_gen != (__u16)LOAD_ONCE(&g->schema_gen)) {
    return XDP_DROP;
  }
  __u32 node = pkt->node_id;
  if (node >= NODES_CAP) {
    return XDP_DROP;
  }

  __u32 tile = node >> 4;
  __u32 lane = node & 15;
  __u32 *sp = &g->seq[tile][lane];

  // 1. Non-blocking seqlock acquire: ONE locked op (the old code paid two fetch_adds).
  //    Two RX queues racing on one node: the loser drops (state-sync semantics: next sample overwrites anyway).
  __u32 s = LOAD_ONCE(sp);
  if (s & 1) {
    return XDP_DROP;
  }
  if (__sync_val_compare_and_swap(sp, s, s + 1) != s) {
    return XDP_DROP; // fully ordered: odd marker visible before the data
  }

  // 2. Copy 64 B into this node's private cache line (AoS: 1 line, not 16 shared lines).
  const __u32 *src = (const __u32 *)pkt->metrics;
  __u32 *dst = (__u32 *)g->nodes[node].m;
#pragma unroll
  for (int i = 0; i < METRICS_CAP; i++) {
    dst[i] = src[i];
  }

  // 3. Release: data visible before the even marker.
  TIRE_STORE_RELEASE(sp, s + 2);

  // 4. Liveness + dirty. Test-before-set: under steady load the bit is already set, so skip the locked RMW
  //    (avoids bouncing the shared mask line between NIC cores). Ordering is safe: see DESIGN notes in README.
  __u64 abit = 1ULL << (node & 63);
  __u64 dbit = 1ULL << (tile & 63);
  __u64 *aw = &g->alive_nodes[node >> 6];
  __u64 *dw = &g->dirty_tiles[tile >> 6];
  if (!(LOAD_ONCE(aw) & abit)) {
    __sync_fetch_and_or(aw, abit);
  }
  if (!(LOAD_ONCE(dw) & dbit)) {
    __sync_fetch_and_or(dw, dbit);
  }
  return XDP_DROP;
}

char _license[] SEC("license") = "GPL";
