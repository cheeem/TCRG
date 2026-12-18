# TIRE: Telemetry-Informed Routing Engine

TIRE turns fleet telemetry into per-request routing decisions. Node telemetry is ingested in the kernel (XDP) or by your own
code, scored with SIMD kernels on a dedicated thread, published lock-free, and handed to frontend threads as 16-byte routing
tickets by the load balancing (LB) API.

**Vocabulary.** The *Router* is the whole deployed device: TIRE plus your frontend egress loop (TCP/QUIC/UDP/gRPC...).
*TIRE* is this library. The *LB API* (`tire_lb_*`) is what each frontend thread calls. C identifiers never contain
"router"; they use `tire_` (library), `tire_lb_` (load balancing API) and `tire_scorer` (internal scoring thread).

## Using the library

```c
#include <tire.h>

struct tire_options o;  tire_options_default(&o);
o.ingest = TIRE_INGEST_XDP;  o.ifname = "eth0";            // or TIRE_INGEST_EXTERNAL + tire_ingest()
tire_engine_t *engine;  tire_open(&o, &engine);             // once per process

tire_lb_t *lb;  tire_lb_open(engine, NULL, &lb);            // once per frontend thread
struct tire_lb_request req = {.key = flow_id, .last_node = prev_node};
struct tire_ticket t;  tire_lb_get(lb, &req, &t);           // per request (tire_lb_get_batch for many)
// t.primary_node_index, t.backup_node_index, t.lease_ttl_ms, t.flags ...

tire_lb_close(lb);  tire_close(engine);
```

`examples/frontend_loop.c` is a complete minimal frontend. The public API is `include/tire.h` (opaque handles, errno-style
status codes, `struct_size` in every input struct, only `TIRE_API` symbols exported).

## Layout

    include/tire.h       public C API                       cmd/tired.c        reference daemon (public API only)
    src/api.c            API implementation                 examples/          minimal frontend
    src/scorer.[ch]      scoring thread, baselines, liveness, score publisher
    src/score.h          compile-time SIMD kernels (AVX-512, AVX2+FMA, NEON, scalar) + scalar oracle
    src/lb.[ch]          load balancing strategies (sp2c, p2c, greedy, random, rr, wrr, wrand, wrdv)
    src/config.h         immutable config snapshots (4-slot ring)       src/shared.h   kernel/user ABI
    src/xdp.c            XDP program                        src/xdp_loader.c | xdp_stub.c   (WITH_XDP=1|0)
    tests/correctness/   score kernels, end to end, double-precision oracle, LB strategies, API contract
    tests/bench/ tests/sim/   benchmarks and the cluster simulator          tools/   report.py, lint, telemetry_sender
    docs/SCORING.md      the math

## Build, test, install

    make                    # libtire.{a,so}, tired, xdp.o      (WITH_XDP=0: no libbpf, external ingest only)
    make test               # every correctness test on every SIMD tier the host supports, plus style lint
    make test-neon          # NEON kernels under qemu-user
    make install PREFIX=/usr/local
    make help

## Benchmarks -> graphs and spreadsheets

Every benchmark writes a **tidy CSV** (one row per measurement, header row, no merged cells) into `results/`:

| make target | CSV | columns |
|---|---|---|
| `bench-quality` | `quality*.csv` | scenario, sweep, sweep_value, policy, seed, nodes, clients, mean_ms, p50_ms, p99_ms, p999_ms, post_event_p99_ms, fail_pct, util_cv, util_max, switch_pct, recover_ms |
| `bench-lb` | `lb.csv` | strategy, eligible, batch, threads, ns_per_ticket, mtickets_per_s |
| `bench-ingest` | `ingest.csv` | variant, writers, hot_nodes, writes_mps, drop_pct, tiles_read_mps, torn_reads |
| `bench-latency` | `latency.csv` | mode, event, iteration, latency_us (raw samples) |

**One command:** `make report SEEDS=5 QUICK=0` runs the benchmarks (quality with 5 seeds and all sweeps) and then
`tools/report.py`, which writes `results/report.md`, `results/figures/*.png` and `results/summary_quality.csv`
(mean and 95% CI per scenario/policy/metric, ready to chart in a spreadsheet). `make report-only` re-renders from existing CSVs.
Needs `python3` and `matplotlib`.

**Spreadsheet route:** open any CSV directly. For `quality*.csv`, build a pivot table with rows = `policy`, columns = none,
values = AVERAGE of `p99_ms`, filtered by `scenario`; the seed column gives you the spread. For sweeps filter
`sweep` = `report_ms` | `clients` | `rho` and chart `sweep_value` on the x axis, one series per `policy`.

Useful sweeps: `make bench-quality SEEDS=5 SWEEP=all` (telemetry period, number of client proxies, offered load).
Run `bench-latency` and `bench-ingest` on isolated cores of a real NIC host; the simulator-based benchmarks are deterministic.
