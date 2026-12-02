#!/usr/bin/env python3
"""Deterministic fast PostgreSQL seeder streaming incompressible rows via COPY FROM STDIN."""

import argparse
import json
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from seed_common import (  # noqa: E402
    SCENARIO_TABLES,
    build_pool,
    iter_rows,
    now_iso,
    sample_proc_pss_mb,
    total_target_rows,
)


def run_psql(args, sql: str) -> str:
    env = os.environ.copy()
    env["PGPASSWORD"] = args.password
    res = subprocess.run(
        [
            "psql",
            "-h",
            args.host,
            "-p",
            str(args.port),
            "-U",
            args.user,
            "-d",
            args.db,
            "-v",
            "ON_ERROR_STOP=1",
            "-t",
            "-A",
            "-c",
            sql,
        ],
        env=env,
        capture_output=True,
        text=True,
        check=True,
    )
    return res.stdout.strip()


def copy_table(args, table_name: str, cols: tuple, scenario: str, pool: str, row_count: int) -> None:
    env = os.environ.copy()
    env["PGPASSWORD"] = args.password
    col_list = ", ".join(cols)
    copy_sql = f"\\copy {table_name} ({col_list}) FROM STDIN WITH (FORMAT text)"
    proc = subprocess.Popen(
        [
            "psql",
            "-h",
            args.host,
            "-p",
            str(args.port),
            "-U",
            args.user,
            "-d",
            args.db,
            "-v",
            "ON_ERROR_STOP=1",
            "-c",
            copy_sql,
        ],
        env=env,
        stdin=subprocess.PIPE,
        stderr=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        bufsize=1024 * 1024,
    )
    assert proc.stdin is not None
    lines = []
    batch_bytes = 0
    for row in iter_rows(scenario, table_name, pool, 1, row_count):
        line = "\t".join(str(x) for x in row) + "\n"
        lines.append(line)
        batch_bytes += len(line)
        if batch_bytes >= 512 * 1024:
            proc.stdin.write("".join(lines).encode("utf-8"))
            lines.clear()
            batch_bytes = 0
    if lines:
        proc.stdin.write("".join(lines).encode("utf-8"))
    proc.stdin.close()
    stderr = proc.stderr.read().decode("utf-8", errors="replace") if proc.stderr else ""
    rc = proc.wait()
    if rc != 0:
        raise RuntimeError(f"COPY {table_name} failed (rc={rc}): {stderr.strip()}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--scenario", required=True, choices=list(SCENARIO_TABLES.keys()))
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=5432)
    ap.add_argument("--user", default="bench")
    ap.add_argument("--password", default="bench")
    ap.add_argument("--db", default="bench")
    ap.add_argument("--metrics-out", default="/tmp/seed_metrics.json")
    args = ap.parse_args()

    t0 = time.monotonic()
    pool = build_pool()
    target = total_target_rows(args.scenario)
    rows_ingested = 0
    table_counts = {}
    peak_pss = 0.0

    for _, table_name, row_count, cols, is_serial in SCENARIO_TABLES[args.scenario]:
        t_tbl = time.monotonic()
        copy_table(args, table_name, cols, args.scenario, pool, row_count)
        if is_serial:
            run_psql(
                args,
                f"SELECT setval(pg_get_serial_sequence('{table_name}', 'id'), COALESCE(MAX(id), 1), true) FROM {table_name};",
            )
        rows_ingested += row_count
        table_counts[table_name] = row_count
        pss = sample_proc_pss_mb(("postgres",))
        if pss > peak_pss:
            peak_pss = pss
        print(
            f"[seed-pgsql] {args.scenario}.{table_name}: {row_count} rows in {time.monotonic() - t_tbl:.2f}s (pg_pss={pss:.1f} MiB)",
            flush=True,
        )

    run_psql(args, "ANALYZE;")
    run_psql(args, "CHECKPOINT;")
    db_bytes = int(run_psql(args, f"SELECT pg_database_size('{args.db}');"))
    pss = sample_proc_pss_mb(("postgres",))
    if pss > peak_pss:
        peak_pss = pss

    metrics = {
        "engine": "pgsql",
        "scenario": args.scenario,
        "status": "completed",
        "rows_ingested": rows_ingested,
        "target_rows": target,
        "pct_ingested": round(100.0 * rows_ingested / target, 2),
        "db_bytes": db_bytes,
        "db_gib": round(db_bytes / (1024**3), 3),
        "peak_pss_mb": peak_pss,
        "duration_sec": round(time.monotonic() - t0, 2),
        "table_counts": table_counts,
        "timestamp": now_iso(),
    }
    with open(args.metrics_out, "w", encoding="utf-8") as f:
        json.dump(metrics, f, indent=2)
    print(f"[seed-pgsql] Done: {rows_ingested} rows, db_bytes={db_bytes} ({metrics['db_gib']} GiB), {metrics['duration_sec']}s", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
