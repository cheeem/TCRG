// Ingest-protocol benchmark: ORIGINAL (AoSoA + 2x fetch_add + unconditional fetch_or)
//                       vs   AoSoA + CAS (the snippet you were given)
//                       vs   NEW  (AoS node line + packed u32 CAS + test-before-set)
// W writer threads stand in for NIC RX queues; 1 reader stands in for the scorer.
// Every writer fills all 16 metrics of a node with ONE value, so the reader can detect torn reads.
// usage: bench_ingest [writers=4] [hot_nodes=64] [seconds=2] [csv-file]   (pin/isolate cores for real numbers)
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include "shared.h"
#include "util.h"

struct aosoa {
  uint64_t dirty[TILE_MASK_WORDS] __attribute__((aligned(64)));
  uint64_t active[NODE_MASK_WORDS] __attribute__((aligned(64)));
  uint64_t seq64[NODES_CAP] __attribute__((aligned(64)));
  float m[TILES_LEN][METRICS_CAP][TILE_WIDTH] __attribute__((aligned(64)));
};
static struct aosoa *A;
static struct tire_ingress *C;
static int variant;
static int W = 4;
static int HOT = 64;
static int SECS = 2;
static volatile int go;
static volatile int stop;
struct wres {
  uint64_t ok;
  uint64_t drop;
} __attribute__((aligned(64)));
static struct wres res[64];
static uint64_t torn;
static uint64_t tiles_read;

static inline void orig_write(uint32_t node, float v, struct wres *r) {
  uint32_t tile = node >> 4;
  uint32_t lane = node & 15;
  __sync_fetch_and_add(&A->seq64[node], 1);
  for (int m = 0; m < METRICS_CAP; m++) {
    A->m[tile][m][lane] = v;
  }
  __sync_fetch_and_add(&A->seq64[node], 1);
  __sync_fetch_and_or(&A->active[node >> 6], 1ULL << (node & 63));
  __sync_fetch_and_or(&A->dirty[tile >> 6], 1ULL << (tile & 63));
  r->ok++;
}
static inline void cas64_write(uint32_t node, float v, struct wres *r) {
  uint32_t tile = node >> 4;
  uint32_t lane = node & 15;
  uint64_t cur = __atomic_load_n(&A->seq64[node], __ATOMIC_ACQUIRE);
  if (cur & 1) {
    r->drop++;
    return;
  }
  if (!__sync_bool_compare_and_swap(&A->seq64[node], cur, cur + 1)) {
    r->drop++;
    return;
  }
  for (int m = 0; m < METRICS_CAP; m++) {
    A->m[tile][m][lane] = v;
  }
  __atomic_store_n(&A->seq64[node], cur + 2, __ATOMIC_RELEASE);
  uint64_t ab = 1ULL << (node & 63);
  uint64_t db = 1ULL << (tile & 63);
  if (!(__atomic_load_n(&A->active[node >> 6], __ATOMIC_RELAXED) & ab)) {
    __sync_fetch_and_or(&A->active[node >> 6], ab);
  }
  if (!(__atomic_load_n(&A->dirty[tile >> 6], __ATOMIC_RELAXED) & db)) {
    __sync_fetch_and_or(&A->dirty[tile >> 6], db);
  }
  r->ok++;
}
static inline void new_write(uint32_t node, float v, struct wres *r) {
  uint32_t tile = node >> 4;
  uint32_t lane = node & 15;
  uint32_t *sp = &C->seq[tile][lane];
  uint32_t s = __atomic_load_n(sp, __ATOMIC_RELAXED);
  if (s & 1) {
    r->drop++;
    return;
  }
  if (!__sync_bool_compare_and_swap(sp, s, s + 1)) {
    r->drop++;
    return;
  }
  for (int m = 0; m < METRICS_CAP; m++) {
    C->nodes[node].m[m] = v;
  }
  __atomic_store_n(sp, s + 2, __ATOMIC_RELEASE);
  uint64_t ab = 1ULL << (node & 63);
  uint64_t db = 1ULL << (tile & 63);
  if (!(__atomic_load_n(&C->alive_nodes[node >> 6], __ATOMIC_RELAXED) & ab)) {
    __sync_fetch_and_or(&C->alive_nodes[node >> 6], ab);
  }
  if (!(__atomic_load_n(&C->dirty_tiles[tile >> 6], __ATOMIC_RELAXED) & db)) {
    __sync_fetch_and_or(&C->dirty_tiles[tile >> 6], db);
  }
  r->ok++;
}

static void *writer(void *arg) {
  long id = (long)arg;
  struct wres *r = &res[id];
  uint64_t rng = 0x1234567ULL * (id + 1);
  float v = (float)(id + 1);
  while (!go) {
    tire_cpu_relax();
  }
  while (!stop) {
    rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
    uint32_t node = (uint32_t)(rng >> 33) % (uint32_t)HOT;
    v += 1.0f;
    if (variant == 0) {
      orig_write(node, v, r);
    } else if (variant == 1) {
      cas64_write(node, v, r);
    } else {
      new_write(node, v, r);
    }
  }
  return NULL;
}

static void *reader(void *arg) {
  (void)arg;
  while (!go) {
    tire_cpu_relax();
  }
  float buf[METRICS_CAP * TILE_WIDTH] __attribute__((aligned(64)));
  while (!stop) {
    for (unsigned t = 0; t < (unsigned)((HOT + 15) / 16) && !stop; t++) {
      if (variant < 2) {
        uint64_t s0[16];
        int odd;
        do {
          odd = 0;
          for (int l = 0; l < 16; l++) {
            s0[l] = __atomic_load_n(&A->seq64[t * 16 + l], __ATOMIC_ACQUIRE);
            odd |= (int)(s0[l] & 1);
          }
          if (odd) {
            tire_cpu_relax();
          }
        } while (odd && !stop);
        memcpy(buf, A->m[t], sizeof(buf));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        int chg = 0;
        for (int l = 0; l < 16; l++) {
          chg |= (s0[l] != __atomic_load_n(&A->seq64[t * 16 + l], __ATOMIC_RELAXED));
        }
        if (chg) {
          continue;
        }
        for (int l = 0; l < 16; l++) {
          for (int m = 1; m < 16; m++) {
            if (buf[m * 16 + l] != buf[l]) {
              torn++;
              break;
            }
          }
        }
      } else {
        uint32_t s0[16];
        int odd;
        do {
          odd = 0;
          for (int l = 0; l < 16; l++) {
            s0[l] = __atomic_load_n(&C->seq[t][l], __ATOMIC_ACQUIRE);
            odd |= (int)(s0[l] & 1);
          }
          if (odd) {
            tire_cpu_relax();
          }
        } while (odd && !stop);
        memcpy(buf, C->nodes[t * 16].m, sizeof(buf));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        int chg = 0;
        for (int l = 0; l < 16; l++) {
          chg |= (s0[l] != __atomic_load_n(&C->seq[t][l], __ATOMIC_RELAXED));
        }
        if (chg) {
          continue;
        }
        for (int n = 0; n < 16; n++) {
          for (int m = 1; m < 16; m++) {
            if (buf[n * 16 + m] != buf[n * 16]) {
              torn++;
              break;
            }
          }
        }
      }
      tiles_read++;
    }
  }
  return NULL;
}

int main(int argc, char **argv) {
  if (argc > 1) {
    W = atoi(argv[1]);
  }
  if (argc > 2) {
    HOT = atoi(argv[2]);
  }
  if (argc > 3) {
    SECS = atoi(argv[3]);
  }
  if (W > 63) {
    W = 63;
  }
  if (HOT > NODES_CAP) {
    HOT = NODES_CAP;
  }
  FILE *csv = argc > 4 ? fopen(argv[4], "w") : NULL;
  if (csv != NULL) {
    fprintf(csv, "variant,writers,hot_nodes,writes_mps,drop_pct,tiles_read_mps,torn_reads\n");
  }
  A = aligned_alloc(64, (sizeof(*A) + 63) & ~63UL);
  C = aligned_alloc(64, (sizeof(*C) + 63) & ~63UL);
  const char *names[3] = {"original  (AoSoA, 2x fetch_add)", "AoSoA + CAS(u64) + test-set",
                          "new       (AoS line, CAS u32, test-set)"};
  printf("writers=%d hot_nodes=%d secs=%d\n%-38s %12s %10s %12s %10s\n", W, HOT, SECS, "variant", "writes/s(sum)",
         "drop%", "tiles/s(rd)", "torn reads");
  for (variant = 0; variant < 3; variant++) {
    memset(A, 0, sizeof(*A));
    memset(C, 0, sizeof(*C));
    memset(res, 0, sizeof(res));
    go = stop = 0;
    torn = tiles_read = 0;
    pthread_t th[64];
    pthread_t rd;
    for (long i = 0; i < W; i++) {
      pthread_create(&th[i], NULL, writer, (void *)i);
    }
    pthread_create(&rd, NULL, reader, NULL);
    uint64_t t0 = tire_now_ns();
    go = 1;
    struct timespec ts = {SECS, 0};
    nanosleep(&ts, NULL);
    stop = 1;
    double el = (double)(tire_now_ns() - t0) * 1e-9;
    for (int i = 0; i < W; i++) {
      pthread_join(th[i], NULL);
    }
    pthread_join(rd, NULL);
    uint64_t ok = 0;
    uint64_t dr = 0;
    for (int i = 0; i < W; i++) {
      ok += res[i].ok;
      dr += res[i].drop;
    }
    double drop_pct = (ok + dr) ? 100.0 * (double)dr / (double)(ok + dr) : 0.0;
    printf("%-38s %12.2fM %9.2f%% %11.2fM %10lu\n", names[variant], ok / el / 1e6, drop_pct, tiles_read / el / 1e6,
           (unsigned long)torn);
    if (csv != NULL) {
      static const char *const keys[3] = {"original", "aosoa-cas", "new-aos-cas"};
      fprintf(csv, "%s,%d,%d,%.4f,%.4f,%.4f,%lu\n", keys[variant], W, HOT, ok / el / 1e6, drop_pct,
              tiles_read / el / 1e6, (unsigned long)torn);
    }
  }
  if (csv != NULL) {
    fclose(csv);
  }
  return 0;
}
