# WhiskDB vs PostgreSQL 17 vs SpacetimeDB 2.16.3 — Fair v2 Load & Profiling Suite

Automated, reproducible Grafana **k6** load testing and deep **perf** / off-CPU profiling suite on ephemeral KVM/libvirt VMs backed by SSD storage (`/whisk-k6` on `debian`, `ROTA=0`) with **strictly zero swap (`SwapTotal = 0`)**.

## Key Fairness Fixes Over v1
1. **SpacetimeDB Persistent WebSocket (`v2.bsatn.spacetimedb`)**: Eliminates the ~48% per-request P-256 JWT crypto bottleneck caused by stateless HTTP calls. Authenticates once at handshake via `xk6-spacetimedb`.
2. **Semantic & Return-Payload Parity**: Writes use `#[reducer]` / `CallWhisk` / atomic SQL tx; reads use `#[procedure]` (`ctx.with_tx`) or `OneOffQuery` / `SELECT` returning identical structured fields (zero write-locked empty read reducers, identical `LIMIT` & `ORDER BY`).
3. **Two PostgreSQL Modes**: Compares both `pgsql_2tier` (`pgxpool` HTTP microservice) and `pgsql_plpgsql` (1-RTT in-DB PL/pgSQL functions) to separate network RTT vs MVCC/WAL overhead.
4. **Real SSD WAL & Zero Swap**: Enforces `findmnt != tmpfs` on all DB directories (`/var/lib/...`) and `swapoff -a` (`SwapTotal == 0 kB`).
5. **True `Dataset > RAM` Incompressible Data**: Deterministic xorshift64 + base62 JSON payloads (~3.55–3.85 GiB per scenario) immune to TOAST/LZ4 compression.
6. **Accurate Memory Accounting (`db_pss_mb`)**: Sums Proportional Set Size (`Pss:` in `/proc/<pid>/smaps_rollup`) instead of double-counting PostgreSQL `shared_buffers` RSS across workers.
7. **Clean Isolation & Steady-State Measurement**: Re-seeds and drops OS page cache between scenarios; excludes warmup/ramp-down from `op_latency` and `op_count` metrics.
8. **Deep Symbolicated & Off-CPU Profiling**: Builds SQLite amalgamation with `-O3 -g3 -fno-omit-frame-pointer`, samples PIDs directly (`-p`) at `999 Hz` with DWARF call graphs across all 3 scenarios, generates interactive SVG flamegraphs, and captures `sched:sched_switch` off-CPU wait stacks + `perf stat` + `pg_stat_io`.

## Scenarios (~3.55–3.85 GiB Each)
1. **`flash_sale` (PG-slow feature set)**: Flash-sale order matching & risk ledger — 9-step atomic tx, heavy Zipfian ($\theta=1.05$) row-lock/MVCC churn on `skus`, `promo_buckets`, `merchant_wallets`, and 4M-row cold `ledger_entries` archive.
2. **`analytics` (WhiskDB & SpacetimeDB-slow feature set)**: Multi-tenant SaaS analytics & cold archive — 100% uniform random cold access across 1.8M `audit_events` + 2.5M `invoice_lines`, multi-table joins, `GROUP BY` aggregations, composite Top-K scans, and disjoint parallel writes.
3. **`marketplace` (Neutral)**: Real-time collaborative marketplace & live feed — Pareto 70/30 mix of point lookups, `ORDER BY id DESC LIMIT 10` feeds, indexed browsing, 4-step bids, and append-heavy room messages.

## Zero-Swap Tiers
- **Tier 1 (`gt_ram`, `2.5 GiB` RAM, `0 B` swap)**: Dataset > Total VM RAM (`1.45×–1.55×`). Tests PG buffer-pool SSD paging, SpacetimeDB `required_on_disk` paging/budget boundary, and empirically documents WhiskDB's `:memory:` OOM ceiling.
- **Tier 2 (`head_to_head`, `6.0 GiB` RAM, `0 B` swap)**: Identical ~3.6–3.85 GiB datasets enabling full 3-way throughput, latency, resource, and deep profiling comparisons.

## Usage
```bash
# Run full suite (Tier 1 + Tier 2 across all 3 engines & scenarios)
bash loadtests/run-all.sh

# Run deep CPU + off-CPU profiling across all 3 scenarios
bash loadtests/scripts/run-profiling.sh

# Validate, aggregate, parse profiling, and generate presentation.html
python3 loadtests/scripts/validate-results.py --strict loadtests/results
python3 loadtests/scripts/aggregate-results.py loadtests/results
python3 loadtests/scripts/parse-profiling.py loadtests/results/profiling
python3 loadtests/scripts/build-presentation.py loadtests/results
```
