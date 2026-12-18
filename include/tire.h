/*
 * TIRE (Telemetry-Informed Routing Engine) public C API.
 *
 * Terminology
 *   Router  : the whole deployed device = TIRE + your transport frontend (the egress loop that carries traffic).
 *   TIRE    : this library. It ingests node telemetry, scores every node, and publishes the scores lock-free.
 *   LB API  : tire_lb_*. Each frontend thread opens one tire_lb_t and asks it for routing tickets.
 *
 * Typical use
 *   tire_engine_t *e;  tire_open(&opts, &e);                    // once
 *   tire_lb_t *lb;     tire_lb_open(e, NULL, &lb);              // once per frontend thread
 *   struct tire_ticket t; tire_lb_get(lb, &req, &t);            // per request (or tire_lb_get_batch)
 *   tire_lb_close(lb);  tire_close(e);
 *
 * Thread safety
 *   tire_open / tire_close                     : one thread; close only after every tire_lb_t is closed.
 *   tire_config_apply                          : any thread; returns TIRE_ERR_BUSY instead of blocking when racing.
 *   tire_ingest                                : any thread (lock-free).
 *   tire_get_stats / tire_get_scores           : any thread.
 *   tire_lb_open / tire_lb_get / _get_batch    : a tire_lb_t belongs to ONE thread; create one per thread.
 *
 * ABI
 *   Opaque handles, C linkage, errno-style status codes (negative = error), struct_size in every input struct so
 *   fields can be appended without breaking callers. Only symbols marked TIRE_API are exported.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TIRE_API __attribute__((visibility("default")))

enum {
  TIRE_API_VERSION = 0x00010000, /* major << 16 | minor << 8 | patch */
  TIRE_MAX_NODES = 512,          /* compile-time capacity of the library build (node ids are 0 .. TIRE_MAX_NODES-1) */
  TIRE_MAX_METRICS = 16,         /* floats per node per telemetry packet */
  TIRE_NO_NODE = 0xFFFF
};

enum tire_status {
  TIRE_OK = 0,
  TIRE_ERR_INVALID_ARGUMENT = -22,
  TIRE_ERR_NO_MEMORY = -12,
  TIRE_ERR_BUSY = -16,        /* lost a race; retry */
  TIRE_ERR_UNSUPPORTED = -95, /* e.g. XDP ingest in a build without libbpf */
  TIRE_ERR_IO = -5,           /* XDP/BPF load, attach or mmap failed (usually missing privileges) */
  TIRE_ERR_ABI_MISMATCH = -1000,
  TIRE_ERR_STALE_SCHEMA = -1001, /* telemetry carries an old schema generation (dropped) */
  TIRE_ERR_BAD_NODE = -1002,     /* node id >= TIRE_MAX_NODES */
  TIRE_ERR_THREAD = -1003
};

/* Selection strategy applied to the published scores. Chosen per tire_lb_t at tire_lb_open(). */
enum tire_lb_strategy {
  TIRE_LB_SP2C = 0, /* sticky power of two choices (proposed default) */
  TIRE_LB_P2C,      /* power of two choices, no stickiness */
  TIRE_LB_GREEDY,   /* global argmax of score (herding baseline) */
  TIRE_LB_RANDOM,   /* uniform over eligible nodes */
  TIRE_LB_RR,       /* round robin over eligible nodes */
  TIRE_LB_WRR,      /* smooth weighted round robin, weight = score */
  TIRE_LB_WRAND,    /* weighted random, P(i) proportional to score */
  TIRE_LB_WRDV,     /* weighted rendezvous hashing keyed by tire_lb_request.key */
  TIRE_LB_STRATEGY_COUNT
};

enum tire_ingest_source {
  TIRE_INGEST_XDP = 0,     /* attach the bundled XDP program to options.ifname (needs root / CAP_BPF, CAP_NET_ADMIN) */
  TIRE_INGEST_EXTERNAL = 1 /* your code feeds telemetry with tire_ingest() (user-space bridges, tests, simulations) */
};

enum tire_wait_mode {
  TIRE_WAIT_SPIN = 0, /* busy-poll with pause; parks after idle_park_ns without work */
  TIRE_WAIT_SLEEP = 1 /* fixed cadence of sleep_ns */
};

enum tire_config_change {
  TIRE_CONFIG_POLICY = 0, /* weights, bounds, penalties...: full re-score, state preserved */
  TIRE_CONFIG_SCHEMA = 1  /* metric slots remapped/added/removed: membership reset and cold start */
};

enum tire_ticket_flags {
  TIRE_TICKET_STICKY = 1u << 0,    /* previous node retained by hysteresis */
  TIRE_TICKET_DEGRADED = 1u << 1,  /* fewer than degraded_ratio of active nodes are eligible */
  TIRE_TICKET_NO_BACKUP = 1u << 2, /* backup == primary (only one candidate) */
  TIRE_TICKET_NO_NODE = 1u << 3    /* nothing eligible: primary == TIRE_NO_NODE */
};

/* Scoring policy. Start from tire_config_default() and change what you need. Weight < 0 means "lower is better". */
struct tire_config {
  uint32_t struct_size;
  uint32_t metrics_len; /* 1 .. TIRE_MAX_METRICS */
  float weight[TIRE_MAX_METRICS];
  float min[TIRE_MAX_METRICS]; /* circuit breaker bounds: a node outside [min, max] on any metric is ineligible */
  float max[TIRE_MAX_METRICS];
  float std_floor_abs[TIRE_MAX_METRICS]; /* lower bound on the fleet standard deviation, per metric */
  float lambda_outlier;                  /* one-sided quadratic penalty for being worse than the fleet */
  float gamma_spike;                     /* penalty for sudden worsening versus the node's own recent trend */
  float base_score;
  float fleet_alpha; /* EWMA factor of the fleet baseline, per baseline period */
  float z_clip;
  float trend_tau_ms;  /* memory of the spike penalty */
  float std_floor_rel; /* sigma >= std_floor_rel * |fleet mean| */
  float sticky_margin; /* score points a previous node may trail the best candidate and still be kept */
  float degraded_ratio;
  uint32_t node_timeout_ms; /* silent this long => node leaves the fleet */
  uint32_t baseline_period_ms;
  uint32_t schema_settle_ms; /* wait after a schema change for nodes to re-report */
  uint32_t lease_healthy_ms; /* ticket lease advertised when healthy / degraded */
  uint32_t lease_degraded_ms;
};

struct tire_options {
  uint32_t struct_size;
  enum tire_ingest_source ingest;
  const char *ifname;          /* TIRE_INGEST_XDP only */
  const char *xdp_object_path; /* NULL: $TIRE_XDP_OBJECT, ./xdp.o, /usr/local/share/tire/xdp.o */
  int scorer_cpu;              /* pin the scorer thread; -1 = no pinning */
  enum tire_wait_mode wait;
  uint32_t sleep_ns;       /* TIRE_WAIT_SLEEP cadence */
  uint32_t min_publish_ns; /* coalesce publications; 0 = publish every change */
  uint32_t idle_park_ns;   /* TIRE_WAIT_SPIN: park after this long without work */
  uint32_t park_sleep_ns;
  enum tire_lb_strategy default_strategy;   /* used by clients that do not choose one */
  const struct tire_config *initial_config; /* NULL: tire_config_default() */
};

struct tire_lb_options {
  uint32_t struct_size;
  enum tire_lb_strategy strategy;
  uint64_t seed; /* 0: derived from the clock */
};

struct tire_lb_request {
  uint64_t key;       /* stable per flow/session key (rendezvous hashing) */
  uint16_t last_node; /* previous primary for this flow, TIRE_NO_NODE if none (sticky strategies) */
};

struct tire_ticket {
  uint16_t primary_node_index;
  uint16_t backup_node_index;
  uint16_t topology_epoch; /* set with tire_set_topology_epoch(); bump when your endpoint table changes */
  uint16_t lease_ttl_ms;
  uint32_t primary_score_fixed; /* score * 100 */
  uint32_t flags;               /* enum tire_ticket_flags */
} __attribute__((packed));

struct tire_stats {
  uint32_t struct_size;
  uint32_t active_nodes;
  uint32_t eligible_nodes;
  uint64_t publishes;
  uint64_t scored_tiles;
  uint64_t cold_starts;
  uint64_t full_sweeps;
  uint64_t snapshot_retries;
  uint64_t node_joins;
  uint64_t node_leaves;
  uint64_t ingest_ok; /* tire_ingest() counters (external ingest only) */
  uint64_t ingest_stale_schema;
  uint64_t ingest_busy;
  uint64_t ingest_bad_node;
};

typedef struct tire_engine tire_engine_t;
typedef struct tire_lb tire_lb_t;

TIRE_API uint32_t tire_api_version(void);
TIRE_API const char *tire_strerror(int status);
TIRE_API const char *tire_lb_strategy_name(enum tire_lb_strategy strategy);
TIRE_API int tire_lb_strategy_parse(const char *name, enum tire_lb_strategy *out);

TIRE_API void tire_config_default(struct tire_config *cfg);
TIRE_API void tire_options_default(struct tire_options *opts);
TIRE_API void tire_lb_options_default(struct tire_lb_options *opts);

/* Engine lifecycle. */
TIRE_API int tire_open(const struct tire_options *opts, tire_engine_t **out);
TIRE_API void tire_close(tire_engine_t *ctx); /* NULL is a no-op */

/* Control plane. */
TIRE_API int tire_config_apply(tire_engine_t *ctx, const struct tire_config *cfg, enum tire_config_change kind);
TIRE_API uint16_t tire_schema_generation(tire_engine_t *ctx); /* generation telemetry senders must stamp */
TIRE_API void tire_set_topology_epoch(tire_engine_t *ctx, uint16_t epoch);

/* Telemetry ingest for TIRE_INGEST_EXTERNAL (same lock-free protocol as the XDP program). */
TIRE_API int tire_ingest(tire_engine_t *ctx, uint16_t node_id, uint16_t schema_gen, const float *metrics,
                         size_t n_metrics);

/* Load balancing API (data plane): one tire_lb_t per frontend thread. */
TIRE_API int tire_lb_open(tire_engine_t *ctx, const struct tire_lb_options *opts, tire_lb_t **out);
TIRE_API void tire_lb_close(tire_lb_t *lb); /* NULL is a no-op */
TIRE_API int tire_lb_get(tire_lb_t *lb, const struct tire_lb_request *req, struct tire_ticket *out);
/* n tickets from ONE consistent score snapshot. */
TIRE_API int tire_lb_get_batch(tire_lb_t *lb, const struct tire_lb_request *reqs, struct tire_ticket *out, size_t n);

/* Observability. */
TIRE_API int tire_get_stats(tire_engine_t *ctx, struct tire_stats *out);
/* Copies the latest published scores (TIRE_MAX_NODES floats; 0 = ineligible). active/eligible may be NULL. */
TIRE_API int tire_get_scores(tire_engine_t *ctx, float *scores, uint32_t *active, uint32_t *eligible);

#ifdef __cplusplus
}
#endif
