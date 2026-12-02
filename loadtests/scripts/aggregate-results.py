#!/usr/bin/env python3
"""Aggregate Tier 1 capacity, Tier 2 steady-state k6 metrics, 1 Hz resource CSVs, PG stats & profiling."""

import argparse
import csv
import glob
import json
import os
from typing import Any, Dict, List


def load_json(path: str, default=None):
    if not path or not os.path.exists(path):
        return default
    with open(path, "r", encoding="utf-8") as f:
        return json.load(f)


def metric_values(metrics: dict, key: str) -> dict:
    entry = metrics.get(key) or {}
    # k6 summary-export puts stats either directly under entry or under entry["values"] depending on version
    return entry.get("values") if isinstance(entry.get("values"), dict) else entry


def summarize_resource_csv(path: str) -> dict:
    if not os.path.exists(path):
        return {}
    rows: List[dict] = []
    with open(path, "r", encoding="utf-8") as f:
        reader = csv.DictReader(f)
        for row in reader:
            rows.append(row)
    if not rows:
        return {}

    def col_floats(name: str) -> List[float]:
        out = []
        for r in rows:
            try:
                out.append(float(r[name]))
            except (KeyError, ValueError):
                pass
        return out

    def avg(xs: List[float]) -> float:
        return round(sum(xs) / len(xs), 2) if xs else 0.0

    def peak(xs: List[float]) -> float:
        return round(max(xs), 2) if xs else 0.0

    # Skip first few warmup rows? Keep both all-window and steady tail (last 75% of samples)
    steady_rows = rows[max(0, len(rows) // 4):]

    def steady_avg(name: str) -> float:
        xs = []
        for r in steady_rows:
            try:
                xs.append(float(r[name]))
            except (KeyError, ValueError):
                pass
        return round(sum(xs) / len(xs), 2) if xs else 0.0

    return {
        "samples": len(rows),
        "cpu_pct_avg": steady_avg("cpu_pct"),
        "cpu_pct_peak": peak(col_floats("cpu_pct")),
        "iowait_pct_avg": steady_avg("iowait_pct"),
        "db_pss_mb_avg": steady_avg("db_pss_mb"),
        "db_pss_mb_peak": peak(col_floats("db_pss_mb")),
        "db_rss_mb_peak": peak(col_floats("db_rss_mb")),
        "vm_mem_used_mb_peak": peak(col_floats("vm_mem_used_mb")),
        "swap_used_mb_max": peak(col_floats("swap_used_mb")),
        "pgmajfault_s_avg": steady_avg("pgmajfault_s"),
        "pgmajfault_s_peak": peak(col_floats("pgmajfault_s")),
        "disk_read_iops_avg": steady_avg("disk_read_iops"),
        "disk_write_iops_avg": steady_avg("disk_write_iops"),
        "disk_read_mbs_avg": steady_avg("disk_read_mbs"),
        "disk_write_mbs_avg": steady_avg("disk_write_mbs"),
    }


def summarize_pg_stats(path: str) -> dict:
    data = load_json(path)
    if not isinstance(data, dict):
        return {}
    db = data.get("database") or {}
    hits = db.get("blks_hit") or 0
    reads = db.get("blks_read") or 0
    hit_ratio = round(100.0 * hits / (hits + reads), 2) if (hits + reads) > 0 else None
    return {
        "buffer_hit_pct": hit_ratio,
        "blks_hit": hits,
        "blks_read": reads,
        "xact_commit": db.get("xact_commit", 0),
        "xact_rollback": db.get("xact_rollback", 0),
        "deadlocks": db.get("deadlocks", 0),
        "blk_read_time_ms": round(db.get("blk_read_time", 0.0) or 0.0, 2),
        "blk_write_time_ms": round(db.get("blk_write_time", 0.0) or 0.0, 2),
        "stat_io": data.get("stat_io", []),
        "top_statements": (data.get("top_statements") or [])[:5],
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--results-dir", default=os.path.join(os.path.dirname(__file__), "..", "results"))
    args = ap.parse_args()

    res_dir = os.path.abspath(args.results_dir)
    meta = load_json(os.path.join(res_dir, "metadata.json"), {}) or {}
    steady_sec = float(meta.get("steady_sec") or 45.0)

    runs: List[Dict[str, Any]] = []
    for raw_path in sorted(glob.glob(os.path.join(res_dir, "raw", "*.json"))):
        run_id = os.path.basename(raw_path)[:-5]
        parts = run_id.split("__")
        if len(parts) < 5:
            continue
        tier, scenario, engine, durability, conc_str = parts[:5]
        vus = int(conc_str.lstrip("c"))

        raw = load_json(raw_path, {}) or {}
        metrics = raw.get("metrics") or {}

        op_cnt = metric_values(metrics, "op_count").get("count", 0) or 0
        read_cnt = metric_values(metrics, "op_read_count").get("count", 0) or 0
        write_cnt = metric_values(metrics, "op_write_count").get("count", 0) or 0
        lat = metric_values(metrics, "op_latency")
        rlat = metric_values(metrics, "op_read_latency")
        wlat = metric_values(metrics, "op_write_latency")
        errs = metric_values(metrics, "op_errors")
        err_rate = float(errs.get("rate") if "rate" in errs else errs.get("value", 0.0) or 0.0)

        per_op = {}
        for mname in sorted(metrics.keys()):
            if mname.startswith("op_") and mname.endswith("_latency") and mname not in ("op_latency", "op_read_latency", "op_write_latency"):
                op_key = mname[3:-8]
                v = metric_values(metrics, mname)
                per_op[op_key] = {
                    "avg_ms": round(float(v.get("avg", 0.0) or 0.0), 3),
                    "p50_ms": round(float(v.get("med", 0.0) or 0.0), 3),
                    "p95_ms": round(float(v.get("p(95)", 0.0) or 0.0), 3),
                    "p99_ms": round(float(v.get("p(99)", 0.0) or 0.0), 3),
                }

        seed = load_json(os.path.join(res_dir, "logs", "seed", f"{run_id}.json"), {}) or {}
        vm = load_json(os.path.join(res_dir, "logs", "vm", f"{run_id}.json"), {}) or {}
        res_stats = summarize_resource_csv(os.path.join(res_dir, "logs", "resources", f"{run_id}.csv"))
        pg_stats = summarize_pg_stats(os.path.join(res_dir, "logs", "pg_stats", f"{run_id}.json"))

        rec = {
            "run_id": run_id,
            "tier": tier,
            "scenario": scenario,
            "engine": engine,
            "durability": durability,
            "vus": vus,
            "steady_sec": steady_sec,
            "op_count": int(op_cnt),
            "read_count": int(read_cnt),
            "write_count": int(write_cnt),
            "throughput_ops_s": round(op_cnt / steady_sec, 2),
            "read_ops_s": round(read_cnt / steady_sec, 2),
            "write_ops_s": round(write_cnt / steady_sec, 2),
            "op_error_rate": round(err_rate, 6),
            "p50_ms": round(float(lat.get("med", 0.0) or 0.0), 3),
            "p90_ms": round(float(lat.get("p(90)", 0.0) or 0.0), 3),
            "p95_ms": round(float(lat.get("p(95)", 0.0) or 0.0), 3),
            "p99_ms": round(float(lat.get("p(99)", 0.0) or 0.0), 3),
            "p99_9_ms": round(float(lat.get("p(99.9)", 0.0) or 0.0), 3),
            "avg_ms": round(float(lat.get("avg", 0.0) or 0.0), 3),
            "max_ms": round(float(lat.get("max", 0.0) or 0.0), 3),
            "read_p95_ms": round(float(rlat.get("p(95)", 0.0) or 0.0), 3),
            "write_p95_ms": round(float(wlat.get("p(95)", 0.0) or 0.0), 3),
            "per_op": per_op,
            "seed_db_bytes": seed.get("db_bytes", 0),
            "seed_rows_ingested": seed.get("rows_ingested", 0),
            "seed_duration_sec": seed.get("duration_sec", 0),
            "vm_mem_total_mib": vm.get("mem_total_mib", 0),
            "vm_swap_total_kb": vm.get("swap_total_kb", -1),
            "data_fstype": vm.get("data_fstype", "unknown"),
            "resources": res_stats,
            "pg_stats": pg_stats,
        }
        runs.append(rec)

    tier1_capacity = []
    for p in sorted(glob.glob(os.path.join(res_dir, "tier1_capacity", "*.json"))):
        cap = load_json(p)
        if cap:
            tier1_capacity.append(cap)

    profiling = load_json(os.path.join(res_dir, "profiling", "profiling_summary.json"), {}) or {}

    summary = {
        "metadata": meta,
        "run_count": len(runs),
        "runs": runs,
        "tier1_capacity": tier1_capacity,
        "profiling_summary": profiling,
    }
    out_json = os.path.join(res_dir, "summary.json")
    with open(out_json, "w", encoding="utf-8") as f:
        json.dump(summary, f, indent=2)

    out_csv = os.path.join(res_dir, "summary.csv")
    fieldnames = [
        "run_id", "tier", "scenario", "engine", "durability", "vus",
        "op_count", "throughput_ops_s", "op_error_rate",
        "p50_ms", "p95_ms", "p99_ms", "p99_9_ms", "avg_ms",
        "cpu_pct_avg", "iowait_pct_avg", "db_pss_mb_avg", "db_pss_mb_peak",
        "swap_used_mb_max", "pgmajfault_s_avg", "disk_read_iops_avg", "disk_write_iops_avg",
        "disk_read_mbs_avg", "disk_write_mbs_avg", "seed_db_bytes", "pg_buffer_hit_pct",
    ]
    with open(out_csv, "w", encoding="utf-8", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fieldnames)
        w.writeheader()
        for r in runs:
            rs = r["resources"]
            w.writerow({
                "run_id": r["run_id"],
                "tier": r["tier"],
                "scenario": r["scenario"],
                "engine": r["engine"],
                "durability": r["durability"],
                "vus": r["vus"],
                "op_count": r["op_count"],
                "throughput_ops_s": r["throughput_ops_s"],
                "op_error_rate": r["op_error_rate"],
                "p50_ms": r["p50_ms"],
                "p95_ms": r["p95_ms"],
                "p99_ms": r["p99_ms"],
                "p99_9_ms": r["p99_9_ms"],
                "avg_ms": r["avg_ms"],
                "cpu_pct_avg": rs.get("cpu_pct_avg", ""),
                "iowait_pct_avg": rs.get("iowait_pct_avg", ""),
                "db_pss_mb_avg": rs.get("db_pss_mb_avg", ""),
                "db_pss_mb_peak": rs.get("db_pss_mb_peak", ""),
                "swap_used_mb_max": rs.get("swap_used_mb_max", ""),
                "pgmajfault_s_avg": rs.get("pgmajfault_s_avg", ""),
                "disk_read_iops_avg": rs.get("disk_read_iops_avg", ""),
                "disk_write_iops_avg": rs.get("disk_write_iops_avg", ""),
                "disk_read_mbs_avg": rs.get("disk_read_mbs_avg", ""),
                "disk_write_mbs_avg": rs.get("disk_write_mbs_avg", ""),
                "seed_db_bytes": r["seed_db_bytes"],
                "pg_buffer_hit_pct": r["pg_stats"].get("buffer_hit_pct", ""),
            })

    print(f"[aggregate-results] Wrote {len(runs)} runs & {len(tier1_capacity)} tier1 records to {out_json} and {out_csv}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
