// Routing-algorithm microbenchmark: ns per ticket for every strategy, by eligible-set size and batch size,
// optionally with concurrent reader threads while a writer republishes scores (seqlock + cache effects).
// All strategies run in one binary by passing the strategy enum to tire_lb_batch(), so they can be compared side by side.
// usage: bench_lb [threads=1] [seconds=1] [csv-file]    (use isolated cores for paper numbers)
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include "lb.h"

static struct tire_score_publisher *pub;
static float scores[NODES_CAP];
static volatile int stop_flag;
static int ELIGIBLE;

static void publish_all(void) {
  uint16_t ids[NODES_CAP];
  float cusum[NODES_CAP];
  uint32_t n = 0;
  float acc = 0.0f;
  for (uint32_t i = 0; i < NODES_CAP; i++) {
    if (scores[i] > 0.0f) {
      ids[n] = (uint16_t)i;
      acc += scores[i];
      cusum[n++] = acc;
    }
  }
  tire_score_publish(pub, scores, ids, cusum, n, n, 0, 250, 5.0f, tire_now_ns());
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
  enum tire_lb_strategy strategy;
  int batch;
  uint64_t tickets;
  int id;
};

static void *reader(void *arg) {
  struct targ *a = arg;
  struct tire_lb_state *st = aligned_alloc(64, (sizeof(*st) + 63) & ~63UL);
  tire_lb_state_init(st, 99 + (uint64_t)a->id);
  struct tire_lb_request *rq = calloc((size_t)a->batch, sizeof(*rq));
  struct tire_ticket *tk = calloc((size_t)a->batch, sizeof(*tk));
  for (int i = 0; i < a->batch; i++) {
    rq[i].key = (uint64_t)i * 0x9E3779B97F4A7C15ULL;
    rq[i].last_node = TIRE_NO_NODE;
  }
  uint64_t done = 0;
  while (!stop_flag) {
    for (int k = 0; k < 64; k++) {
      tire_lb_batch(pub, st, a->strategy, rq, tk, (size_t)a->batch);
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
    uint64_t until = tire_now_ns() + 20000;
    while (tire_now_ns() < until) {
      tire_cpu_relax();
    }
  }
  return NULL;
}

int main(int argc, char **argv) {
  int threads = argc > 1 ? atoi(argv[1]) : 1;
  double secs = argc > 2 ? atof(argv[2]) : 1.0;
  FILE *csv = argc > 3 ? fopen(argv[3], "w") : NULL;
  if (csv != NULL) {
    fprintf(csv, "strategy,eligible,batch,threads,ns_per_ticket,mtickets_per_s\n");
  }
  if (threads < 1) {
    threads = 1;
  }
  pub = aligned_alloc(64, (sizeof(*pub) + 63) & ~63UL);
  memset(pub, 0, sizeof(*pub));
  printf("threads=%d (+1 writer republishing every 20us when threads>1), %.1fs per cell\n", threads, secs);
  printf("%-8s %9s %7s %14s %14s\n", "strategy", "eligible", "batch", "ns/ticket", "Mtickets/s");
  int sizes[2] = {64, 512};
  int batches[2] = {1, 64};
  for (size_t s = 0; s < TIRE_LB_STRATEGY_COUNT; s++) {
    for (int si = 0; si < 2; si++) {
      for (int bi = 0; bi < 2; bi++) {
        ELIGIBLE = sizes[si];
        setup_scores(ELIGIBLE);
        stop_flag = 0;
        pthread_t th[64];
        pthread_t wr;
        struct targ ta[64];
        for (int t = 0; t < threads; t++) {
          ta[t].strategy = (enum tire_lb_strategy)s;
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
        double ns = 1e3 * threads / mt;
        printf("%-8s %9d %7d %14.1f %14.2f\n", tire_lb_strategy_name((enum tire_lb_strategy)s), ELIGIBLE, batches[bi],
               ns, mt);
        if (csv != NULL) {
          fprintf(csv, "%s,%d,%d,%d,%.2f,%.3f\n", tire_lb_strategy_name((enum tire_lb_strategy)s), ELIGIBLE,
                  batches[bi], threads, ns, mt);
        }
      }
    }
  }
  if (csv != NULL) {
    fclose(csv);
  }
  return 0;
}
