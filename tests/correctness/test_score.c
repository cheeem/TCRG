// Compile-time SIMD kernel vs scalar reference, including hostile inputs (NaN/Inf/out-of-range).
#include <stdio.h>
#include <stdlib.h>
#include "score.h"

static float frand(void) {
  return (float)rand() / (float)RAND_MAX;
}

int main(void) {
  printf("kernel tier: %s\n", TIRE_SIMD_NAME);
  srand(12345);
  struct tire_cfg cfg;
  tire_cfg_defaults(&cfg);
  cfg.metrics_len = 11;
  for (int m = 0; m < METRICS_CAP; m++) {
    cfg.weight[m] = (m % 3 == 0) ? 1.0f : (m % 3 == 1 ? -1.5f : 0.0f);
    cfg.min[m] = 0.0f;
    cfg.max[m] = 100.0f;
  }
  tire_cfg_finalize(&cfg);

  float mean[METRICS_CAP] __attribute__((aligned(64))), inv[METRICS_CAP] __attribute__((aligned(64)));
  for (int m = 0; m < METRICS_CAP; m++) {
    mean[m] = 40.0f + m;
    inv[m] = 1.0f / (2.0f + m);
  }

  int bad = 0;
  long checked = 0;
  for (int iter = 0; iter < 20000; iter++) {
    float aos[TILE_WIDTH][METRICS_CAP] __attribute__((aligned(64)));
    float cur[METRICS_CAP][TILE_WIDTH] __attribute__((aligned(64))),
        cur_ref[METRICS_CAP][TILE_WIDTH] __attribute__((aligned(64)));
    for (int n = 0; n < TILE_WIDTH; n++) {
      for (int m = 0; m < METRICS_CAP; m++) {
        float v = 20.0f + 40.0f * frand();
        int r = rand() % 200;
        if (r == 0) {
          v = NAN;
        } else if (r == 1) {
          v = INFINITY;
        } else if (r == 2) {
          v = -5.0f;
        } else if (r == 3) {
          v = 500.0f;
        }
        aos[n][m] = v;
      }
    }
    tire_transpose_tile(aos, cur);
    tire_transpose_tile_ref(aos, cur_ref);
    if (memcmp(cur, cur_ref, sizeof(cur)) != 0) {
      printf("transpose mismatch\n");
      return 1;
    }

    float t1[METRICS_CAP][TILE_WIDTH] __attribute__((aligned(64))),
        t2[METRICS_CAP][TILE_WIDTH] __attribute__((aligned(64)));
    for (int m = 0; m < METRICS_CAP; m++) {
      for (int l = 0; l < TILE_WIDTH; l++) {
        t1[m][l] = t2[m][l] = (rand() % 50 == 0) ? NAN : 20.0f + 40.0f * frand();
      }
    }
    uint16_t active = (uint16_t)rand();
    uint16_t pok = (uint16_t)rand();
    float alpha = (iter % 4 == 0) ? 1.0f : frand() * 0.3f;
    float o1[TILE_WIDTH] __attribute__((aligned(64))), o2[TILE_WIDTH];
    uint16_t v1 = tire_score_tile(cur, t1, &cfg, mean, inv, active, pok, alpha, o1);
    uint16_t v2 = tire_score_tile_ref(cur, t2, &cfg, mean, inv, active, pok, alpha, o2);
    if (v1 != v2) {
      printf("valid-mask mismatch iter %d: %04x vs %04x\n", iter, v1, v2);
      bad++;
      continue;
    }
    for (int l = 0; l < TILE_WIDTH; l++) {
      checked++;
      if (!isfinite(o1[l]) || o1[l] < 0.0f) {
        printf("non-finite/negative score\n");
        bad++;
      }
      bool valid = (v1 >> l) & 1;
      if (!valid && o1[l] != 0.0f) {
        printf("invalid lane scored\n");
        bad++;
      }
      if (valid) {
        if (o1[l] < TIRE_SCORE_EPS * 0.99f) {
          printf("valid lane below eps\n");
          bad++;
        }
        float tol = 1e-3f * fmaxf(1.0f, fabsf(o2[l]));
        if (fabsf(o1[l] - o2[l]) > tol) {
          printf("score mismatch iter %d lane %d: %g vs %g\n", iter, l, o1[l], o2[l]);
          bad++;
        }
        for (uint32_t m = 0; m < cfg.metrics_len; m++) {
          if (fabsf(t1[m][l] - t2[m][l]) > 1e-3f * fmaxf(1.0f, fabsf(t2[m][l]))) {
            printf("trend mismatch\n");
            bad++;
            break;
          }
        }
      }
    }
  }
  // Property: a better-than-fleet outlier must outscore the fleet (the old two-sided L2 penalty could invert this).
  {
    struct tire_cfg c;
    tire_cfg_defaults(&c);
    c.metrics_len = 1;
    c.weight[0] = -1.0f;
    tire_cfg_finalize(&c);
    float mu[METRICS_CAP] = {50};
    float is[METRICS_CAP];
    for (int i = 0; i < METRICS_CAP; i++) {
      is[i] = 1.0f / 5.0f;
    }
    float cu[METRICS_CAP][TILE_WIDTH] __attribute__((aligned(64))) = {{0}},
                                      tr[METRICS_CAP][TILE_WIDTH] __attribute__((aligned(64))) = {{0}},
                                      o[TILE_WIDTH] __attribute__((aligned(64)));
    for (int l = 0; l < TILE_WIDTH; l++) {
      cu[0][l] = 50.0f; // average
    }
    cu[0][1] = 5.0f;  // z = -9 (clipped to -6): much better than fleet
    cu[0][2] = 95.0f; // z = +9: much worse
    tire_score_tile(cu, tr, &c, mu, is, 0xFFFF, 0, 1.0f, o);
    if (!(o[1] > o[0] && o[0] > o[2])) {
      printf("ordering property violated: %g %g %g\n", o[1], o[0], o[2]);
      bad++;
    }
  }
  printf("%s: %ld lanes checked, %d failures\n", bad ? "FAIL" : "PASS", checked, bad);
  return bad != 0;
}
