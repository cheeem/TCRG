// Statistical and property tests for every routing strategy, against a synthetic score publisher (no engine).
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include "router_algos.h"

#define NE 200
static struct vm_score_publisher *pub;
static float scores[NODES_CAP];
static int failures;

#define CHECK(c, ...)                                                                                                  \
  do {                                                                                                                 \
    if (!(c)) {                                                                                                        \
      failures++;                                                                                                      \
      printf("  FAIL: " __VA_ARGS__);                                                                                  \
      printf("\n");                                                                                                    \
    }                                                                                                                  \
  } while (0)

static void publish_scores(void) {
  uint16_t ids[NODES_CAP];
  float cum[NODES_CAP];
  uint32_t n = 0;
  float acc = 0.0f;
  for (uint32_t i = 0; i < NODES_CAP; i++) {
    if (scores[i] > 0.0f) {
      ids[n] = (uint16_t)i;
      acc += scores[i];
      cum[n] = acc;
      n++;
    }
  }
  vm_score_publish(pub, scores, ids, cum, n, n, 0, 250, 5.0f, 1);
}

static vm_route_fn find(const char *name) {
  for (size_t i = 0; i < vm_strategies_len; i++) {
    if (strcmp(vm_strategies[i].name, name) == 0) {
      return vm_strategies[i].fn;
    }
  }
  return NULL;
}

static double total_weight(void) {
  double t = 0.0;
  for (int i = 0; i < NODES_CAP; i++) {
    t += scores[i];
  }
  return t;
}

// counts[i] ~ picks * w_i / W within `sigmas` binomial standard deviations
static int proportional(const int *counts, int picks, double sigmas) {
  double tw = total_weight();
  int bad = 0;
  for (int i = 0; i < NODES_CAP; i++) {
    double p = scores[i] / tw;
    double mean = picks * p;
    double sd = sqrt(picks * p * (1.0 - p)) + 1e-9;
    if (fabs(counts[i] - mean) > sigmas * sd + 1.0) {
      bad++;
    }
  }
  return bad;
}

int main(void) {
  srand(5);
  pub = aligned_alloc(64, (sizeof(*pub) + 63) & ~63UL);
  memset(pub, 0, sizeof(*pub));
  for (int i = 0; i < NE; i++) {
    scores[i * 2] = 50.0f + (float)(rand() % 100); // every other id is eligible; odd ids are dead (score 0)
  }
  publish_scores();

  const int picks = 200000;
  struct vm_ticket *tk = malloc(sizeof(*tk) * (size_t)picks);
  struct vm_route_req *rq = malloc(sizeof(*rq) * (size_t)picks);
  int *counts = calloc(NODES_CAP, sizeof(int));
  struct vm_route_state *st = aligned_alloc(64, (sizeof(*st) + 63) & ~63UL);

  for (size_t s = 0; s < vm_strategies_len; s++) {
    const char *name = vm_strategies[s].name;
    printf("[router:%s]\n", name);
    vm_route_state_init(st, 1234);
    for (int i = 0; i < picks; i++) {
      rq[i].key = (uint64_t)i * 0x9E3779B97F4A7C15ULL;
      rq[i].last_node = NO_NODE;
    }
    vm_strategies[s].fn(pub, st, rq, tk, (size_t)picks);
    memset(counts, 0, NODES_CAP * sizeof(int));
    int ineligible = 0;
    int same = 0;
    for (int i = 0; i < picks; i++) {
      ineligible += scores[tk[i].primary_node_index & (NODES_CAP - 1)] <= 0.0f;
      ineligible += scores[tk[i].backup_node_index & (NODES_CAP - 1)] <= 0.0f;
      same += tk[i].primary_node_index == tk[i].backup_node_index;
      counts[tk[i].primary_node_index & (NODES_CAP - 1)]++;
    }
    CHECK(ineligible == 0, "%d tickets named an ineligible node", ineligible);
    CHECK(same == 0, "%d tickets had primary == backup", same);

    if (strcmp(name, "random") == 0) {
      float save[NODES_CAP];
      memcpy(save, scores, sizeof(scores));
      for (int i = 0; i < NODES_CAP; i++) {
        scores[i] = scores[i] > 0.0f ? 1.0f : 0.0f;
      }
      int bad = proportional(counts, picks, 6.0);
      memcpy(scores, save, sizeof(scores));
      CHECK(bad == 0, "uniform: %d nodes outside 6 sigma", bad);
    } else if (strcmp(name, "rr") == 0) {
      int lo = 1 << 30;
      int hi = 0;
      for (int i = 0; i < NODES_CAP; i++) {
        if (scores[i] > 0.0f) {
          lo = counts[i] < lo ? counts[i] : lo;
          hi = counts[i] > hi ? counts[i] : hi;
        }
      }
      CHECK(hi - lo <= 1, "round robin spread %d", hi - lo);
    } else if (strcmp(name, "wrr") == 0) {
      double tw = total_weight();
      double worst = 0.0;
      for (int i = 0; i < NODES_CAP; i++) {
        worst = fmax(worst, fabs(counts[i] - picks * scores[i] / tw));
      }
      printf("  smooth WRR max |count - ideal| = %.2f picks\n", worst);
      CHECK(worst < 4.0, "smooth WRR deviates %.2f from ideal", worst);
    } else if (strcmp(name, "wrand") == 0) {
      int bad = proportional(counts, picks, 6.0);
      CHECK(bad == 0, "weighted random: %d nodes outside 6 sigma", bad);
    } else if (strcmp(name, "wrdv") == 0) {
      int bad = proportional(counts, picks, 6.0);
      CHECK(bad == 0, "rendezvous load share: %d nodes outside 6 sigma", bad);
      // determinism + minimal disruption: removing one node moves ONLY its keys, and to their old runner-up
      struct vm_ticket *tk2 = malloc(sizeof(*tk2) * (size_t)picks);
      vm_strategies[s].fn(pub, st, rq, tk2, (size_t)picks);
      CHECK(memcmp(tk, tk2, sizeof(*tk) * (size_t)picks) == 0, "same key must give the same ticket");
      int victim = tk[0].primary_node_index;
      float saved = scores[victim];
      scores[victim] = 0.0f;
      publish_scores();
      vm_strategies[s].fn(pub, st, rq, tk2, (size_t)picks);
      int moved_wrong = 0;
      int moved = 0;
      for (int i = 0; i < picks; i++) {
        if (tk[i].primary_node_index == victim) {
          moved++;
          moved_wrong += tk2[i].primary_node_index != tk[i].backup_node_index;
        } else {
          moved_wrong += tk2[i].primary_node_index != tk[i].primary_node_index;
        }
      }
      printf("  removed node %d: %d keys moved (%.2f%%), %d unexpected moves\n", victim, moved, 100.0 * moved / picks,
             moved_wrong);
      CHECK(moved_wrong == 0, "rendezvous disruption must be minimal and fail over to the runner-up");
      scores[victim] = saved;
      publish_scores();
      free(tk2);
    } else if (strcmp(name, "greedy") == 0) {
      int arg = 0;
      for (int i = 0; i < NODES_CAP; i++) {
        arg = scores[i] > scores[arg] ? i : arg;
      }
      CHECK(counts[arg] == picks, "greedy must always pick the global argmax");
    } else if (strcmp(name, "p2c") == 0 || strcmp(name, "sp2c") == 0) {
      int worse = 0;
      for (int i = 0; i < picks; i++) {
        worse += scores[tk[i].primary_node_index] < scores[tk[i].backup_node_index];
      }
      CHECK(worse == 0, "p2c primary must not score below backup (%d)", worse);
      int arg = 0;
      for (int i = 0; i < NODES_CAP; i++) {
        arg = scores[i] > scores[arg] ? i : arg;
      }
      double expect = 2.0 / NE * picks; // top-ranked node wins every pair it appears in
      CHECK(fabs(counts[arg] - expect) < 6.0 * sqrt(expect), "top node share %d vs expected %.0f", counts[arg], expect);
    }
  }

  // stickiness: only the sticky variant retains `last_node`, and only while it is eligible and within the margin
  printf("[router:sp2c stickiness]\n");
  vm_route_fn sp2c = find("sp2c");
  vm_route_fn p2c = find("p2c");
  int top = 0;
  for (int i = 0; i < NODES_CAP; i++) {
    top = scores[i] > scores[top] ? i : top;
  }
  int mid = 0;
  for (int i = 0; i < NODES_CAP; i += 2) {
    if (fabs(scores[i] - (scores[top] - 3.0f)) < fabs(scores[mid] - (scores[top] - 3.0f))) {
      mid = i;
    }
  }
  int kept = 0;
  int kept_p2c = 0;
  int kept_dead = 0;
  for (int i = 0; i < 20000; i++) {
    struct vm_route_req r = {.key = (uint64_t)i, .last_node = (uint16_t)mid};
    struct vm_ticket t;
    sp2c(pub, st, &r, &t, 1);
    kept += t.primary_node_index == mid;
    p2c(pub, st, &r, &t, 1);
    kept_p2c += t.primary_node_index == mid;
    r.last_node = 1; // odd id: ineligible
    sp2c(pub, st, &r, &t, 1);
    kept_dead += t.primary_node_index == 1;
  }
  printf("  node within margin kept %d/20000 (sticky) vs %d/20000 (plain p2c)\n", kept, kept_p2c);
  CHECK(kept > kept_p2c * 3, "sticky must retain a near-best last node far more often");
  CHECK(kept_dead == 0, "an ineligible last node must never be retained");

  // empty publisher: NO_NODE tickets for every strategy
  memset(scores, 0, sizeof(scores));
  publish_scores();
  for (size_t s = 0; s < vm_strategies_len; s++) {
    struct vm_route_req r = {.key = 1, .last_node = NO_NODE};
    struct vm_ticket t;
    vm_strategies[s].fn(pub, st, &r, &t, 1);
    CHECK(t.primary_node_index == NO_NODE && (t.flags & VM_FLAG_NO_NODE), "%s: empty fleet must give NO_NODE",
          vm_strategies[s].name);
  }

  printf("%s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
  return failures != 0;
}
