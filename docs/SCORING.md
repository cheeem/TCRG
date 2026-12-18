# TIRE scoring model (Telemetry-Informed Routing Engine)

Every symbol below maps to a field in `src/config.h` (`tire_cfg`) or to engine state in `src/scorer.h`
(`tire_scorer`). The implementation is `tire_score_tile` in `src/score.h` (SIMD) with a scalar oracle
`tire_score_tile_ref`; `tests/correctness/test_oracle.c` checks the engine against an independent
double-precision implementation of exactly this document (max relative error about 1e-7).

## 1. Notation

| Symbol | Meaning | Code |
|---|---|---|
| $i$ | node, $i \in \mathcal{A}$ (active set) | `active[]` |
| $m$ | metric slot, $m = 1..M$ | `cfg.metrics_len` |
| $x_{i,m}$ | latest telemetry value | `matrix` / `cur` |
| $w_m$ | preference weight; $w_m<0$ means *lower is better* | `cfg.weight` |
| $b_m = -\operatorname{sgn}(w_m)$ | direction of "bad" ($+1$: high is bad) | `cfg.bad_dir` |
| $[\ell_m, u_m]$ | circuit-breaker bounds (finite) | `cfg.min`, `cfg.max` |
| $\mu_m, s_m^2$ | fleet mean / variance (EWMA) | `scorer.mean`, `scorer.variance` |
| $\sigma_m$ | variance after floors; $\sigma_m^{-1}$ is cached | `scorer.inv_std` |
| $\tau_{i,m}$ | node's own smoothed history ("trend") | `scorer.trend` |
| $Z$ | z-score clip | `cfg.z_clip` |
| $\lambda, \gamma$ | outlier / spike penalty weights | `cfg.lambda_outlier`, `cfg.gamma_spike` |
| $B_0$ | base score | `cfg.base_score` |
| $\varepsilon$ | floor for valid nodes ($10^{-3}$) | `TIRE_SCORE_EPS` |

## 2. Eligibility (circuit breaker)

$$V_i \;=\; \mathbb{1}[i\in\mathcal{A}]\;\prod_{m=1}^{M}\mathbb{1}\big[\ell_m \le x_{i,m} \le u_m\big]$$

A node is eligible if and only if $V_i = 1$. Three consequences:

* NaN fails every ordered comparison, so a NaN sample makes the node ineligible.
* `tire_cfg_finalize` forces $\ell_m,u_m$ to be finite, hence $V_i=1 \Rightarrow$ every $x_{i,m}$ is finite.
  This invariant is what lets the rest of the math run branch-free with no NaN checks.
* Ineligible nodes are excluded from the fleet statistics below, so a broken exporter cannot poison the baseline.

$\mathcal{A}$ itself is maintained by liveness: XDP sets a per-node "alive" bit on every packet; every
`baseline_period_ms` (50 ms) the scorer clears the bits, and a node silent for `node_timeout_ms` leaves $\mathcal{A}$.

## 3. Fleet baseline

Every period $P$ = `baseline_period_ms` the engine computes, over the valid nodes $\mathcal{V}=\{i : V_i=1\}$,
$n=|\mathcal{V}|$, using each node's trend $\tau_{i,m}$ (not the raw sample, so one-sample spikes do not move the fleet norm):

$$\hat\mu_m = \frac1n\sum_{i\in\mathcal V}\tau_{i,m},\qquad
\hat\sigma_m^2=\frac1n\sum_{i\in\mathcal V}(\tau_{i,m}-\hat\mu_m)^2 \quad\text{(two-pass)}$$

$$\mu_m \leftarrow (1-\alpha)\mu_m+\alpha\hat\mu_m,\qquad
s_m^2 \leftarrow (1-\alpha)s_m^2+\alpha\hat\sigma_m^2,\qquad \alpha=\texttt{fleet\_alpha}$$

(variance is only updated when $n\ge2$; at cold start $\mu_m,s_m^2$ are set directly to $\hat\mu_m,\hat\sigma_m^2$).
The EWMA time constant is $-P/\ln(1-\alpha)\approx 975$ ms for the defaults.

**Floors.** The standard deviation actually used is

$$\sigma_m=\max\!\big(s_m,\;\sigma^{\text{abs}}_m,\;\rho\,|\mu_m|\big),\qquad \rho=\texttt{std\_floor\_rel},\ \sigma^{\text{abs}}_m=\texttt{std\_floor\_abs[m]}$$

This is the fix for the original $\sigma^{-1}=1/\sqrt{s^2+10^{-6}}$: on a fleet where a metric is (nearly) constant the old
form gives $\sigma^{-1}\approx 10^3$ and a 10% drift becomes $z=50$. With the floor, "one standard deviation" can never be smaller
than $\rho$ times the typical value.

**Why two-pass.** $E[x^2]-E[x]^2$ in float32 cancels catastrophically when $|\mu|\gg\sigma$ (e.g. memory in bytes).

## 4. Standardisation

$$z_{i,m}=\operatorname{clip}\!\Big(\frac{x_{i,m}-\mu_m}{\sigma_m},\,-Z,\,Z\Big)$$

*How many fleet standard deviations is this node from the fleet norm on this metric.* This removes units and magnitude
(milliseconds vs. fractions vs. bytes) so weights are comparable. The clip ($Z=6$) bounds the influence of any single metric,
which also bounds both quadratic penalties.

## 5. Linear preference term

$$L_i=\sum_{m=1}^{M} w_m\,z_{i,m}$$

With $w_m=-1$ (lower is better), a node 2 sigma *below* the fleet on latency gains $+2$; 2 sigma above loses 2.
$|w_m|$ expresses how much metric $m$ matters relative to the others; $w_m=0$ disables a metric for scoring (its breaker still applies).

## 6. One-sided outlier penalty

$$O_i=\sum_m \big(\max(0,\; b_m z_{i,m})\big)^2,\qquad P^{\text{out}}_i=\lambda\,O_i$$

Only the **bad side** is penalised. The original $\lambda\sum_m z^2$ penalised *better-than-fleet* nodes as much as worse ones:
with $\lambda=0.15$, $w=-1$ the net contribution of a node at $z=-10$ was $+10-15=-5$, so the best node in the fleet ranked below
an average one. The one-sided form is monotone: for $w_m<0$ the metric's contribution is $-z-\lambda z^2$ for $z>0$ (superlinear
punishment of overload) and $-z$ for $z\le0$ (plain reward).

## 7. Spike penalty (temporal term)

Each node keeps a per-metric trend $\tau_{i,m}$, an exponential moving average of **its own** value with time constant $T$ = `trend_tau_ms`.
When a tile is scored after $\Delta t$ since its previous scoring:

$$\beta=1-e^{-\Delta t/T},\qquad
d_{i,m}=\min\!\Big(Z,\;\max\big(0,\;b_m\,\frac{x_{i,m}-\tau_{i,m}}{\sigma_m}\big)\Big),\qquad
\tau_{i,m}\leftarrow\tau_{i,m}+\beta\,(x_{i,m}-\tau_{i,m})$$

$$P^{\text{vel}}_i=\gamma\sum_m d_{i,m}^2$$

$d$ is computed against the trend *before* the update, so a jump is penalised in full the first time it is scored.
Properties (and why this replaced $x-x_{\text{prev}}$):

* **Memory.** After a step of size $\Delta$ (in sigma units) the deviation decays as $\Delta e^{-t/T}$, so the penalty decays as
  $\gamma\Delta^2 e^{-2t/T}$ (half-life $T\ln2/2\approx173$ ms for $T=500$ ms). The original forgave a spike after one scoring tick.
* **Sampling-rate independence.** $\prod_k(1-\beta_k)=\exp(-\sum_k\Delta t_k/T)$ depends only on elapsed time, not on how many
  packets or scoring passes happened. The original penalty scaled with the scoring cadence.
* **Only bad direction.** Improvements are never penalised.
* **Freshness.** A node that has just joined, or was invalid on the previous pass (`prev_ok` bit clear), gets $\tau:=x$ and
  $d=0$: no phantom spike from stale or NaN history.

## 8. Final score

$$\boxed{\;S_i=V_i\cdot\max\!\big(\varepsilon,\;B_0+L_i-\lambda O_i-\gamma\textstyle\sum_m d_{i,m}^2\big)\;}$$

* $S_i=0 \iff V_i=0$ (dead / broken). Valid-but-poor nodes score in $[\varepsilon,\ldots)$, so P2C can still rank them and "no eligible node"
  is distinguishable from "all nodes poor".
* **Ranking vs. weighting.** Rank-based strategies (P2C, greedy) are invariant to $B_0$. Proportional strategies (WRR, weighted random,
  rendezvous) use $S_i$ as a weight and *do* depend on $B_0$ and on the spread of $L_i$; see section 11.
* **Choosing $B_0$.** The worst case without the floor is $B_0 - Z\sum|w_m| - (\lambda+\gamma)Z^2M$. With the defaults and $M=6$, $\sum|w|=5.25$ this is
  $100-31.5-32.4-54=-17.9$, so a node that is simultaneously extreme on every metric hits the floor $\varepsilon$; a typical node sits near $B_0$.
* **Sticky margin.** `sticky_margin` is additive in score points (the old ratio $1.05$ meant $0.05B_0=5$ points *only* because $B_0=100$).

## 9. Worked example

Fleet: latency $\mu=10$ ms, $\sigma=2$; cpu $\mu=0.5$, $\sigma=0.1$. Weights $w=(-1,-0.5)$, so $b=(+1,+1)$. $\lambda=0.15,\ \gamma=0.25,\ B_0=100$.

*Node at (14 ms, 0.45), trend equal to its value.* $z=(2,-0.5)$. $L=-1\cdot2-0.5\cdot(-0.5)=-1.75$.
$O=\max(0,2)^2+\max(0,-0.5)^2=4$, so $\lambda O=0.6$. $d=0$. $S=100-1.75-0.6=\mathbf{97.65}$.

*Latency jumps to 20 ms (trend still 14).* $z=(5,-0.5)$, $L=-5+0.25=-4.75$, $O=25\Rightarrow3.75$, spike $d_1=(20-14)/2=3\Rightarrow\gamma d^2=2.25$.
$S=100-4.75-3.75-2.25=\mathbf{89.25}$. As the trend catches up, the $2.25$ fades with half-life about 173 ms while the persistent $-4.75-3.75$ remains.

## 10. Where each piece lives, and when it recomputes

| Event | Trigger | Effect |
|---|---|---|
| packet for node $i$ | XDP sets tile dirty bit | only that tile is rescored (16 nodes) |
| 50 ms epoch | timer | liveness, baseline update, **all active tiles rescored** (every $z$ changed) |
| `policy_gen` bump | weights, bounds, $\lambda,\gamma,B_0,Z,T,\alpha$, floors | full sweep; trends and baselines preserved |
| `schema_gen` bump | metric slots remapped | XDP rejects old-generation packets, membership cleared, settle window, cold start (trends re-seeded, baselines re-initialised, two sweeps) |

## 11. Known limitations (worth stating in the paper)

1. **Diagonal covariance.** Metrics are treated as independent; correlated metrics (queue depth and latency) double-count.
2. **Fleet-relative, not capacity-relative.** $z$ measures deviation from the fleet norm, so on a heterogeneous fleet a large node's low latency
   is "good" but its utilisation is not normalised by capacity.
3. **Non-robust baseline.** Mean/variance are not median/MAD; many simultaneous degraded nodes move the norm.
4. **Score is not calibrated as a weight.** In the simulated 1/2/4x fleet the published score range was about 46-103 (ratio 2.2) against a true
   capacity ratio of 4, and shrinks under greedy routing. Proportional strategies are therefore handicapped relative to rank-based ones; a
   monotone transform (e.g. $w_i\propto e^{(S_i-S_{\max})/\Theta}$) is the natural next experiment.
5. **Telemetry staleness** bounds how well any score-based policy can do (see the `stale-telemetry` scenario).
