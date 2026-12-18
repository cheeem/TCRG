// Deterministic correctness test: drives the engine synchronously with a synthetic clock and compares every
// published score with an independent double-precision implementation of the math in docs/SCORING.md.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include "ingress_write.h"
#include "scorer.h"
#include "score.h"

#define N 96
#define M 4

static struct tire_ingress *ing;
static struct tire_cfg_store *cs;
static struct tire_score_publisher *pub;
static struct tire_scorer *eng;
static struct tire_cfg cfg;
static float x[N][METRICS_CAP];
static uint64_t now_ns = 1000000000ULL;
static int failures;

#define CHECK(c, ...)                                                                                                  \
  do {                                                                                                                 \
    if (!(c)) {                                                                                                        \
      failures++;                                                                                                      \
      printf("  FAIL: " __VA_ARGS__);                                                                                  \
      printf("\n");                                                                                                    \
    }                                                                                                                  \
  } while (0)

static float frand(void) {
  return (float)rand() / (float)RAND_MAX;
}

static void send_all(void) {
  for (int n = 0; n < N; n++) {
    tire_ingress_write(ing, (uint32_t)n, (uint16_t)cfg.schema_gen, x[n]);
  }
}

static void step_at(uint64_t t) {
  now_ns = t;
  tire_scorer_step(eng, now_ns);
}

static void run_epochs(int count) {
  for (int i = 0; i < count; i++) {
    send_all();
    step_at(now_ns + 50000000ULL);
  }
}

// Independent reference. `trend` and the fleet baselines are inputs so we can test transients too.
static double ref_score(int n, const double *mu, const double *sigma, const double *trend, bool trend_ok) {
  double lin = 0.0;
  double out = 0.0;
  double vel = 0.0;
  for (int m = 0; m < M; m++) {
    double v = x[n][m];
    if (!(v >= cfg.min[m] && v <= cfg.max[m])) {
      return 0.0;
    }
    double z = (v - mu[m]) / sigma[m];
    z = z > cfg.z_clip ? cfg.z_clip : (z < -cfg.z_clip ? -cfg.z_clip : z);
    double b = cfg.weight[m] < 0 ? 1.0 : (cfg.weight[m] > 0 ? -1.0 : 0.0);
    lin += cfg.weight[m] * z;
    double bz = fmax(0.0, b * z);
    out += bz * bz;
    if (trend_ok) {
      double d = fmin(cfg.z_clip, fmax(0.0, b * (v - trend[m]) / sigma[m]));
      vel += d * d;
    }
  }
  double s = cfg.base_score + lin - cfg.lambda_outlier * out - cfg.gamma_spike * vel;
  return fmax(s, TIRE_SCORE_EPS);
}

static void fleet_stats(double *mu, double *sigma) {
  for (int m = 0; m < M; m++) {
    double sum = 0.0;
    int cnt = 0;
    for (int n = 0; n < N; n++) {
      bool ok = true;
      for (int k = 0; k < M; k++) {
        ok = ok && x[n][k] >= cfg.min[k] && x[n][k] <= cfg.max[k];
      }
      if (ok) {
        sum += x[n][m];
        cnt++;
      }
    }
    mu[m] = sum / cnt;
    double ss = 0.0;
    for (int n = 0; n < N; n++) {
      bool ok = true;
      for (int k = 0; k < M; k++) {
        ok = ok && x[n][k] >= cfg.min[k] && x[n][k] <= cfg.max[k];
      }
      if (ok) {
        ss += (x[n][m] - mu[m]) * (x[n][m] - mu[m]);
      }
    }
    double sd = sqrt(ss / cnt);
    sd = fmax(sd, cfg.std_floor_abs[m]);
    sd = fmax(sd, (double)cfg.std_floor_rel * fabs(mu[m]));
    sigma[m] = sd;
  }
}

static void compare_all(const char *label, const double *mu, const double *sigma) {
  float sc[NODES_CAP];
  tire_scorer_publish(eng, pub, now_ns);
  tire_score_copy(pub, sc, NULL);
  int bad = 0;
  double worst = 0.0;
  for (int n = 0; n < N; n++) {
    double ref = ref_score(n, mu, sigma, NULL, false);
    double err = fabs((double)sc[n] - ref) / fmax(1.0, ref);
    worst = fmax(worst, err);
    if (err > 2e-4) {
      bad++;
    }
  }
  printf("  %-34s max rel err %.2e (%d lanes off)\n", label, worst, bad);
  CHECK(bad == 0, "%s: published scores differ from the double-precision oracle", label);
}

int main(void) {
  srand(99);
  printf("[oracle] kernel tier: %s\n", TIRE_SIMD_NAME);
  ing = aligned_alloc(64, (sizeof(*ing) + 63) & ~63UL);
  cs = aligned_alloc(64, (sizeof(*cs) + 63) & ~63UL);
  pub = aligned_alloc(64, (sizeof(*pub) + 63) & ~63UL);
  eng = aligned_alloc(64, (sizeof(*eng) + 63) & ~63UL);
  memset(ing, 0, sizeof(*ing));
  memset(pub, 0, sizeof(*pub));

  tire_cfg_defaults(&cfg);
  cfg.metrics_len = M;
  const float w[M] = {-1.0f, -0.5f, 0.25f, -2.0f};
  for (int m = 0; m < METRICS_CAP; m++) {
    cfg.min[m] = 0.0f;
    cfg.max[m] = 1000.0f;
    cfg.weight[m] = m < M ? w[m] : 0.0f;
  }
  cfg.max[1] = 1.0f;
  tire_cfg_store_init(cs, &cfg);
  cfg.schema_gen = 1;
  tire_scorer_init(eng, ing, cs);

  const float base[M] = {10.0f, 0.5f, 40.0f, 2.0f};
  for (int n = 0; n < N; n++) {
    for (int m = 0; m < M; m++) {
      x[n][m] = base[m] * (1.0f + 0.4f * (frand() - 0.5f));
    }
  }
  x[3][1] = 5.0f; // breaker trip: excluded from baselines, score 0

  step_at(now_ns); // adopt config (publishes schema gen)
  send_all();
  step_at(now_ns + 1000000ULL);   // nodes join
  step_at(now_ns + 150000000ULL); // settle window over: cold start
  run_epochs(400);                // 20 s of simulated time on static data

  double mu[M];
  double sigma[M];
  fleet_stats(mu, sigma);
  compare_all("steady state vs oracle", mu, sigma);
  CHECK(eng->st_cold_starts == 1, "exactly one cold start expected");

  // Transient: node 5 jumps 3x on metric 0 (bad direction since weight < 0). The very next scoring of its
  // tile must include the spike penalty computed against its OLD trend, with the OLD fleet baselines.
  double old_x0 = x[5][0];
  x[5][0] = (float)(old_x0 * 3.0);
  tire_ingress_write(ing, 5, (uint16_t)cfg.schema_gen, x[5]);
  step_at(now_ns + 1000000ULL);
  double trend[M];
  for (int m = 0; m < M; m++) {
    trend[m] = x[5][m];
  }
  trend[0] = old_x0;
  float sc[NODES_CAP];
  tire_scorer_publish(eng, pub, now_ns);
  tire_score_copy(pub, sc, NULL);
  double eng_mu[M];
  double eng_sigma[M];
  for (int m = 0; m < M; m++) {
    eng_mu[m] = eng->mean[m];
    eng_sigma[m] = 1.0 / eng->inv_std[m];
  }
  double expect_spike = ref_score(5, eng_mu, eng_sigma, trend, true);
  printf("  spike transient: engine %.3f oracle %.3f\n", sc[5], expect_spike);
  CHECK(fabs((double)sc[5] - expect_spike) < 2e-3 * fmax(1.0, expect_spike), "spike penalty mismatch");

  // Recovery: penalty must decay with wall-clock time (trend catches up), never increase the score's penalty.
  float prev = sc[5];
  int monotone = 1;
  for (int i = 0; i < 60; i++) {
    send_all();
    step_at(now_ns + 50000000ULL);
    tire_scorer_publish(eng, pub, now_ns);
    tire_score_copy(pub, sc, NULL);
    monotone = monotone && (sc[5] >= prev - 0.05f);
    prev = sc[5];
  }
  CHECK(monotone, "spike penalty should decay monotonically while the node stays at its new level");
  run_epochs(400);
  fleet_stats(mu, sigma);
  compare_all("after decay (new steady state)", mu, sigma);

  printf("%s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
  return failures != 0;
}
