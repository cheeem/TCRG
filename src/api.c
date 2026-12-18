// Implementation of the public C API (include/tire.h) on top of the internal scorer and load balancing (lb) modules.
#define _GNU_SOURCE
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "config.h"
#include "scorer.h"
#include "ingress_write.h"
#include "lb.h"
#include "tire.h"
#include "xdp_loader.h"

_Static_assert(TIRE_MAX_NODES == NODES_CAP, "public capacity must match the build");
_Static_assert(TIRE_MAX_METRICS == METRICS_CAP, "public metric count must match the build");

struct tire_engine {
  struct tire_options opts;
  struct tire_ingress *ing;
  struct tire_xdp *xdp;
  struct tire_cfg_store *cs;
  struct tire_score_publisher *pub;
  struct tire_runtime rt;
  bool runtime_started;
  uint64_t ingest_ok;
  uint64_t ingest_stale;
  uint64_t ingest_busy;
  uint64_t ingest_bad_node;
};

struct tire_lb {
  struct tire_engine *ctx;
  enum tire_lb_strategy strategy;
  struct tire_lb_state st;
} __attribute__((aligned(64)));

static void *alloc64(size_t size) {
  void *p = aligned_alloc(64, (size + 63) & ~(size_t)63);
  if (p != NULL) {
    memset(p, 0, (size + 63) & ~(size_t)63);
  }
  return p;
}

static void count(uint64_t *c) {
  __atomic_fetch_add(c, 1, __ATOMIC_RELAXED);
}

static uint64_t load_count(const uint64_t *c) {
  return __atomic_load_n(c, __ATOMIC_RELAXED);
}

// ---------------------------------------------------------------------------------------------------------
// misc
// ---------------------------------------------------------------------------------------------------------
TIRE_API uint32_t tire_api_version(void) {
  return TIRE_API_VERSION;
}

TIRE_API const char *tire_strerror(int status) {
  switch (status) {
  case TIRE_OK:
    return "ok";
  case TIRE_ERR_INVALID_ARGUMENT:
    return "invalid argument";
  case TIRE_ERR_NO_MEMORY:
    return "out of memory";
  case TIRE_ERR_BUSY:
    return "busy, retry";
  case TIRE_ERR_UNSUPPORTED:
    return "unsupported in this build";
  case TIRE_ERR_IO:
    return "XDP/BPF load, attach or mmap failed (privileges? object path?)";
  case TIRE_ERR_ABI_MISMATCH:
    return "struct_size / ABI mismatch";
  case TIRE_ERR_STALE_SCHEMA:
    return "telemetry carries a stale schema generation";
  case TIRE_ERR_BAD_NODE:
    return "node id out of range";
  case TIRE_ERR_THREAD:
    return "could not start scorer thread";
  default:
    return "unknown status";
  }
}

TIRE_API void tire_config_default(struct tire_config *cfg) {
  struct tire_cfg d;
  tire_cfg_defaults(&d);
  memset(cfg, 0, sizeof(*cfg));
  cfg->struct_size = sizeof(*cfg);
  cfg->metrics_len = d.metrics_len;
  memcpy(cfg->weight, d.weight, sizeof(cfg->weight));
  memcpy(cfg->min, d.min, sizeof(cfg->min));
  memcpy(cfg->max, d.max, sizeof(cfg->max));
  memcpy(cfg->std_floor_abs, d.std_floor_abs, sizeof(cfg->std_floor_abs));
  cfg->lambda_outlier = d.lambda_outlier;
  cfg->gamma_spike = d.gamma_spike;
  cfg->base_score = d.base_score;
  cfg->fleet_alpha = d.fleet_alpha;
  cfg->z_clip = d.z_clip;
  cfg->trend_tau_ms = d.trend_tau_ms;
  cfg->std_floor_rel = d.std_floor_rel;
  cfg->sticky_margin = d.sticky_margin;
  cfg->degraded_ratio = d.degraded_ratio;
  cfg->node_timeout_ms = d.node_timeout_ms;
  cfg->baseline_period_ms = d.baseline_period_ms;
  cfg->schema_settle_ms = d.schema_settle_ms;
  cfg->lease_healthy_ms = d.lease_healthy_ms;
  cfg->lease_degraded_ms = d.lease_degraded_ms;
}

TIRE_API void tire_options_default(struct tire_options *o) {
  memset(o, 0, sizeof(*o));
  o->struct_size = sizeof(*o);
  o->ingest = TIRE_INGEST_XDP;
  o->scorer_cpu = -1;
  o->wait = TIRE_WAIT_SPIN;
  o->sleep_ns = 100000;
  o->min_publish_ns = 10000;
  o->idle_park_ns = 2000000;
  o->park_sleep_ns = 50000;
  o->default_strategy = TIRE_LB_SP2C;
}

TIRE_API void tire_lb_options_default(struct tire_lb_options *o) {
  memset(o, 0, sizeof(*o));
  o->struct_size = sizeof(*o);
  o->strategy = TIRE_LB_STRATEGY_COUNT; // "use the engine default"
}

// ---------------------------------------------------------------------------------------------------------
// config
// ---------------------------------------------------------------------------------------------------------
static int config_to_internal(const struct tire_config *in, struct tire_cfg *out) {
  if (in == NULL || in->struct_size < sizeof(*in)) {
    return TIRE_ERR_ABI_MISMATCH;
  }
  if (in->metrics_len < 1 || in->metrics_len > TIRE_MAX_METRICS || in->baseline_period_ms == 0 ||
      in->node_timeout_ms == 0) {
    return TIRE_ERR_INVALID_ARGUMENT;
  }
  for (uint32_t m = 0; m < TIRE_MAX_METRICS; m++) {
    if (!isfinite(in->weight[m]) || !isfinite(in->min[m]) || !isfinite(in->max[m]) || in->min[m] > in->max[m]) {
      return TIRE_ERR_INVALID_ARGUMENT;
    }
  }
  tire_cfg_defaults(out);
  out->metrics_len = in->metrics_len;
  memcpy(out->weight, in->weight, sizeof(in->weight));
  memcpy(out->min, in->min, sizeof(in->min));
  memcpy(out->max, in->max, sizeof(in->max));
  memcpy(out->std_floor_abs, in->std_floor_abs, sizeof(in->std_floor_abs));
  out->lambda_outlier = in->lambda_outlier;
  out->gamma_spike = in->gamma_spike;
  out->base_score = in->base_score;
  out->fleet_alpha = in->fleet_alpha;
  out->z_clip = in->z_clip;
  out->trend_tau_ms = in->trend_tau_ms;
  out->std_floor_rel = in->std_floor_rel;
  out->sticky_margin = in->sticky_margin;
  out->degraded_ratio = in->degraded_ratio;
  out->node_timeout_ms = in->node_timeout_ms;
  out->baseline_period_ms = in->baseline_period_ms;
  out->schema_settle_ms = in->schema_settle_ms;
  out->lease_healthy_ms = in->lease_healthy_ms;
  out->lease_degraded_ms = in->lease_degraded_ms;
  return TIRE_OK;
}

TIRE_API int tire_config_apply(tire_engine_t *ctx, const struct tire_config *cfg, enum tire_config_change kind) {
  if (ctx == NULL || (kind != TIRE_CONFIG_POLICY && kind != TIRE_CONFIG_SCHEMA)) {
    return TIRE_ERR_INVALID_ARGUMENT;
  }
  struct tire_cfg internal;
  int rc = config_to_internal(cfg, &internal);
  if (rc != TIRE_OK) {
    return rc;
  }
  enum tire_cfg_change k = (kind == TIRE_CONFIG_SCHEMA) ? TIRE_CFG_SCHEMA : TIRE_CFG_POLICY;
  return tire_cfg_publish(ctx->cs, &internal, k) ? TIRE_OK : TIRE_ERR_BUSY;
}

TIRE_API uint16_t tire_schema_generation(tire_engine_t *ctx) {
  struct tire_cfg c;
  tire_cfg_read(ctx->cs, &c);
  return (uint16_t)(c.schema_gen & 0xFFFF);
}

TIRE_API void tire_set_topology_epoch(tire_engine_t *ctx, uint16_t epoch) {
  tire_set_topology_epoch_internal(ctx->pub, epoch);
}

// ---------------------------------------------------------------------------------------------------------
// lifecycle
// ---------------------------------------------------------------------------------------------------------
TIRE_API int tire_open(const struct tire_options *opts, tire_engine_t **out) {
  if (opts == NULL || out == NULL) {
    return TIRE_ERR_INVALID_ARGUMENT;
  }
  if (opts->struct_size < sizeof(*opts)) {
    return TIRE_ERR_ABI_MISMATCH;
  }
  if ((unsigned)opts->default_strategy >= TIRE_LB_STRATEGY_COUNT ||
      (opts->ingest != TIRE_INGEST_XDP && opts->ingest != TIRE_INGEST_EXTERNAL) ||
      (opts->ingest == TIRE_INGEST_XDP && opts->ifname == NULL)) {
    return TIRE_ERR_INVALID_ARGUMENT;
  }
  struct tire_cfg initial;
  struct tire_config default_cfg;
  tire_config_default(&default_cfg);
  int rc = config_to_internal(opts->initial_config != NULL ? opts->initial_config : &default_cfg, &initial);
  if (rc != TIRE_OK) {
    return rc;
  }

  struct tire_engine *ctx = alloc64(sizeof(*ctx));
  if (ctx == NULL) {
    return TIRE_ERR_NO_MEMORY;
  }
  ctx->opts = *opts;
  ctx->opts.ifname = NULL; // caller-owned strings are not retained
  ctx->opts.xdp_object_path = NULL;
  ctx->opts.initial_config = NULL;

  if (opts->ingest == TIRE_INGEST_XDP) {
    rc = tire_xdp_attach(opts->ifname, opts->xdp_object_path, &ctx->xdp, &ctx->ing);
    if (rc != TIRE_OK) {
      free(ctx);
      return rc;
    }
  } else {
    ctx->ing = alloc64(sizeof(*ctx->ing));
  }
  ctx->cs = alloc64(sizeof(*ctx->cs));
  ctx->pub = alloc64(sizeof(*ctx->pub));
  if (ctx->ing == NULL || ctx->cs == NULL || ctx->pub == NULL) {
    tire_close(ctx);
    return TIRE_ERR_NO_MEMORY;
  }
  tire_cfg_store_init(ctx->cs, &initial);

  struct tire_runtime_opts ro;
  tire_runtime_opts_default(&ro);
  ro.cpu = opts->scorer_cpu;
  ro.wait = opts->wait;
  ro.sleep_ns = opts->sleep_ns;
  ro.min_publish_ns = opts->min_publish_ns;
  ro.idle_park_ns = opts->idle_park_ns;
  ro.park_sleep_ns = opts->park_sleep_ns;
  if (tire_runtime_start(&ctx->rt, ctx->ing, ctx->cs, ctx->pub, &ro) != 0) {
    tire_close(ctx);
    return TIRE_ERR_THREAD;
  }
  ctx->runtime_started = true;
  *out = ctx;
  return TIRE_OK;
}

TIRE_API void tire_close(tire_engine_t *ctx) {
  if (ctx == NULL) {
    return;
  }
  if (ctx->xdp != NULL) {
    tire_xdp_detach(ctx->xdp); // stop new telemetry first; this also unmaps the shared matrix
    ctx->xdp = NULL;
    ctx->ing = NULL;
  }
  if (ctx->runtime_started) {
    tire_runtime_stop(&ctx->rt);
  }
  free(ctx->ing); // NULL for XDP mode
  free(ctx->cs);
  free(ctx->pub);
  free(ctx);
}

// ---------------------------------------------------------------------------------------------------------
// ingest
// ---------------------------------------------------------------------------------------------------------
TIRE_API int tire_ingest(tire_engine_t *ctx, uint16_t node_id, uint16_t schema_gen, const float *metrics,
                         size_t n_metrics) {
  if (ctx == NULL || metrics == NULL || n_metrics == 0 || n_metrics > TIRE_MAX_METRICS) {
    return TIRE_ERR_INVALID_ARGUMENT;
  }
  if (ctx->opts.ingest != TIRE_INGEST_EXTERNAL) {
    return TIRE_ERR_UNSUPPORTED;
  }
  float padded[METRICS_CAP] = {0};
  memcpy(padded, metrics, n_metrics * sizeof(float));
  switch (tire_ingress_write(ctx->ing, node_id, schema_gen, padded)) {
  case TIRE_INGRESS_OK:
    count(&ctx->ingest_ok);
    return TIRE_OK;
  case TIRE_INGRESS_STALE_SCHEMA:
    count(&ctx->ingest_stale);
    return TIRE_ERR_STALE_SCHEMA;
  case TIRE_INGRESS_BAD_NODE:
    count(&ctx->ingest_bad_node);
    return TIRE_ERR_BAD_NODE;
  default:
    count(&ctx->ingest_busy);
    return TIRE_ERR_BUSY;
  }
}

// ---------------------------------------------------------------------------------------------------------
// clients
// ---------------------------------------------------------------------------------------------------------
TIRE_API int tire_lb_open(tire_engine_t *ctx, const struct tire_lb_options *opts, tire_lb_t **out) {
  if (ctx == NULL || out == NULL) {
    return TIRE_ERR_INVALID_ARGUMENT;
  }
  enum tire_lb_strategy strategy = ctx->opts.default_strategy;
  uint64_t seed = 0;
  if (opts != NULL) {
    if (opts->struct_size < sizeof(*opts)) {
      return TIRE_ERR_ABI_MISMATCH;
    }
    if (opts->strategy != TIRE_LB_STRATEGY_COUNT) {
      if ((unsigned)opts->strategy >= TIRE_LB_STRATEGY_COUNT) {
        return TIRE_ERR_INVALID_ARGUMENT;
      }
      strategy = opts->strategy;
    }
    seed = opts->seed;
  }
  struct tire_lb *c = alloc64(sizeof(*c));
  if (c == NULL) {
    return TIRE_ERR_NO_MEMORY;
  }
  c->ctx = ctx;
  c->strategy = strategy;
  tire_lb_state_init(&c->st, seed ? seed : tire_now_ns());
  *out = c;
  return TIRE_OK;
}

TIRE_API void tire_lb_close(tire_lb_t *client) {
  free(client);
}

TIRE_API int tire_lb_get_batch(tire_lb_t *client, const struct tire_lb_request *reqs, struct tire_ticket *out,
                               size_t n) {
  if (client == NULL || (n > 0 && (reqs == NULL || out == NULL))) {
    return TIRE_ERR_INVALID_ARGUMENT;
  }
  if (n > 0) {
    tire_lb_batch(client->ctx->pub, &client->st, client->strategy, reqs, out, n);
  }
  return TIRE_OK;
}

TIRE_API int tire_lb_get(tire_lb_t *client, const struct tire_lb_request *req, struct tire_ticket *out) {
  return tire_lb_get_batch(client, req, out, 1);
}

// ---------------------------------------------------------------------------------------------------------
// observability
// ---------------------------------------------------------------------------------------------------------
TIRE_API int tire_get_scores(tire_engine_t *ctx, float *scores, uint32_t *active, uint32_t *eligible) {
  if (ctx == NULL || scores == NULL) {
    return TIRE_ERR_INVALID_ARGUMENT;
  }
  uint32_t a = 0;
  uint32_t e = tire_score_copy(ctx->pub, scores, &a);
  if (active != NULL) {
    *active = a;
  }
  if (eligible != NULL) {
    *eligible = e;
  }
  return TIRE_OK;
}

TIRE_API int tire_get_stats(tire_engine_t *ctx, struct tire_stats *out) {
  if (ctx == NULL || out == NULL) {
    return TIRE_ERR_INVALID_ARGUMENT;
  }
  if (out->struct_size < sizeof(*out)) {
    return TIRE_ERR_ABI_MISMATCH;
  }
  const struct tire_scorer *e = ctx->rt.scorer;
  float scores[NODES_CAP];
  uint32_t active = 0;
  uint32_t eligible = tire_score_copy(ctx->pub, scores, &active);
  out->active_nodes = active;
  out->eligible_nodes = eligible;
  out->publishes = load_count(&e->st_publishes);
  out->scored_tiles = load_count(&e->st_tiles);
  out->cold_starts = load_count(&e->st_cold_starts);
  out->full_sweeps = load_count(&e->st_full_sweeps);
  out->snapshot_retries = load_count(&e->st_snapshot_retries);
  out->node_joins = load_count(&e->st_joins);
  out->node_leaves = load_count(&e->st_leaves);
  out->ingest_ok = load_count(&ctx->ingest_ok);
  out->ingest_stale_schema = load_count(&ctx->ingest_stale);
  out->ingest_busy = load_count(&ctx->ingest_busy);
  out->ingest_bad_node = load_count(&ctx->ingest_bad_node);
  return TIRE_OK;
}
