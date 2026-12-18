// Compile-time-selected tile scorer. Zero function pointers: pick with -mavx512f / -mavx2 -mfma / aarch64 / generic.
//
//   z      = clamp((x - mu) * inv_sigma, -Z, Z)
//   valid  = active  AND  for all m: min[m] <= x <= max[m]          (NaN fails => never eligible)
//   lin    = sum_m w_m z_m
//   out    = lambda * sum_m relu(b_m z_m)^2          b_m = -sign(w_m): ONE-SIDED, good outliers are not punished
//   spike  = relu(b_m (x - trend) inv_sigma)  clamped to Z, only if the node's trend is valid
//   score  = valid ? max(eps, B0 + lin - out - gamma * sum spike^2) : 0
//   trend <- trend + alpha (x - trend)   (alpha = 1 - exp(-dt/tau); trend := x for fresh lanes)
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "shared.h"
#include "config.h"

#if defined(__x86_64__) && (defined(__AVX512F__) || defined(__AVX2__))
#include <immintrin.h>
#elif defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#define TIRE_SCORE_EPS 1e-3f

#if defined(TIRE_FORCE_SCALAR)
#define TIRE_SIMD_NAME "scalar"
#elif defined(__x86_64__) && defined(__AVX512F__)
#define TIRE_USE_AVX512 1
#define TIRE_SIMD_NAME "avx512"
#elif defined(__x86_64__) && defined(__AVX2__) && defined(__FMA__)
#define TIRE_USE_AVX2 1
#define TIRE_SIMD_NAME "avx2"
#elif defined(__aarch64__) && defined(__ARM_NEON)
#define TIRE_USE_NEON 1
#define TIRE_SIMD_NAME "neon"
#else
#define TIRE_SIMD_NAME "scalar"
#endif

// ----------------------------------------------------------------------------
// Scalar reference: always compiled. It is the test oracle and the generic fallback.
// ----------------------------------------------------------------------------
static inline uint16_t tire_score_tile_ref(const float cur[METRICS_CAP][TILE_WIDTH],
                                           float trend[METRICS_CAP][TILE_WIDTH], const struct tire_cfg *cfg,
                                           const float *mean, const float *inv_std, uint16_t active, uint16_t prev_ok,
                                           float alpha, float out[TILE_WIDTH]) {
  float sum[TILE_WIDTH] = {0};
  float l2[TILE_WIDTH] = {0};
  float vel[TILE_WIDTH] = {0};
  unsigned valid = active;
  const float zc = cfg->z_clip;
  for (uint32_t m = 0; m < cfg->metrics_len; m++) {
    for (int l = 0; l < TILE_WIDTH; l++) {
      float x = cur[m][l];
      float t = trend[m][l];
      if (!(x >= cfg->min[m] && x <= cfg->max[m])) {
        valid &= ~(1u << l);
      }
      float z = (x - mean[m]) * inv_std[m];
      z = z > zc ? zc : (z < -zc ? -zc : z);
      sum[l] += cfg->weight[m] * z;
      float bz = z * cfg->bad_dir[m];
      bz = bz > 0.0f ? bz : 0.0f;
      l2[l] += bz * bz;
      int pok = (prev_ok >> l) & 1;
      float d = (x - t) * inv_std[m] * cfg->bad_dir[m];
      d = d > 0.0f ? d : 0.0f;
      d = d > zc ? zc : d;
      if (pok) {
        vel[l] += d * d;
      }
      trend[m][l] = pok ? t + alpha * (x - t) : x;
    }
  }
  for (int l = 0; l < TILE_WIDTH; l++) {
    float s = cfg->base_score + sum[l] - cfg->lambda_outlier * l2[l] - cfg->gamma_spike * vel[l];
    if (!(s > TIRE_SCORE_EPS)) {
      s = TIRE_SCORE_EPS;
    }
    out[l] = ((valid >> l) & 1) ? s : 0.0f;
  }
  return (uint16_t)valid;
}

static inline void tire_transpose_tile_ref(const float aos[TILE_WIDTH][METRICS_CAP],
                                           float cur[METRICS_CAP][TILE_WIDTH]) {
  for (int n = 0; n < TILE_WIDTH; n++) {
    for (int m = 0; m < METRICS_CAP; m++) {
      cur[m][n] = aos[n][m];
    }
  }
}

// ----------------------------------------------------------------------------
#if defined(TIRE_USE_AVX512)
// ----------------------------------------------------------------------------
static inline void tire_transpose_tile(const float aos[TILE_WIDTH][METRICS_CAP], float cur[METRICS_CAP][TILE_WIDTH]) {
  __m512 r[16];
  __m512 t[16];
  __m512 u[16];
  for (int i = 0; i < 16; i++) {
    r[i] = _mm512_load_ps(aos[i]);
  }
  for (int k = 0; k < 8; k++) {
    t[2 * k] = _mm512_unpacklo_ps(r[2 * k], r[2 * k + 1]);
    t[2 * k + 1] = _mm512_unpackhi_ps(r[2 * k], r[2 * k + 1]);
  }
  for (int k = 0; k < 4; k++) {
    u[4 * k + 0] = _mm512_shuffle_ps(t[4 * k + 0], t[4 * k + 2], 0x44);
    u[4 * k + 1] = _mm512_shuffle_ps(t[4 * k + 0], t[4 * k + 2], 0xEE);
    u[4 * k + 2] = _mm512_shuffle_ps(t[4 * k + 1], t[4 * k + 3], 0x44);
    u[4 * k + 3] = _mm512_shuffle_ps(t[4 * k + 1], t[4 * k + 3], 0xEE);
  }
  for (int j = 0; j < 4; j++) {
    __m512 v0 = _mm512_shuffle_f32x4(u[j], u[4 + j], 0x88);
    __m512 v1 = _mm512_shuffle_f32x4(u[j], u[4 + j], 0xDD);
    __m512 w0 = _mm512_shuffle_f32x4(u[8 + j], u[12 + j], 0x88);
    __m512 w1 = _mm512_shuffle_f32x4(u[8 + j], u[12 + j], 0xDD);
    _mm512_store_ps(cur[j], _mm512_shuffle_f32x4(v0, w0, 0x88));
    _mm512_store_ps(cur[4 + j], _mm512_shuffle_f32x4(v1, w1, 0x88));
    _mm512_store_ps(cur[8 + j], _mm512_shuffle_f32x4(v0, w0, 0xDD));
    _mm512_store_ps(cur[12 + j], _mm512_shuffle_f32x4(v1, w1, 0xDD));
  }
}

static inline uint16_t tire_score_tile(const float cur[METRICS_CAP][TILE_WIDTH], float trend[METRICS_CAP][TILE_WIDTH],
                                       const struct tire_cfg *cfg, const float *mean, const float *inv_std,
                                       uint16_t active, uint16_t prev_ok, float alpha, float out[TILE_WIDTH]) {
  const __m512 vz = _mm512_setzero_ps();
  const __m512 zc = _mm512_set1_ps(cfg->z_clip);
  const __m512 nzc = _mm512_set1_ps(-cfg->z_clip);
  const __m512 va = _mm512_set1_ps(alpha);
  __mmask16 valid = active;
  __mmask16 pok = prev_ok;
  __m512 sum = vz;
  __m512 l2 = vz;
  __m512 vel = vz;
  for (uint32_t m = 0; m < cfg->metrics_len; m++) {
    __m512 x = _mm512_load_ps(cur[m]);
    __m512 t = _mm512_load_ps(trend[m]);
    valid = _mm512_mask_cmp_ps_mask(valid, x, _mm512_set1_ps(cfg->min[m]), _CMP_GE_OQ);
    valid = _mm512_mask_cmp_ps_mask(valid, x, _mm512_set1_ps(cfg->max[m]), _CMP_LE_OQ);
    __m512 inv = _mm512_set1_ps(inv_std[m]);
    __m512 bd = _mm512_set1_ps(cfg->bad_dir[m]);
    __m512 z = _mm512_mul_ps(_mm512_sub_ps(x, _mm512_set1_ps(mean[m])), inv);
    z = _mm512_max_ps(_mm512_min_ps(z, zc), nzc);
    sum = _mm512_fmadd_ps(_mm512_set1_ps(cfg->weight[m]), z, sum);
    __m512 bz = _mm512_max_ps(_mm512_mul_ps(z, bd), vz);
    l2 = _mm512_fmadd_ps(bz, bz, l2);
    __m512 diff = _mm512_sub_ps(x, t);
    __m512 d = _mm512_mul_ps(_mm512_mul_ps(diff, inv), bd);
    d = _mm512_min_ps(_mm512_max_ps(d, vz), zc); // NaN -> 0 (max returns 2nd operand on NaN)
    d = _mm512_maskz_mov_ps(pok, d);
    vel = _mm512_fmadd_ps(d, d, vel);
    _mm512_store_ps(trend[m], _mm512_mask_blend_ps(pok, x, _mm512_fmadd_ps(va, diff, t)));
  }
  __m512 s = _mm512_add_ps(_mm512_set1_ps(cfg->base_score), sum);
  s = _mm512_fnmadd_ps(_mm512_set1_ps(cfg->lambda_outlier), l2, s);
  s = _mm512_fnmadd_ps(_mm512_set1_ps(cfg->gamma_spike), vel, s);
  s = _mm512_max_ps(s, _mm512_set1_ps(TIRE_SCORE_EPS));
  _mm512_store_ps(out, _mm512_maskz_mov_ps(valid, s));
  return (uint16_t)valid;
}

// ----------------------------------------------------------------------------
#elif defined(TIRE_USE_AVX2)
// ----------------------------------------------------------------------------
static inline __m256 tire_expand8(unsigned bits) {
  const __m256i pos = _mm256_setr_epi32(1, 2, 4, 8, 16, 32, 64, 128);
  return _mm256_castsi256_ps(_mm256_cmpeq_epi32(_mm256_and_si256(_mm256_set1_epi32((int)bits), pos), pos));
}
#define tire_transpose_tile                                                                                            \
  tire_transpose_tile_ref /* compilers turn this into decent shuffles; AVX-512 has a hand-written one */

static inline uint16_t tire_score_tile(const float cur[METRICS_CAP][TILE_WIDTH], float trend[METRICS_CAP][TILE_WIDTH],
                                       const struct tire_cfg *cfg, const float *mean, const float *inv_std,
                                       uint16_t active, uint16_t prev_ok, float alpha, float out[TILE_WIDTH]) {
  const __m256 vz = _mm256_setzero_ps();
  const __m256 zc = _mm256_set1_ps(cfg->z_clip);
  const __m256 nzc = _mm256_set1_ps(-cfg->z_clip);
  const __m256 va = _mm256_set1_ps(alpha);
  __m256 valid[2] = {tire_expand8(active & 0xFF), tire_expand8(active >> 8)};
  const __m256 pok[2] = {tire_expand8(prev_ok & 0xFF), tire_expand8(prev_ok >> 8)};
  __m256 sum[2] = {vz, vz};
  __m256 l2[2] = {vz, vz};
  __m256 vel[2] = {vz, vz};
  for (uint32_t m = 0; m < cfg->metrics_len; m++) {
    const __m256 vmin = _mm256_set1_ps(cfg->min[m]);
    const __m256 vmax = _mm256_set1_ps(cfg->max[m]);
    const __m256 vmean = _mm256_set1_ps(mean[m]);
    const __m256 inv = _mm256_set1_ps(inv_std[m]);
    const __m256 vw = _mm256_set1_ps(cfg->weight[m]);
    const __m256 bd = _mm256_set1_ps(cfg->bad_dir[m]);
#pragma GCC unroll 2
    for (int h = 0; h < 2; h++) {
      __m256 x = _mm256_load_ps(&cur[m][8 * h]);
      __m256 t = _mm256_load_ps(&trend[m][8 * h]);
      valid[h] = _mm256_and_ps(valid[h],
                               _mm256_and_ps(_mm256_cmp_ps(x, vmin, _CMP_GE_OQ), _mm256_cmp_ps(x, vmax, _CMP_LE_OQ)));
      __m256 z = _mm256_mul_ps(_mm256_sub_ps(x, vmean), inv);
      z = _mm256_max_ps(_mm256_min_ps(z, zc), nzc);
      sum[h] = _mm256_fmadd_ps(vw, z, sum[h]);
      __m256 bz = _mm256_max_ps(_mm256_mul_ps(z, bd), vz);
      l2[h] = _mm256_fmadd_ps(bz, bz, l2[h]);
      __m256 diff = _mm256_sub_ps(x, t);
      __m256 d = _mm256_mul_ps(_mm256_mul_ps(diff, inv), bd);
      d = _mm256_and_ps(_mm256_min_ps(_mm256_max_ps(d, vz), zc), pok[h]);
      vel[h] = _mm256_fmadd_ps(d, d, vel[h]);
      _mm256_store_ps(&trend[m][8 * h], _mm256_blendv_ps(x, _mm256_fmadd_ps(va, diff, t), pok[h]));
    }
  }
  const __m256 vb = _mm256_set1_ps(cfg->base_score);
  const __m256 vl = _mm256_set1_ps(cfg->lambda_outlier);
  const __m256 vg = _mm256_set1_ps(cfg->gamma_spike);
  const __m256 ve = _mm256_set1_ps(TIRE_SCORE_EPS);
  for (int h = 0; h < 2; h++) {
    __m256 s = _mm256_add_ps(vb, sum[h]);
    s = _mm256_fnmadd_ps(vl, l2[h], s);
    s = _mm256_fnmadd_ps(vg, vel[h], s);
    s = _mm256_max_ps(s, ve);
    _mm256_store_ps(&out[8 * h], _mm256_and_ps(s, valid[h]));
  }
  return (uint16_t)(_mm256_movemask_ps(valid[0]) | (_mm256_movemask_ps(valid[1]) << 8));
}

// ----------------------------------------------------------------------------
#elif defined(TIRE_USE_NEON)
// ----------------------------------------------------------------------------
#define tire_transpose_tile tire_transpose_tile_ref

static inline uint16_t tire_score_tile(const float cur[METRICS_CAP][TILE_WIDTH], float trend[METRICS_CAP][TILE_WIDTH],
                                       const struct tire_cfg *cfg, const float *mean, const float *inv_std,
                                       uint16_t active, uint16_t prev_ok, float alpha, float out[TILE_WIDTH]) {
  const float32x4_t vz = vdupq_n_f32(0.0f);
  const float32x4_t zc = vdupq_n_f32(cfg->z_clip);
  const float32x4_t nzc = vdupq_n_f32(-cfg->z_clip);
  const float32x4_t va = vdupq_n_f32(alpha);
  static const uint32_t bits_arr[4] = {1, 2, 4, 8};
  const uint32x4_t vbits = vld1q_u32(bits_arr);
  uint32x4_t valid[4];
  uint32x4_t pok[4];
  float32x4_t sum[4];
  float32x4_t l2[4];
  float32x4_t vel[4];
  for (int q = 0; q < 4; q++) {
    valid[q] = vtstq_u32(vdupq_n_u32((active >> (4 * q)) & 0xF), vbits);
    pok[q] = vtstq_u32(vdupq_n_u32((prev_ok >> (4 * q)) & 0xF), vbits);
    sum[q] = l2[q] = vel[q] = vz;
  }
  for (uint32_t m = 0; m < cfg->metrics_len; m++) {
    const float32x4_t vmin = vdupq_n_f32(cfg->min[m]);
    const float32x4_t vmax = vdupq_n_f32(cfg->max[m]);
    const float32x4_t vmean = vdupq_n_f32(mean[m]);
    const float32x4_t inv = vdupq_n_f32(inv_std[m]);
    const float32x4_t vw = vdupq_n_f32(cfg->weight[m]);
    const float32x4_t bd = vdupq_n_f32(cfg->bad_dir[m]);
    for (int q = 0; q < 4; q++) {
      float32x4_t x = vld1q_f32(&cur[m][4 * q]);
      float32x4_t t = vld1q_f32(&trend[m][4 * q]);
      valid[q] = vandq_u32(valid[q], vandq_u32(vcgeq_f32(x, vmin), vcleq_f32(x, vmax)));
      float32x4_t z = vmaxnmq_f32(vminnmq_f32(vmulq_f32(vsubq_f32(x, vmean), inv), zc), nzc);
      sum[q] = vfmaq_f32(sum[q], vw, z);
      float32x4_t bz = vmaxnmq_f32(vmulq_f32(z, bd), vz);
      l2[q] = vfmaq_f32(l2[q], bz, bz);
      float32x4_t diff = vsubq_f32(x, t);
      float32x4_t d = vminnmq_f32(vmaxnmq_f32(vmulq_f32(vmulq_f32(diff, inv), bd), vz), zc);
      d = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(d), pok[q]));
      vel[q] = vfmaq_f32(vel[q], d, d);
      vst1q_f32(&trend[m][4 * q], vbslq_f32(pok[q], vfmaq_f32(t, va, diff), x));
    }
  }
  const float32x4_t vb = vdupq_n_f32(cfg->base_score);
  const float32x4_t vl = vdupq_n_f32(cfg->lambda_outlier);
  const float32x4_t vg = vdupq_n_f32(cfg->gamma_spike);
  const float32x4_t ve = vdupq_n_f32(TIRE_SCORE_EPS);
  unsigned mask = 0;
  for (int q = 0; q < 4; q++) {
    float32x4_t s = vaddq_f32(vb, sum[q]);
    s = vfmsq_f32(s, vl, l2[q]);
    s = vfmsq_f32(s, vg, vel[q]);
    s = vmaxnmq_f32(s, ve);
    vst1q_f32(&out[4 * q], vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(s), valid[q])));
    mask |= (unsigned)vaddvq_u32(vandq_u32(valid[q], vbits)) << (4 * q);
  }
  return (uint16_t)mask;
}

// ----------------------------------------------------------------------------
#else
// ----------------------------------------------------------------------------
#define tire_transpose_tile tire_transpose_tile_ref
#define tire_score_tile tire_score_tile_ref
#endif
