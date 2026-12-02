#!/usr/bin/env python3
"""Parse all on-CPU, off-CPU, and perf stat profiling outputs into profiling_summary.json (100% stack accounting)."""

import argparse
import glob
import json
import os
import re
from collections import defaultdict
from typing import Dict, List, Tuple

SUBSYSTEM_RULES: List[Tuple[str, re.Pattern]] = [
    ("stdb_jwt_auth_crypto", re.compile(r"p256::|ecdsa|jsonwebtoken|hmac|sha2::|ring::|rsa::|pkcs", re.I)),
    ("sqlite_vdbe_btree", re.compile(r"sqlite3|sqlite3Vdbe|sqlite3Btree|sqlite3Pager|pcache|sqlite_", re.I)),
    ("wasmtime_jit_runtime", re.compile(r"wasmtime|cranelift|wasm_|winch", re.I)),
    ("whiskdb_host_abi", re.compile(r"host_abi|whisk_db_|database::wasm|HostAbi", re.I)),
    ("whiskdb_engine_wal_mutex", re.compile(r"wal_manager|WalManager|write_mutex|database::Engine|database::Server|database::SqlEngine|Checkpoint|asio::|WorkerExecutor", re.I)),
    ("pgsql_executor_storage", re.compile(r"postgres|Heap|btget|LWLock|XLog|Exec[A-Z]|plpgsql|pg_stat", re.I)),
    ("spacetimedb_core_storage", re.compile(r"spacetimedb|redb|commitlog|bsatn", re.I)),
    ("pthread_mutex_futex", re.compile(r"pthread_mutex|pthread_cond|futex|__lll_lock|os_unfair|sched_switch|wait_on_page", re.I)),
    ("disk_fsync_io", re.compile(r"vfs_fsync|blk_mq|submit_bio|ext4_sync|xfs_file_fsync|io_schedule|nvme|virtblk", re.I)),
    ("network_syscall_kernel", re.compile(r"vmlinux|\[kernel|entry_syscall|tcp_|sock_|ep_poll|__x64_sys_", re.I)),
]


def classify_symbol(sym: str) -> str:
    for name, rx in SUBSYSTEM_RULES:
        if rx.search(sym):
            return name
    if "[unknown]" in sym:
        return "unknown_unresolved"
    return "other_user"


def load_folded(path: str) -> Tuple[int, Dict[str, int], Dict[str, int]]:
    """Return (total_samples, exclusive_leaf_counts, inclusive_symbol_counts)."""
    total = 0
    excl: Dict[str, int] = defaultdict(int)
    incl: Dict[str, int] = defaultdict(int)
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            parts = line.rsplit(" ", 1)
            if len(parts) != 2:
                continue
            stack_str, cnt_str = parts
            cnt = int(cnt_str)
            total += cnt
            frames = stack_str.split(";")
            leaf = frames[-1]
            excl[leaf] += cnt
            # Deduplicate recursive frames inside a single sample for accurate inclusive %
            for fr in set(frames[1:] if len(frames) > 1 else frames):
                incl[fr] += cnt
    return total, excl, incl


def parse_perf_stat(path: str) -> Dict[str, float]:
    stats: Dict[str, float] = {}
    if not os.path.exists(path):
        return stats
    rx = re.compile(r"^\s*([\d,]+(?:\.\d+)?|<not supported>|<not counted>)\s+(?:msec\s+)?([A-Za-z0-9_.:-]+)")
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            m = rx.match(line)
            if not m:
                continue
            val_s, name = m.group(1), m.group(2)
            key = name.replace("-", "_")
            if val_s.startswith("<"):
                stats[key] = None
            else:
                num = float(val_s.replace(",", ""))
                stats[key] = num
    if stats.get("cycles") and stats.get("instructions"):
        stats["ipc"] = round(stats["instructions"] / stats["cycles"], 3)
    return stats


def summarize_folded_profile(folded_path: str, top_n: int = 30) -> dict:
    total, excl, incl = load_folded(folded_path)
    if total == 0:
        return {"total_samples": 0, "top_exclusive": [], "top_inclusive": [], "subsystems": {}, "unknown_unresolved_pct": 0.0}

    sub_counts: Dict[str, int] = defaultdict(int)
    for sym, cnt in excl.items():
        sub_counts[classify_symbol(sym)] += cnt

    top_excl = [
        {
            "symbol": sym,
            "samples": cnt,
            "pct": round(100.0 * cnt / total, 2),
            "subsystem": classify_symbol(sym),
        }
        for sym, cnt in sorted(excl.items(), key=lambda kv: -kv[1])[:top_n]
    ]
    top_incl = [
        {
            "symbol": sym,
            "samples": cnt,
            "pct": round(100.0 * cnt / total, 2),
            "subsystem": classify_symbol(sym),
        }
        for sym, cnt in sorted(incl.items(), key=lambda kv: -kv[1])[:top_n]
    ]
    subsystems = {k: round(100.0 * v / total, 2) for k, v in sorted(sub_counts.items(), key=lambda kv: -kv[1])}
    covered_excl = sum(item["samples"] for item in top_excl)
    return {
        "total_samples": total,
        "unique_symbols": len(excl),
        "top_exclusive": top_excl,
        "top_inclusive": top_incl,
        "subsystems": subsystems,
        "unknown_unresolved_pct": subsystems.get("unknown_unresolved", 0.0),
        "stdb_jwt_auth_crypto_pct": subsystems.get("stdb_jwt_auth_crypto", 0.0),
        "top_n_exclusive_coverage_pct": round(100.0 * covered_excl / total, 2),
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--profiling-dir", default=os.path.join(os.path.dirname(__file__), "..", "results", "profiling"))
    ap.add_argument("--out", help="Output profiling_summary.json path")
    args = ap.parse_args()

    prof_dir = os.path.abspath(args.profiling_dir)
    out_path = args.out or os.path.join(prof_dir, "profiling_summary.json")

    profiles = {}
    for folded in sorted(glob.glob(os.path.join(prof_dir, "*.folded"))):
        base = os.path.basename(folded)
        if base.endswith(".offcpu.folded"):
            continue
        prof_id = base[:-len(".folded")]
        parts = prof_id.split("__")
        scenario, engine, dur, conc = (parts + ["", "", "", ""])[:4]

        oncpu = summarize_folded_profile(folded, top_n=30)
        offcpu_path = os.path.join(prof_dir, f"{prof_id}.offcpu.folded")
        offcpu = summarize_folded_profile(offcpu_path, top_n=20) if os.path.exists(offcpu_path) else {"total_samples": 0}
        stat_data = parse_perf_stat(os.path.join(prof_dir, f"{prof_id}.stat.txt"))

        profiles[prof_id] = {
            "prof_id": prof_id,
            "scenario": scenario,
            "engine": engine,
            "durability": dur,
            "concurrency": conc,
            "svg_file": f"{prof_id}.flamegraph.svg" if os.path.exists(os.path.join(prof_dir, f"{prof_id}.flamegraph.svg")) else None,
            "offcpu_svg_file": f"{prof_id}.offcpu.svg" if os.path.exists(os.path.join(prof_dir, f"{prof_id}.offcpu.svg")) else None,
            "on_cpu": oncpu,
            "off_cpu": offcpu,
            "perf_stat": stat_data,
        }

    summary = {"profile_count": len(profiles), "profiles": profiles}
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(summary, f, indent=2)
    print(f"[parse-profiling] Wrote {len(profiles)} profiles to {out_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
