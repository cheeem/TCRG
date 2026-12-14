#define _GNU_SOURCE 
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/mman.h>
#include <pthread.h>
#include <sched.h>
#include <linux/if_xdp.h>
#include <bpf/xsk.h>
#include <bpf/bpf.h>

#include "score.h"

#define FRAMES_CAP  4096
#define FRAME_CAP   1024
#define UMEM_CAP    (FRAMES_CAP * FRAME_CAP)
#define BATCH_CAP   32
#define NODE_CAP    256
#define PAYLOAD_CAP 64

struct __atribute__((packed)) packet {
  struct ethhdr eth;
  struct iphdr ip;
  struct udphdr udp;
  uint32_t node_idx; // TODO: could be uint16_t if that aligns well
  float payload[PAYLOAD_CAP];
}

struct xsk_info {
    struct xsk_ring_cons rx;
    struct xsk_ring_prod fq;
    struct xsk_umem_info *umem;
    void *buffer;
    struct xsk_socket *xsk;
};


float scores[NODE_CAP];
float config_vector[PAYLOAD_CAP];

void* ingest_worker(void* arg) {
  struct xsk_info* xsk_info = (sturct xsk_info*)arg;
  uint32_t rx_idx;
  uint32_t fq_idx;

  cpu_set_set_t cpu_set;
  CPU_ZERO(&cpuset);
  CPU_SET(4, &cpu_set);
  pthread_set_affinity_np(pthread_self(), sizeof(cpu_set-t), &cpu_set);

  while(1) {
    uint32_t received = xsk_ring_cons__peek(&xsk_info->rx, BATCH_CAP, &rx_idx);
    if(received == 0) {
      continue; // consider asm volatile("pause")
    }
    uint32_t reserved = 0;
    while(reserved < received) {
      reserved = xsk_ring_prod__reserve(&xsk_info->fq, received, &fq_idx);
    }

    for(uint32_t i = 0; i < received; i++) {
      const struct xsp_desc* desc = xsk_ring_cons__rx_desc(&xsk_info->rx, rx_idx + i);
      uint64_t addr = desc->addr;
      uint32_t len = desc->len;

      uint64_t orig = xsk_umem__extract_addr(addr);
      struct packet* pkt = (sturct packet*) xsk_umem__get_data(xsk_info->buf, origin);

      uint32_t node_idx = pkt->node_idx;

      uint32_t payload_bytes = len 
        - sizeof(struct ethhdr) 
        - sizeof(struct iphdr) 
        - sizeof(struct udphdr) 
        - sizeof(uint32_t);
      uint32_t payload_len = payload_bytes / sizeof(float);

      if(payload_len != PAYLOAD_CAP) { // not branchless, consider alternative
        continue;
      }

      scores[node_idx] = score(&pkt->payload, config_vector, PAYLOAD_CAP);
      *xsk_ring_prod__fill_addr(&xsk_info->fq, fq_idx + i) = orig;
    }

    xsk_ring_cons__release(&xsk_info->rx, received);
    xsk_ring_prod__submit(&xsk_info->fq, received);
  }

  return NULL;
}

int ingest_init() {
  struct xsk_info* xsk_info;
  struct xsk_umem_info *umem;
  void* buf;
  int result;

  // TODO: maybe switch from stack mem to calloc
  memset(scores, 0, NODE_CAP * sizeof(float));

  xsk_info = calloc(1, sizeof(*xsk_info));
  result = posix_memalign(&bufs, 64, UMEM_SIZE);
  // TODO: cleanup? goto?
  if(result) {
    return -1;
  }

  result = xsk_umem_create(&umem, buf, UMEM_SIZE, &xsk_info->fq, NULL, NULL);
  // TODO: cleanup? goto?
  if(result) {
    return -1;
  }

  xsk_info->umem = umem;
  xsk_info->buffer = buf;

  struct xsk_socket_config cfg;
  cfg.rx_size = XSK_RING_CONS__DEFAULT_NUM_DESCS;
  cfg.tx_size = XSK_RING_PROD__DEFAULT_NUM_DESCS;
  cfg.libxdp_flags = 0;
  cfg.xdp_flags = XDP_FLAGS_DRV_MODE;
  cfg.bind_flags = XDP_ZEROCOPY;

  result = xsk_socket__create(&xsk_info->xsk, "eth0", 0, umem, &xsk_info->rx, NULL, &cfg);
  // TODO: cleanup? goto?
  if(result) {
    return -1;
  }

  pthread thread;
  pthread_create(&thread, NULL, ingest_worker, xsk_info);
  pthread_join(thread, NULL);

  // TODO: cleanup?
  return 0;
}

