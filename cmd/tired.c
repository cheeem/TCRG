// tired: reference daemon built only on the public API (include/tire.h).
//   tired --iface eth0 [--cpu 2] [--strategy sp2c] [--wait spin|sleep] [--metrics 6]
//               [--xdp-object build/xdp.o] [--csv stats.csv]
// Prints one status line per second and, with --csv, appends a time series (for graphs / spreadsheets).
#define _GNU_SOURCE
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "tire.h"

static volatile sig_atomic_t g_stop;

static void on_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

static void usage(const char *argv0) {
  fprintf(stderr,
          "usage: %s --iface IFACE [--cpu N] [--strategy NAME] [--wait spin|sleep] [--metrics N]\n"
          "          [--xdp-object PATH] [--csv FILE]\n",
          argv0);
}

int main(int argc, char **argv) {
  struct tire_options opts;
  tire_options_default(&opts);
  struct tire_config cfg;
  tire_config_default(&cfg);
  cfg.metrics_len = 6;
  const char *csv_path = NULL;
  enum tire_lb_strategy strategy = TIRE_LB_SP2C;

  for (int i = 1; i < argc; i++) {
    bool has_value = i + 1 < argc;
    if (!strcmp(argv[i], "--iface") && has_value) {
      opts.ifname = argv[++i];
    } else if (!strcmp(argv[i], "--cpu") && has_value) {
      opts.scorer_cpu = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--wait") && has_value) {
      opts.wait = strcmp(argv[++i], "sleep") == 0 ? TIRE_WAIT_SLEEP : TIRE_WAIT_SPIN;
    } else if (!strcmp(argv[i], "--metrics") && has_value) {
      cfg.metrics_len = (uint32_t)atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--xdp-object") && has_value) {
      opts.xdp_object_path = argv[++i];
    } else if (!strcmp(argv[i], "--csv") && has_value) {
      csv_path = argv[++i];
    } else if (!strcmp(argv[i], "--strategy") && has_value) {
      if (tire_lb_strategy_parse(argv[++i], &strategy) != TIRE_OK) {
        fprintf(stderr, "unknown strategy '%s'\n", argv[i]);
        return 2;
      }
    } else {
      usage(argv[0]);
      return 2;
    }
  }
  if (opts.ifname == NULL) {
    usage(argv[0]);
    return 2;
  }
  opts.default_strategy = strategy;
  opts.initial_config = &cfg;

  tire_engine_t *ctx = NULL;
  int rc = tire_open(&opts, &ctx);
  if (rc != TIRE_OK) {
    fprintf(stderr, "tire_open: %s (%d)\n", tire_strerror(rc), rc);
    return 1;
  }
  tire_lb_t *client = NULL;
  rc = tire_lb_open(ctx, NULL, &client);
  if (rc != TIRE_OK) {
    fprintf(stderr, "tire_lb_open: %s\n", tire_strerror(rc));
    tire_close(ctx);
    return 1;
  }
  FILE *csv = csv_path ? fopen(csv_path, "w") : NULL;
  if (csv != NULL) {
    fprintf(csv, "t_s,active,eligible,publishes,scored_tiles,cold_starts,full_sweeps,snapshot_retries\n");
  }
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  printf("tired: iface=%s strategy=%s scorer_cpu=%d\n", opts.ifname, tire_lb_strategy_name(strategy), opts.scorer_cpu);

  time_t start = time(NULL);
  struct tire_lb_request req = {.key = 1, .last_node = TIRE_NO_NODE};
  while (!g_stop) {
    sleep(1);
    struct tire_stats st = {.struct_size = sizeof(st)};
    struct tire_ticket t;
    tire_get_stats(ctx, &st);
    tire_lb_get(client, &req, &t);
    printf("active=%u eligible=%u publishes=%lu | ticket primary=%u backup=%u score=%.2f flags=0x%x lease=%ums\n",
           st.active_nodes, st.eligible_nodes, (unsigned long)st.publishes, t.primary_node_index, t.backup_node_index,
           t.primary_score_fixed / 100.0, t.flags, t.lease_ttl_ms);
    if (csv != NULL) {
      fprintf(csv, "%ld,%u,%u,%lu,%lu,%lu,%lu,%lu\n", (long)(time(NULL) - start), st.active_nodes, st.eligible_nodes,
              (unsigned long)st.publishes, (unsigned long)st.scored_tiles, (unsigned long)st.cold_starts,
              (unsigned long)st.full_sweeps, (unsigned long)st.snapshot_retries);
      fflush(csv);
    }
  }
  if (csv != NULL) {
    fclose(csv);
  }
  tire_lb_close(client);
  tire_close(ctx);
  return 0;
}
