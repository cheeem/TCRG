# VeloMatrix

Kernel-bypassed lookaside routing engine: XDP ingest -> SIMD scoring -> lock-free publication -> routing tickets.

    src/shared.h        kernel/user ABI (wire packet with schema generation, ingress matrix)
    src/xdp.c           XDP program (CAS seqlock, schema-generation filter)
    src/config.h        immutable config snapshots (4-slot ring), policy_gen / schema_gen
    src/score.h         compile-time SIMD scorers (AVX-512, AVX2+FMA, NEON, scalar) + scalar oracle
    src/engine.[ch]     scorer thread, baselines, liveness, score publisher (the ring of node scores)
    src/strategy.h      compile-time strategy selection (-DVM_STRATEGY=VM_STRAT_...)
    src/router_algos.h  every routing algorithm, exposed (tests/benchmarks)      src/router.c  implementations
    src/router.h        what TCP/QUIC/UDP workers include: direct call to the selected strategy
    tests/correctness/  score kernels vs oracle, engine scenarios, double-precision oracle, router properties
    tests/bench/        ingest protocol, latency, router ns/ticket, simulated-cluster quality
    tests/sim/          cluster + telemetry simulator; tools/ telemetry_sender, lint
    docs/SCORING.md     the math

`make help` lists targets. Common: `make test`, `make test-neon`, `make bench-router`, `make bench-quality QUICK=1 CSV=out.csv`,
`make strategies`, `make STRAT=wrdv`, `make format`, `make lint`.
