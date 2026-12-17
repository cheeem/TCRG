// Routing-algorithm microbenchmark: ns per ticket for every strategy, by eligible-set size and batch size,
// optionally with concurrent reader threads while a writer republishes scores (seqlock + cache effects).
// All strategies run in one binary through router_algos.h (the benchmark deliberately skips the compile-time
// wrapper in router.h so the algorithms can be compared side by side).
// usage: bench_router [threads=1] [seconds=1]    (use isolated cores for paper numbers)
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include "router_algos.h"

static struct vm_score_publisher *pub;
static float scores[NODES_CAP];
static volatile int stop_flag;
static int ELIGIBLE;

static void publish_all(void) {
  uint16_t ids[NODES_CAP];
  float cum[NODES_CAP];
  uint32_t n = 0;
  float acc = 0.0f;
  for (uint32_t i = 0; i < NODES_CAP; i++) {
    if (scores[i] > 0.0f) {
      ids[n] = (uint16_t)i;
      acc += scores[i];
      cum[n++] = acc;
    }
  }
  vm_score_publish(pub, scores, ids, cum, n, n, 0, 250, 5.0f, vm_now_ns());
}

static void setup_scores(int eligible) {
  memset(scores, 0, sizeof(scores));
  int step = NODES_CAP / eligible;
  for (int i = 0; i < eligible; i++) {
    scores[i * step] = 40.0f + (float)(rand() % 100);
  }
  publish_all();
}

struct targ {
  vm_route_fn fn;
  int batch;
  uint64_t tickets;
  int id;
};

static void *reader(void *arg) {
  struct targ *a = arg;
  struct vm_route_state *st = aligned_alloc(64, (sizeof(*st) + 63) & ~63UL);
  vm_route_state_init(st, 99 + (uint64_t)a->id);
  struct vm_route_req *rq = calloc((size_t)a->batch, sizeof(*rq));
  struct vm_ticket *tk = calloc((size_t)a->batch, sizeof(*tk));
  for (int i = 0; i < a->batch; i++) {
    rq[i].key = (uint64_t)i * 0x9E3779B97F4A7C15ULL;
    rq[i].last_node = NO_NODE;
  }
  uint64_t done = 0;
  while (!stop_flag) {
    for (int k = 0; k < 64; k++) {
      a->fn(pub, st, rq, tk, (size_t)a->batch);
      for (int i = 0; i < a->batch; i++) {
        rq[i].key += 0x9E3779B97F4A7C15ULL;
        rq[i].last_node = tk[i].primary_node_index;
      }
      done += (uint64_t)a->batch;
    }
  }
  a->tickets = done;
  free(rq);
  free(tk);
  free(st);
  return NULL;
}

static void *writer(void *arg) {
  (void)arg;
  while (!stop_flag) {
    for (int i = 0; i < NODES_CAP; i++) {
      if (scores[i] > 0.0f) {
        scores[i] = 40.0f + (float)(rand() % 100);
      }
    }
    publish_all();
    uint64_t until = vm_now_ns() + 20000;
    while (vm_now_ns() < until) {
      vm_cpu_relax();
    }
  }
  return NULL;
}

int main(int argc, char **argv) {
  int threads = argc > 1 ? atoi(argv[1]) : 1;
  double secs = argc > 2 ? atof(argv[2]) : 1.0;
  if (threads < 1) {
    threads = 1;
  }
  pub = aligned_alloc(64, (sizeof(*pub) + 63) & ~63UL);
  memset(pub, 0, sizeof(*pub));
  printf("threads=%d (+1 writer republishing every 20us when threads>1), %.1fs per cell\n", threads, secs);
  printf("%-8s %9s %7s %14s %14s\n", "strategy", "eligible", "batch", "ns/ticket", "Mtickets/s");
  int sizes[2] = {64, 512};
  int batches[2] = {1, 64};
  for (size_t s = 0; s < vm_strategies_len; s++) {
    for (int si = 0; si < 2; si++) {
      for (int bi = 0; bi < 2; bi++) {
        ELIGIBLE = sizes[si];
        setup_scores(ELIGIBLE);
        stop_flag = 0;
        pthread_t th[64];
        pthread_t wr;
        struct targ ta[64];
        for (int t = 0; t < threads; t++) {
          ta[t].fn = vm_strategies[s].fn;
          ta[t].batch = batches[bi];
          ta[t].tickets = 0;
          ta[t].id = t;
          pthread_create(&th[t], NULL, reader, &ta[t]);
        }
        if (threads > 1) {
          pthread_create(&wr, NULL, writer, NULL);
        }
        struct timespec ts = {(time_t)secs, (long)((secs - (time_t)secs) * 1e9)};
        nanosleep(&ts, NULL);
        stop_flag = 1;
        uint64_t total = 0;
        for (int t = 0; t < threads; t++) {
          pthread_join(th[t], NULL);
          total += ta[t].tickets;
        }
        if (threads > 1) {
          pthread_join(wr, NULL);
        }
        double mt = (double)total / secs / 1e6;
        printf("%-8s %9d %7d %14.1f %14.2f\n", vm_strategies[s].name, ELIGIBLE, batches[bi], 1e3 * threads / mt, mt);
      }
    }
  }
  return 0;
}
