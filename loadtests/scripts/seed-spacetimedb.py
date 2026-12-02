#!/usr/bin/env python3
"""Deterministic SpacetimeDB seeder calling server-side seed_chunk & detecting memory/OOM ceilings."""

import argparse
import json
import os
import sys
import time
import urllib.error
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from seed_common import (  # noqa: E402
    SCENARIO_TABLES,
    dir_size_bytes,
    is_capacity_error_msg,
    now_iso,
    sample_proc_pss_mb,
    total_target_rows,
)

WIDE_TABLES = {"accounts", "skus", "audit_events", "listings", "messages"}


def write_metrics(path: str, payload: dict) -> None:
    with open(path, "w", encoding="utf-8") as f:
        json.dump(payload, f, indent=2)


def call_seed_chunk(opener, base_url: str, token: str, table_id: int, start_id: int, count: int) -> None:
    body = json.dumps([table_id, start_id, count]).encode("utf-8")
    req = urllib.request.Request(
        f"{base_url}/call/seed_chunk",
        data=body,
        headers={
            "Content-Type": "application/json",
            "Authorization": f"Bearer {token}",
        },
        method="POST",
    )
    with opener.open(req, timeout=180) as resp:
        if resp.status >= 400:
            raise RuntimeError(f"HTTP {resp.status}: {resp.read().decode('utf-8', errors='replace')}")
        _ = resp.read()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--scenario", required=True, choices=list(SCENARIO_TABLES.keys()))
    ap.add_argument("--url", required=True, help="e.g. http://127.0.0.1:3000/v1/database/bench")
    ap.add_argument("--token-file", required=True)
    ap.add_argument("--data-dir", default="/var/lib/stdb-data")
    ap.add_argument("--metrics-out", default="/tmp/seed_metrics.json")
    args = ap.parse_args()

    with open(args.token_file, "r", encoding="utf-8") as f:
        token = f.read().strip()

    t0 = time.monotonic()
    target = total_target_rows(args.scenario)
    rows_ingested = 0
    last_table = ""
    peak_pss = 0.0
    table_counts = {}
    opener = urllib.request.build_opener()

    try:
        for table_id, table_name, row_count, _, _ in SCENARIO_TABLES[args.scenario]:
            last_table = table_name
            t_tbl = time.monotonic()
            chunk_size = 1000 if table_name in WIDE_TABLES else 2500
            table_rows = 0
            start = 1
            chunk_idx = 0
            while start <= row_count:
                cnt = min(chunk_size, row_count - start + 1)
                call_seed_chunk(opener, args.url.rstrip("/"), token, table_id, start, cnt)
                rows_ingested += cnt
                table_rows += cnt
                table_counts[table_name] = table_rows
                start += cnt
                chunk_idx += 1
                if chunk_idx % 20 == 0:
                    pss = sample_proc_pss_mb(("spacetimedb", "spacetime"))
                    if pss > peak_pss:
                        peak_pss = pss

            pss = sample_proc_pss_mb(("spacetimedb", "spacetime"))
            if pss > peak_pss:
                peak_pss = pss
            print(
                f"[seed-spacetimedb] {args.scenario}.{table_name}: {table_rows} rows in {time.monotonic() - t_tbl:.2f}s (pss={pss:.1f} MiB)",
                flush=True,
            )

        disk_bytes = dir_size_bytes(args.data_dir)
        pss = sample_proc_pss_mb(("spacetimedb", "spacetime"))
        if pss > peak_pss:
            peak_pss = pss
        metrics = {
            "engine": "spacetimedb",
            "scenario": args.scenario,
            "status": "completed",
            "rows_ingested": rows_ingested,
            "target_rows": target,
            "pct_ingested": round(100.0 * rows_ingested / target, 2),
            "db_bytes": max(disk_bytes, int(peak_pss * 1024 * 1024)),
            "disk_bytes": disk_bytes,
            "peak_pss_mb": peak_pss,
            "duration_sec": round(time.monotonic() - t0, 2),
            "table_counts": table_counts,
            "timestamp": now_iso(),
        }
        write_metrics(args.metrics_out, metrics)
        print(f"[seed-spacetimedb] Done: {rows_ingested} rows, peak_pss={peak_pss:.1f} MiB, disk={disk_bytes}B", flush=True)
        return 0

    except urllib.error.HTTPError as exc:
        body = exc.read().decode("utf-8", errors="replace") if exc.fp else str(exc)
        msg = f"HTTP {exc.code}: {body}"
        pss = sample_proc_pss_mb(("spacetimedb", "spacetime"))
        if pss > peak_pss:
            peak_pss = pss
        is_budget = "budget" in msg.lower() or "memory" in msg.lower() or is_capacity_error_msg(msg)
        status = "memory_budget_exceeded" if "budget" in msg.lower() else ("oom_during_seed" if is_budget else "seed_error")
        metrics = {
            "engine": "spacetimedb",
            "scenario": args.scenario,
            "status": status,
            "rows_ingested": rows_ingested,
            "target_rows": target,
            "pct_ingested": round(100.0 * rows_ingested / target, 2),
            "last_table": last_table,
            "peak_pss_mb": peak_pss,
            "disk_bytes": dir_size_bytes(args.data_dir),
            "duration_sec": round(time.monotonic() - t0, 2),
            "table_counts": table_counts,
            "error_message": msg[:500],
            "timestamp": now_iso(),
        }
        write_metrics(args.metrics_out, metrics)
        print(f"[seed-spacetimedb] Stopped ({status}) at {rows_ingested}/{target} rows: {msg}", file=sys.stderr, flush=True)
        return 42 if is_budget else 1

    except (urllib.error.URLError, OSError, EOFError, RuntimeError) as exc:
        msg = str(exc)
        pss = sample_proc_pss_mb(("spacetimedb", "spacetime"))
        if pss > peak_pss:
            peak_pss = pss
        status = "oom_during_seed"
        metrics = {
            "engine": "spacetimedb",
            "scenario": args.scenario,
            "status": status,
            "rows_ingested": rows_ingested,
            "target_rows": target,
            "pct_ingested": round(100.0 * rows_ingested / target, 2),
            "last_table": last_table,
            "peak_pss_mb": peak_pss,
            "disk_bytes": dir_size_bytes(args.data_dir),
            "duration_sec": round(time.monotonic() - t0, 2),
            "table_counts": table_counts,
            "error_message": msg[:500],
            "timestamp": now_iso(),
        }
        write_metrics(args.metrics_out, metrics)
        print(f"[seed-spacetimedb] Stopped ({status}) at {rows_ingested}/{target} rows: {msg}", file=sys.stderr, flush=True)
        return 42


if __name__ == "__main__":
    raise SystemExit(main())
