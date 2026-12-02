#!/usr/bin/env python3
"""Deterministic fast WhiskDB seeder with <= 480 KiB SQL batches & clean exit-42 OOM reporting."""

import argparse
import json
import os
import sys
import time

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, SCRIPT_DIR)
REPO_CLIENT_DIR = os.path.abspath(os.path.join(SCRIPT_DIR, "..", "..", "clients", "python"))
if os.path.isdir(REPO_CLIENT_DIR):
    sys.path.insert(0, REPO_CLIENT_DIR)

from seed_common import (  # noqa: E402
    SCENARIO_TABLES,
    build_pool,
    dir_size_bytes,
    is_capacity_error_msg,
    iter_rows,
    now_iso,
    sample_proc_pss_mb,
    total_target_rows,
)
from whiskdb_client import WhiskClient, WhiskError  # noqa: E402

MAX_SQL_BYTES = 480 * 1024  # Strictly under WhiskDB's 1 MiB SQLITE_LIMIT_SQL_LENGTH
MAX_BATCH_ROWS = 1000


def fmt_val(v) -> str:
    if isinstance(v, int):
        return str(v)
    s = str(v).replace("'", "''")
    return f"'{s}'"


def write_metrics(path: str, payload: dict) -> None:
    with open(path, "w", encoding="utf-8") as f:
        json.dump(payload, f, indent=2)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--scenario", required=True, choices=list(SCENARIO_TABLES.keys()))
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--wasm-path", required=True)
    ap.add_argument("--data-dir", default="/var/lib/whiskdb-data")
    ap.add_argument("--metrics-out", default="/tmp/seed_metrics.json")
    args = ap.parse_args()

    t0 = time.monotonic()
    pool = build_pool()
    target = total_target_rows(args.scenario)
    rows_ingested = 0
    last_table = ""
    peak_pss = 0.0
    table_counts = {}

    with open(args.wasm_path, "rb") as f:
        wasm_bytes = f.read()

    client = WhiskClient(args.host, args.port, timeout=120.0)
    client.publish(args.scenario, wasm_bytes)

    batch_num = 0
    try:
        for _, table_name, row_count, cols, _ in SCENARIO_TABLES[args.scenario]:
            last_table = table_name
            t_tbl = time.monotonic()
            col_list = ", ".join(cols)
            prefix = f"INSERT INTO {table_name} ({col_list}) VALUES "
            prefix_bytes = len(prefix.encode("utf-8"))

            tuples = []
            cur_bytes = prefix_bytes + 1
            table_rows = 0

            for row in iter_rows(args.scenario, table_name, pool, 1, row_count):
                tup = "(" + ",".join(fmt_val(v) for v in row) + ")"
                tup_bytes = len(tup.encode("utf-8")) + (1 if tuples else 0)
                if tuples and (cur_bytes + tup_bytes > MAX_SQL_BYTES or len(tuples) >= MAX_BATCH_ROWS):
                    sql = f"{prefix}{','.join(tuples)};"
                    client.query(sql)
                    rows_ingested += len(tuples)
                    table_rows += len(tuples)
                    table_counts[table_name] = table_rows
                    tuples.clear()
                    cur_bytes = prefix_bytes + 1
                    batch_num += 1
                    if batch_num % 40 == 0:
                        pss = sample_proc_pss_mb(("whiskdb",))
                        if pss > peak_pss:
                            peak_pss = pss

                tuples.append(tup)
                cur_bytes += tup_bytes

            if tuples:
                sql = f"{prefix}{','.join(tuples)};"
                client.query(sql)
                rows_ingested += len(tuples)
                table_rows += len(tuples)
                table_counts[table_name] = table_rows
                tuples.clear()

            pss = sample_proc_pss_mb(("whiskdb",))
            if pss > peak_pss:
                peak_pss = pss
            print(
                f"[seed-whiskdb] {args.scenario}.{table_name}: {table_rows} rows in {time.monotonic() - t_tbl:.2f}s (pss={pss:.1f} MiB)",
                flush=True,
            )

        disk_bytes = dir_size_bytes(args.data_dir)
        # In-memory SQLite stores table+index+row overhead ~1.05x logical payload size;
        # record both peak PSS (RAM footprint) and disk WAL/snapshot footprint.
        logical_bytes = max(int(peak_pss * 1024 * 1024), disk_bytes)
        metrics = {
            "engine": "whiskdb",
            "scenario": args.scenario,
            "status": "completed",
            "rows_ingested": rows_ingested,
            "target_rows": target,
            "pct_ingested": round(100.0 * rows_ingested / target, 2),
            "db_bytes": logical_bytes,
            "disk_bytes": disk_bytes,
            "peak_pss_mb": peak_pss,
            "duration_sec": round(time.monotonic() - t0, 2),
            "table_counts": table_counts,
            "timestamp": now_iso(),
        }
        write_metrics(args.metrics_out, metrics)
        print(f"[seed-whiskdb] Done: {rows_ingested} rows, peak_pss={peak_pss:.1f} MiB, {metrics['duration_sec']}s", flush=True)
        return 0

    except (WhiskError, OSError, EOFError, RuntimeError) as exc:
        msg = str(exc)
        pss = sample_proc_pss_mb(("whiskdb",))
        if pss > peak_pss:
            peak_pss = pss
        is_cap = is_capacity_error_msg(msg) or isinstance(exc, (OSError, EOFError))
        status = "oom_during_seed" if is_cap else "seed_error"
        metrics = {
            "engine": "whiskdb",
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
        print(f"[seed-whiskdb] Stopped ({status}) at {rows_ingested}/{target} rows ({metrics['pct_ingested']}%): {msg}", file=sys.stderr, flush=True)
        return 42 if is_cap else 1


if __name__ == "__main__":
    raise SystemExit(main())
