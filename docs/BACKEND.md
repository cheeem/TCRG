# The TIRE backend: ingest, scoring, and publication

"Backend" means everything TIRE does *before* a routing decision is made: it receives node telemetry, maintains a
fleet-relative view of every node, and publishes that view for readers. The **frontend** (your transport loop) is not part of
this project; it talks to the backend only through the load balancing (LB) API, which reads what the backend publishes.
`docs/SCORING.md` explains the scoring *math*. This document explains the *machinery*: threads, shared memory, ordering,
timing, and failure behaviour.

Source map: `src/xdp.c` (kernel ingest), `src/shared.h` (shared layout), `src/scorer.c` / `scorer.h` (scoring thread and
publisher), `src/score.h` (SIMD kernels), `src/config.h` (config ring), `src/api.c` (lifecycle), `src/lb.c` (the reader side of
the publisher).

---

## 1. The whole picture

```
 node agents ──UDP:9999──►  NIC RX queues (several cores)
                                  │  XDP program, one invocation per packet, then XDP_DROP
                                  ▼
 ┌──────────────────────── tire_ingress  (one shared memory region) ───────────────────────┐
 │ schema_gen │ dirty_tiles (1 bit/tile) │ alive_nodes (1 bit/node) │ seq[tile][16] │ nodes[] │
 └──────────────────────────────────────────────┬────────────────────────────────────────────┘
        writers: XDP cores (or tire_ingest())   │   reader: the scorer thread (1 thread, optionally pinned)
                                                ▼
                      ┌───────────────────── scorer thread ─────────────────────┐
                      │ config ► membership/liveness ► dirty tiles ► snapshot ►    │
                      │ transpose ► SIMD score ► (baselines every 50 ms) ► publish │
                      └──────────────┬───────────────────────────────┬──────────────┘
                 reads config ring   │                               │ writes score publisher (4-slot ring)
                 (control plane)     ▼                               ▼
                         tire_config_apply()            frontend threads: tire_lb_get / tire_lb_get_batch
```

There are exactly three kinds of actor, and each shared structure has a fixed set of writers and readers:

| Shared structure | Writers | Readers | Synchronisation |
|---|---|---|---|
| `tire_ingress.nodes[]`, `seq[][]` | XDP cores / `tire_ingest()` callers (many) | scorer (1) | per-node CAS seqlock |
| `dirty_tiles`, `alive_nodes` | XDP cores (set bits) and scorer (clears bits) | scorer / XDP | atomic OR, atomic exchange |
| `tire_ingress.schema_gen` | scorer only | every XDP invocation | plain atomic store / load |
| config ring (`tire_cfg_store`) | control plane (any thread, try-lock) | scorer | per-slot seqlock + monotone count |
| score publisher (`tire_score_publisher`) | scorer only | all frontend threads | per-slot seqlock + monotone count |

Nothing in the backend takes a mutex or blocks. The only places that can wait are bounded retry loops (seqlock readers), and
those retry only when a writer is actively changing the very data being read.

---

## 2. Ingest: what a telemetry packet does

### 2.1 Wire format
A packet is UDP to port 9999 carrying `tire_wire_packet` (68 bytes, packed, host byte order):

| field | size | meaning |
|---|---|---|
| `node_id` | u16 | index of the sender, `0 .. NODES_CAP-1` |
| `schema_gen` | u16 | low 16 bits of the schema generation the sender believes is current |
| `metrics[16]` | 16 × f32 | the metric slots; unused slots are zero |

### 2.2 The XDP program (`xdp.c`)
For each packet, in order:

1. Parse Ethernet, IPv4, UDP with explicit bounds checks; anything that is not IPv4/UDP to the telemetry port, or is an IP
   fragment, gets `XDP_PASS` and is left to the normal stack.
2. Look up the single map entry (the shared `tire_ingress`).
3. **Schema filter.** If `pkt->schema_gen != ingress.schema_gen`, drop the packet. This rejects late packets sent under an
   old metric layout (section 6.3).
4. Reject `node_id >= NODES_CAP`.
5. **Take the node's seqlock without blocking.** Read the node's `u32` counter `s`. If it is odd, another writer owns the node:
   drop. Otherwise do one compare-and-swap `s -> s+1`; if it fails, another core won the race: drop.
6. Copy the 16 floats into the node's private 64-byte line.
7. **Release** the seqlock by storing `s+2` with release semantics (even again).
8. Set the node's *alive* bit and its tile's *dirty* bit, each only if not already set ("test-before-set").
9. `XDP_DROP`. Nothing is ever delivered to a socket.

Dropping on contention is deliberate: the system synchronises **state**, not messages. A dropped sample is superseded by the
node's next sample, so there is no queue to build up and no back-pressure to manage.

### 2.3 Why this protocol is correct

* **Torn writes are impossible.** Two writers cannot both be inside a node's critical section: the CAS can succeed for only
  one of them, and the loser drops. (The original design used two `fetch_add`s; with two writers the parity can flip while a
  write is still in progress, so a reader could accept mixed data.)
* **Torn reads are detected.** The reader (section 5.1) loads all 16 counters of a tile, copies the tile, and re-loads the
  counters. If any counter was odd or changed, the copy is discarded.
* **One locked instruction per packet on the data path.** The acquire is one CAS (a locked operation); the release is a plain
  store on x86 (a release store is just a `mov` under TSO). The alive/dirty bits use test-before-set, so under steady load they
  are normally already set and the locked OR is skipped, which also stops NIC cores bouncing the shared mask line.
* **Why skipping the OR is safe.** Suppose a writer sees the dirty bit already set and skips the OR. The scorer may clear the
  bit at any moment, but its snapshot of that tile only begins *after* the clear, and the writer's seqlock acquire (a fully
  ordered CAS) happened before the writer even looked at the bit. So the scorer's counter loads cannot miss the writer: it will
  see the counter odd and wait, or see the completed write. No update is lost, whichever way the race goes.

### 2.4 External ingest
`tire_ingest()` runs the same protocol (`ingress_write.h`) in user space, including the schema check and drop-on-contention.
It exists for user-space bridges, tests and simulations. Results are `TIRE_OK`, `TIRE_ERR_STALE_SCHEMA`, `TIRE_ERR_BAD_NODE`
or `TIRE_ERR_BUSY`.

---

## 3. Memory layout and tiles

```
tire_ingress (about 35 KB)
  schema_gen            64 B   own line: read by every XDP packet, written only on schema change
  dirty_tiles           64 B   1 bit per TILE (not per node): 32 tiles for 512 nodes, one 64-bit word
  alive_nodes           64 B   1 bit per node: 8 words
  seq[32][16] u32     2048 B   one cache line of counters per tile
  nodes[512]         32768 B   one 64-byte line (16 floats) per node
```

**A tile is 16 consecutive nodes.** It is the unit of dirty tracking, of seqlock snapshots, and of SIMD scoring.

**Why storage is per node (AoS) but computation is per metric (AoSoA).** SIMD wants one register to hold *one metric of 16
nodes*. Storing it that way (`[tile][metric][lane]`) makes every packet write 16 different cache lines that all 16 nodes of
the tile share, so writers for different nodes on different NIC cores would constantly invalidate each other's lines. Instead,
each node owns exactly one line, and the scorer pays a 16x16 transpose per scored tile (about 64 shuffle instructions in AVX-512;
a scalar loop on other targets). The write side, which runs in the softIRQ on every packet, gets cheap; the read side, which
runs on a dedicated core, absorbs the cost.

---

## 4. The scorer thread

One thread (`scorer_main` in `scorer.c`) owns all scoring state: `tire_scorer` holds the trend array (32 KB), fleet baselines,
the scorer-private membership set, per-tile bookkeeping and the staged publication arrays. Nothing else writes to it, so none of
it needs synchronisation. Other threads read only the counters used for statistics (relaxed atomic loads).

### 4.1 The outer loop
```
loop:
  now = clock_monotonic()
  r = step(now)                           // everything in section 4.2
  if (r & CHANGED) pending = true
  if (pending && now - last_publish >= min_publish_ns) { publish(); pending = false }
  if (r & WORKED or just published) idle_since = now; continue
  idle policy:
     SLEEP mode : nanosleep(sleep_ns)                       (fixed cadence; default 100 us)
     SPIN  mode : pause; after idle_park_ns (2 ms) of no work, nanosleep(park_sleep_ns = 50 us) until work appears
```
* `step` returns two flags: `WORKED` (something was processed, so do not idle) and `CHANGED` (scores changed, so publish).
* **Publish coalescing.** `min_publish_ns` (default 10 us) caps the publication rate. A burst of packets yields many `CHANGED`
  results but only one publication per interval; `pending` carries the obligation across loop iterations. `0` publishes every change.
* **Why spin.** A fixed 100 us sleep adds up to 100 us of pickup latency plus wake-up jitter. Polling costs a core but brings
  pickup latency down to the loop iteration time. The scorer polls with *plain loads*, and takes the atomic `exchange` on the
  dirty word only when the load is non-zero. An unconditional exchange would take the cache line exclusive on every spin and steal it
  from the XDP cores on every packet.
* The thread sets `PR_SET_TIMERSLACK` to 1 ns so sleeps are not rounded up, and can be pinned with `scorer_cpu`.

### 4.2 One `step`, in order
1. **Config.** One acquire load of the config ring's `publish_count`. If it changed, copy the new snapshot (seqlock-validated).
   A changed `schema_gen` runs the schema protocol (6.3); a changed `policy_gen` only requests a full re-score.
2. **Fast-path joins.** Any node whose alive bit is set but which is not in the scorer's membership set joins now (5.2), so a
   new node is scored on the next pass and not at the next epoch.
3. **Epoch (every `baseline_period_ms`, default 50 ms).** Run the liveness check (5.2) and flag that the fleet baselines must be
   refreshed.
4. **Collect work.** Atomically take-and-clear the dirty-tile word(s), OR in the scorer's own `force_tiles` (tiles whose membership
   changed, and tiles whose snapshot attempt failed and must be retried). Recount active nodes if membership changed.
5. **Cold start**, if nothing has been scored yet (or the schema changed) and the settle window has passed (6.2).
6. **Baselines.** If flagged, update the fleet baselines (6.1) and request a full sweep, because every z-score depends on them.
7. **Full sweep**, if requested (epoch, policy change): add every tile that has an active node to the work set.
8. **Score** every tile in the work set (section 5.3).

Idle cost of a step: one load of the config count, eight loads of the alive words, a timestamp compare, and one load of the dirty
word. No locked instructions, no stores to shared lines.

---

## 5. Membership, snapshots, tile scoring

### 5.1 Tile snapshot (the seqlock reader)
```
repeat (at most 4096 attempts):
   s0[0..15] = relaxed loads of the tile's 16 counters;   if any is odd: pause, retry
   fence(acquire)
   copy the tile's 16 node lines (1 KB) into a local buffer
   fence(acquire)
   if all 16 counters still equal s0: success
```
A bounded attempt count means a wedged counter can never hang the scorer; the tile is re-queued in `force_tiles` and retried on the
next step (`snapshot_retries` counts these). The copy itself is a plain `memcpy`; correctness comes from the surrounding
counter checks, as in any seqlock.

### 5.2 Membership and liveness
The scorer keeps a **private** set of active nodes. The kernel only reports "heard from node *i* recently" through the alive bits.

* **Join:** an alive bit for a node not in the set. The node is added, its miss counter reset, its tile is queued, and its
  `prev_ok` bit is cleared so its trend is seeded from its own first sample (no phantom spike).
* **Epoch check:** the scorer atomically takes and clears all alive words. For nodes in the set: alive resets the miss counter;
  absent increments it, and at `node_timeout_ms / baseline_period_ms` consecutive misses (20 with the defaults: 1 s / 50 ms)
  the node **leaves**. Its tile is queued so its score is rewritten as 0.
* Consequence: a crashed node stops being eligible no later than about `node_timeout_ms + baseline_period_ms` after its last packet.
  A node that reports slower than `node_timeout_ms` will flap, so set the timeout to several reporting periods.

### 5.3 Scoring a tile (`process_tile`)
1. If the tile has no active node: write zeros, clear its state, done.
2. Snapshot (5.1); on failure re-queue.
3. Transpose the 16x16 block to `[metric][lane]`.
4. Compute `alpha = 1 - exp(-dt / tau)` from the time since *this tile* was last scored, so spike memory decays with wall-clock time
   regardless of how often tiles happen to be scored.
5. Run the SIMD kernel (`score.h`): breaker check, z-scores, penalties, trend update; it returns the mask of valid lanes.
6. Store scores for the 16 lanes; record the valid mask (it becomes the trend-validity mask `prev_ok` and the population for
   the next baseline update).

A packet therefore causes at most one re-score of its 16-node tile; many packets to the same tile between passes cost one.

---

## 6. Baselines, cold start, configuration changes

### 6.1 Fleet baselines
Every epoch the scorer recomputes mean and variance of each metric over the *valid* nodes' trends (two passes, in `double`),
folds them into the EWMA, applies the standard-deviation floors, and caches `1/sigma`. Excluding invalid nodes means NaN
senders and breaker-tripped nodes cannot move the fleet norm. Formulas are in `SCORING.md` section 3. Because every z-score
depends on the baselines, each baseline refresh is followed by a full sweep: about 32 tiles every 50 ms regardless of traffic.

### 6.2 Cold start
Before the first scoring there are no baselines, and valid lanes are not even known. Cold start therefore does two sweeps:
pass 1 uses placeholder baselines to find which lanes are valid and to seed every trend from live data; the baselines are then
initialised directly from those trends; pass 2 produces the real scores. It runs once the first node has joined **and** the
settle window (`schema_settle_ms`, default 100 ms) has elapsed, so a burst of nodes joining together shapes the first baseline
instead of a single early arrival.

### 6.3 Configuration changes: policy versus schema
Configuration is published by any thread through a 4-slot ring of immutable snapshots. The writer takes a non-blocking try-lock
(`TIRE_ERR_BUSY` if another publisher is mid-flight), writes the next slot under its seqlock, then bumps a monotonic
`publish_count` with release semantics. The count never wraps in practice, so the scorer can never confuse "four publishes ago"
with "no change" (a bare ring index could). The scorer compares one integer per step and copies the snapshot only on change.

* **Policy change** (weights, bounds, penalties, floors, alpha, tau...): trends and baselines survive; the scorer does one full sweep.
* **Schema change** (the meaning of metric slots changed): all stored data is meaningless under the new layout, so the protocol is:
  1. store the new generation into `tire_ingress.schema_gen` (so XDP immediately starts dropping old-generation packets),
  2. clear the scorer's membership, the alive bits, all scores and all trend state,
  3. wait `schema_settle_ms` for nodes to re-report under the new schema,
  4. cold start (6.2).

  One narrow race remains: a packet that passed the XDP schema check just before step 1 can still land after step 2, so that node
  may briefly carry old-schema data. Its next packet overwrites it. Senders learn the current generation from
  `tire_schema_generation()`.

---

## 7. Publication

### 7.1 What is published
After a scoring pass the scorer builds three arrays and a small header:

* `scores[512]` : the score of every node; `0` means ineligible (not active, circuit breaker tripped, or dead);
* `eligible_ids[]` : the compact list of nodes with `score > 0`, built by a branch-free compaction loop;
* `cum[]` : prefix sums of the scores in list order (used by weighted-random selection);
* header: eligible and active counts, a `DEGRADED` flag (set if nothing is eligible, or fewer than `degraded_ratio` of the active
  nodes are), the lease TTL to advertise (`lease_healthy_ms` or `lease_degraded_ms`), the sticky margin, the topology epoch,
  and the publish timestamp.

The compact list is what lets selection draw only live nodes: with a sparse fleet, sampling all 512 slots would waste most draws
on dead entries.

### 7.2 The ring
```
tire_score_publisher
   publish_count   (own cache line, u64, monotone)
   slots[4]        each: seq(u32) | header | scores[512] | eligible_ids[512] | cum[512]    about 5 KB, 64-byte aligned
```
**Writer (the scorer only):**
```
slot = &slots[(publish_count + 1) & 3]          // never the slot readers are currently directed to
slot.seq  += 1 (odd);  release fence
write scores, ids, cum, header
slot.seq  += 1 (even), release store
publish_count += 1, release store               // only now do readers move to the new slot
```
**Reader (the LB API, in frontend threads):**
```
c   = acquire load of publish_count
s   = &slots[c & 3];   q0 = acquire load of s.seq;   if odd: retry
read what is needed for the whole batch
fence(acquire);  if s.seq != q0: retry the batch
```
Why this shape:

* **Readers never block the writer and never wait for each other.** There is exactly one writer and any number of readers, and
  readers write nothing.
* **The writer never touches the slot readers are directed to.** It always fills slot `count+1` while readers use `count`. Readers
  only need the per-slot seqlock when they are *lapped*: a reader preempted for the time of three further publications finds the
  writer has come back around to its slot. Without the per-slot counter this would be silent corruption that depends on
  scheduling luck; with it, the reader detects it and retries. No timing assumption is needed for correctness.
* **A batch sees one consistent snapshot.** All tickets in a `tire_lb_get_batch` come from one slot, so the batch cannot mix
  scores from different instants.
* **A crash mid-publication is harmless.** `publish_count` is bumped last, so readers keep using the last completed slot.
* **Cost.** A publication copies `2 KB + 6 bytes x eligible` plus the header. Rate is bounded by `min_publish_ns`, and publication
  only happens when something changed.

### 7.3 What "up to date" means
The backend does not push; frontends pull the newest snapshot on every call, at the cost of two loads and a compare. A
frontend that never calls simply never observes anything. The header carries `publish_ns` so a consumer can compute the
snapshot's age; the current LB strategies do not yet act on it (section 10).

---

## 8. Timing: where staleness comes from

For a metric change at a node, the information a ticket is based on has age

$$A \;\lesssim\; \underbrace{P_{\text{exp}}}_{\text{exporter period / window}} + \underbrace{T_{\text{net}}}_{\text{network}}
+ \underbrace{T_{\text{pickup}}}_{\text{spin: loop time; sleep: up to } \texttt{sleep\_ns}}
+ \underbrace{T_{\text{score}}}_{\text{tile snapshot + SIMD}} + \underbrace{T_{\text{coalesce}}}_{\le \texttt{min\_publish\_ns}}$$

The exporter term $P_{\text{exp}}$ dominates by orders of magnitude with realistic exporters (tens of milliseconds), so the
simulation's *telemetry-period sweep* is the benchmark that matters most for decision quality. The backend terms are what the
`bench-latency` and `bench-ingest` benchmarks measure and are designed to keep negligible.

Other time constants:

| quantity | default | effect |
|---|---|---|
| epoch (`baseline_period_ms`) | 50 ms | cadence of liveness checks, baseline refresh, full sweep |
| fleet EWMA time constant | about 975 ms (alpha 0.05 per epoch) | how fast the norm follows the fleet |
| spike memory (`trend_tau_ms`) | 500 ms | penalty half-life about 173 ms |
| failure detection | at most `node_timeout_ms + baseline_period_ms` (1.05 s) | time until a silent node is ineligible |
| settle window | 100 ms | delay before first scoring / after a schema change |

---

## 9. Invariants and failure behaviour

| Situation | Behaviour |
|---|---|
| Two NIC queues hit the same node | one sample wins, the other is dropped; no torn data |
| Packet storm | per-packet work is bounded; each tile is re-scored at most once per scorer pass; publication is rate-limited |
| Node crashes or goes silent | leaves after the timeout, score 0, excluded from baselines |
| Node sends NaN / out-of-range | circuit breaker: score 0, excluded from baselines, never poisons them |
| Node flaps | rejoin seeds its trend fresh: no spike penalty from stale history |
| Whole fleet dead | `eligible_count == 0`: tickets carry `NO_NODE` and `DEGRADED` |
| Scorer thread stalls | readers keep using the last completed snapshot (consistent but aging; see section 10) |
| Control plane publishes concurrently | one wins, the other gets `TIRE_ERR_BUSY` and retries |
| Reader preempted across several publishes | per-slot seqlock detects it; the batch is recomputed |
| Late packet after a schema change | dropped by XDP (or by `tire_ingest` with `TIRE_ERR_STALE_SCHEMA`) |

Invariants relied on by the SIMD kernels: breaker bounds are finite, so *valid implies every metric is finite*; `z` is clipped,
so every penalty is bounded; a valid node's score is at least `epsilon`, so `score == 0` is exactly "ineligible".

---

## 10. Limitations and open work

* **No staleness guard on the read side.** If the scorer stalls, frontends silently keep routing on an old snapshot. A
  `max_age` check against `publish_ns` (falling back to a degraded mode) is the obvious next step.
* **XDP was compile-checked, not executed, in development.** Its behaviour should be validated under a real NIC and verifier
  before any throughput claim. Generic (skb) mode on loopback behaves differently from native driver mode, which is the
  mode the performance argument assumes.
* **Single scorer thread, fixed capacity.** `NODES_CAP` is a compile-time constant (512; 1024 fits the single dirty word).
  Beyond that, scoring would need sharding by tile range.
* **Telemetry is trusted.** There is no sender authentication, replay protection or rate limiting per sender.
* **IPv4/UDP only**, no VLAN or IPv6 parsing in the XDP program.
* **Up to 16 metrics** per node per packet (one cache line).
* **Drops under contention are silent** to the sender (they are counted for external ingest only).

---

## 11. Which test covers what

| Property | Test |
|---|---|
| SIMD kernels equal the scalar reference (NaN, Inf, out-of-range inputs) on AVX-512, AVX2, NEON, scalar | `test_score` |
| Engine output equals an independent double-precision implementation of `SCORING.md` (steady state, spike transient, decay) | `test_oracle` |
| Cold start, breaker, NaN, liveness timeout and rejoin, policy change, schema change with stale-packet rejection, zero-variance fleet | `test_e2e` |
| Publisher consumers: eligibility, proportionality, stickiness, minimal disruption, empty fleet | `test_lb` |
| Public API contract: validation, ABI checks, lifecycle, every strategy end to end | `test_api` |
| Ingest protocol cost and torn-read behaviour (needs real cores) | `bench_ingest` |
| Telemetry-to-score latency, spin vs sleep (needs real cores) | `bench_latency` |
