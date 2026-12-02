#!/usr/bin/env python3
"""Strict integrity & fairness validator for v2 benchmark & profiling outputs."""

import argparse
import csv
import glob
import json
import os
import sys
from typing import List


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--results-dir", default=os.path.join(os.path.dirname(__file__), "..", "results"))
    ap.add_argument("--strict", action="store_true")
    args = ap.parse_args()

    res_dir = os.path.abspath(args.results_dir)
    failures: List[str] = []
    warnings: List[str] = []

    def check(cond: bool, msg: str, warn_only: bool = False):
        if cond:
            print(f"[PASS] {msg}")
        elif warn_only:
            print(f"[WARN] {msg}")
            warnings.append(msg)
        else:
            print(f"[FAIL] {msg}")
            failures.append(msg)

    meta_path = os.path.join(res_dir, "metadata.json")
    check(os.path.exists(meta_path), "metadata.json exists")
    meta = {}
    if os.path.exists(meta_path):
        with open(meta_path) as f:
            meta = json.load(f)

    # 1. VM invariants: SwapTotal == 0, non-tmpfs, expected RAM tier
    vm_files = sorted(glob.glob(os.path.join(res_dir, "logs", "vm", "*.json")))
    check(len(vm_files) > 0, f"Found {len(vm_files)} VM sysinfo records")
    for p in vm_files:
        with open(p) as f:
            vm = json.load(f)
        bn = os.path.basename(p)
        if vm.get("swap_total_kb", -1) != 0:
            failures.append(f"{bn}: SwapTotal={vm.get('swap_total_kb')} kB (expected 0)")
        if vm.get("data_fstype") in ("tmpfs", "ramfs", "unknown", None):
            failures.append(f"{bn}: invalid data_fstype={vm.get('data_fstype')}")
        tier = vm.get("tier")
        mib = vm.get("mem_total_mib", 0)
        if tier == "gt_ram" and mib > 2700:
            failures.append(f"{bn}: gt_ram VM RAM {mib} MiB exceeds 2700 MiB")
        elif tier == "head_to_head" and mib < 5700:
            failures.append(f"{bn}: head_to_head VM RAM {mib} MiB below 5700 MiB")
    if not any("SwapTotal=" in x or "data_fstype=" in x or "VM RAM" in x for x in failures):
        print("[PASS] All VM configs enforce zero swap, disk-backed storage, and exact RAM tier bounds")

    # 2. Resource CSV invariants: swap_used_mb == 0 & realistic PSS <= RAM
    csv_files = sorted(glob.glob(os.path.join(res_dir, "logs", "resources", "*.csv")))
    check(len(csv_files) > 0, f"Found {len(csv_files)} 1 Hz resource CSVs")
    for p in csv_files:
        bn = os.path.basename(p)
        ram_cap = 2700.0 if bn.startswith("gt_ram__") else 6400.0
        with open(p) as f:
            for row in csv.DictReader(f):
                try:
                    sw = float(row.get("swap_used_mb", 0) or 0)
                    pss = float(row.get("db_pss_mb", 0) or 0)
                    if sw > 0.0:
                        failures.append(f"{bn}: observed swap_used_mb={sw}")
                        break
                    if pss > ram_cap:
                        failures.append(f"{bn}: absurd db_pss_mb={pss} > {ram_cap}")
                        break
                except ValueError:
                    pass
    if not any("swap_used_mb=" in x or "db_pss_mb=" in x for x in failures):
        print("[PASS] All 1 Hz resource logs have 0.0 MB swap used and physically bounded PSS")

    # 3. Completed seeds must exceed 2.5 GiB (bigger than Tier 1 VM RAM)
    seed_files = sorted(glob.glob(os.path.join(res_dir, "logs", "seed", "*.json")))
    min_dataset_bytes = int(2.5 * 1024**3)
    for p in seed_files:
        with open(p) as f:
            sd = json.load(f)
        bn = os.path.basename(p)
        if sd.get("status") == "completed":
            if sd.get("rows_ingested") != sd.get("target_rows"):
                failures.append(f"{bn}: incomplete rows {sd.get('rows_ingested')}/{sd.get('target_rows')}")
            if (sd.get("db_bytes") or 0) < min_dataset_bytes:
                failures.append(f"{bn}: dataset db_bytes={sd.get('db_bytes')} < 2.5 GiB")
    check(len(seed_files) > 0 and not any("incomplete rows" in x or "dataset db_bytes" in x for x in failures),
          f"All completed seed runs match exact target row counts and exceed 2.5 GiB ({len(seed_files)} seeds)")

    # 4. Expected run completeness & Tier 2 error threshold (< 1%)
    tiers = meta.get("tiers") or []
    engines = meta.get("engines") or []
    scenarios = meta.get("scenarios") or []
    if "gt_ram" in tiers:
        for sc in scenarios:
            for eng in engines:
                rid = f"gt_ram__{sc}__{eng}__durable__c32"
                cap_p = os.path.join(res_dir, "tier1_capacity", f"{rid}.json")
                if not os.path.exists(cap_p):
                    failures.append(f"Missing Tier 1 record: {rid}")
    if "head_to_head" in tiers:
        for sc in scenarios:
            for eng in engines:
                for dur, vus in (("durable", 16), ("durable", 64), ("inmemory", 64)):
                    rid = f"head_to_head__{sc}__{eng}__{dur}__c{vus}"
                    raw_p = os.path.join(res_dir, "raw", f"{rid}.json")
                    if not os.path.exists(raw_p):
                        failures.append(f"Missing Tier 2 raw output: {rid}")

    summary_path = os.path.join(res_dir, "summary.json")
    if os.path.exists(summary_path):
        with open(summary_path) as f:
            summary = json.load(f)
        for r in summary.get("runs", []):
            if r["tier"] == "head_to_head":
                if r.get("throughput_ops_s", 0) <= 0:
                    failures.append(f"{r['run_id']}: zero steady-state throughput")
                if r.get("op_error_rate", 1.0) >= 0.01:
                    failures.append(f"{r['run_id']}: high error rate {r.get('op_error_rate')}")
        check(not any("zero steady-state" in x or "high error rate" in x for x in failures),
              "All Tier 2 steady-state runs achieved >0 throughput and <1% error rate")

    # 5. Profiling fairness assertions (especially SpacetimeDB JWT fix < 2%)
    prof_path = os.path.join(res_dir, "profiling", "profiling_summary.json")
    if os.path.exists(prof_path):
        with open(prof_path) as f:
            prof = json.load(f)
        profiles = prof.get("profiles", {})
        check(len(profiles) > 0, f"Found {len(profiles)} parsed profiling reports")
        for pid, pdata in profiles.items():
            on = pdata.get("on_cpu", {})
            if on.get("total_samples", 0) <= 0:
                failures.append(f"Profile {pid}: zero on-CPU samples")
            if pdata.get("engine") == "spacetimedb":
                jwt_pct = on.get("stdb_jwt_auth_crypto_pct", 0.0)
                check(jwt_pct < 2.0, f"SpacetimeDB {pid} JWT auth crypto = {jwt_pct:.2f}% (< 2% target)")
            unk = on.get("unknown_unresolved_pct", 0.0)
            check(unk < 30.0, f"Profile {pid} unresolved [unknown] = {unk:.2f}%", warn_only=True)
    else:
        check(False, "profiling_summary.json not present yet", warn_only=not args.strict)

    print(f"\nSummary: {len(failures)} failures, {len(warnings)} warnings")
    if args.strict and failures:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
