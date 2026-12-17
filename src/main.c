// velomatrix <ifname> [cpu] [spin|sleep]
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <unistd.h>
#include <sys/mman.h>
#include <net/if.h>
#include <linux/if_link.h>
#include <bpf/libbpf.h>
#include <bpf/bpf.h>
#include "engine.h"
#include "router.h"

static volatile sig_atomic_t g_stop;
static void on_sig(int s) {
  (void)s;
  g_stop = 1;
}

int main(int argc, char **argv) {
  const char *ifname = argc > 1 ? argv[1] : "lo";
  int cpu = argc > 2 ? atoi(argv[2]) : 0;
  bool sleep_mode = argc > 3 && !strcmp(argv[3], "sleep");
  signal(SIGINT, on_sig);
  signal(SIGTERM, on_sig);

  int ifindex = (int)if_nametoindex(ifname);
  if (!ifindex) {
    perror("if_nametoindex");
    return 1;
  }

  struct bpf_object *obj = bpf_object__open_file("xdp.o", NULL);
  if (!obj || bpf_object__load(obj)) {
    fprintf(stderr, "failed to load xdp.o (root? built?)\n");
    return 1;
  }
  struct bpf_program *prog = bpf_object__find_program_by_name(obj, "vm_xdp_ingest");
  struct bpf_map *map = bpf_object__find_map_by_name(obj, "state_map");
  if (!prog || !map) {
    fprintf(stderr, "program/map not found\n");
    return 1;
  }
  if (bpf_xdp_attach(ifindex, bpf_program__fd(prog), XDP_FLAGS_UPDATE_IF_NOEXIST, NULL) < 0) {
    perror("bpf_xdp_attach");
    return 1;
  }

  size_t page = (size_t)sysconf(_SC_PAGESIZE);
  size_t len = (sizeof(struct vm_ingress) + page - 1) & ~(page - 1);
  struct vm_ingress *ing = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, bpf_map__fd(map), 0);
  if (ing == MAP_FAILED) {
    perror("mmap(state_map)");
    return 1;
  }

  struct vm_cfg_store *cs = aligned_alloc(64, (sizeof(*cs) + 63) & ~63UL);
  struct vm_score_publisher *pub = aligned_alloc(64, (sizeof(*pub) + 63) & ~63UL);
  struct vm_cfg cfg;
  vm_cfg_defaults(&cfg);
  cfg.metrics_len = 4; // e.g. latency_ms, cpu, mem, queue_depth: all "lower is better"
  vm_cfg_store_init(cs, &cfg);
  memset(pub, 0, sizeof(*pub));
  vm_set_topology_epoch(pub, 1);

  struct vm_runtime_opts o;
  vm_runtime_opts_default(&o);
  o.cpu = cpu;
  if (sleep_mode) {
    o.wait = VM_WAIT_SLEEP;
    o.min_publish_ns = 0;
  }
  struct vm_runtime rt;
  if (vm_runtime_start(&rt, ing, cs, pub, &o)) {
    perror("vm_runtime_start");
    return 1;
  }
  printf("VeloMatrix scorer (%s kernels, %s) on '%s', core %d\n", "simd", sleep_mode ? "sleep" : "spin", ifname, cpu);

  struct vm_route_state st;
  vm_route_state_init(&st, vm_now_ns());
  struct vm_route_req req = {.key = 1, .last_node = NO_NODE};
  while (!g_stop) {
    sleep(1);
    struct vm_ticket t = vm_route_one(pub, &st, &req);
    float sc[NODES_CAP];
    uint32_t act;
    uint32_t el = vm_score_copy(pub, sc, &act);
    printf("[%s] active=%u eligible=%u  ticket: primary=%u backup=%u score=%.2f flags=0x%x lease=%ums\n",
           VM_STRATEGY_NAME, act, el, t.primary_node_index, t.backup_node_index, t.primary_score_fixed / 100.0, t.flags,
           t.lease_ttl_ms);
  }
  vm_runtime_stop(&rt);
  bpf_xdp_detach(ifindex, XDP_FLAGS_UPDATE_IF_NOEXIST, NULL);
  munmap(ing, len);
  bpf_object__close(obj);
  free(cs);
  free(pub);
  return 0;
}
