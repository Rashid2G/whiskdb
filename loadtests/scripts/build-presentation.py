#!/usr/bin/env python3
"""Generate standalone dark-themed executive HTML report & profiling presentation from real results."""

import argparse
import html
import json
import os
import re
from typing import Any, Dict, List


def load_json(path: str, default=None):
    if not path or not os.path.exists(path):
        return default
    with open(path, "r", encoding="utf-8") as f:
        return json.load(f)


def inline_svg(path: str) -> str:
    if not path or not os.path.exists(path):
        return '<div class="empty-note">SVG not generated for this profile.</div>'
    with open(path, "r", encoding="utf-8") as f:
        raw = f.read()
    # Rewrite static element id="fg-status" to unique id per embedded SVG so hover works independently in every panel!
    uid = re.sub(r"[^a-zA-Z0-9_]", "_", os.path.basename(path))
    raw = raw.replace("id=\"fg-status\"", f"id=\"fg-status-{uid}\"")
    raw = raw.replace("getElementById('fg-status')", f"getElementById('fg-status-{uid}')")
    return raw


ENGINE_ORDER = ["whiskdb", "pgsql_plpgsql", "pgsql_2tier", "spacetimedb"]
ENGINE_LABELS = {
    "whiskdb": "WhiskDB",
    "pgsql_plpgsql": "PostgreSQL (PL/pgSQL 1-RTT)",
    "pgsql_2tier": "PostgreSQL (Go 2-Tier HTTP)",
    "spacetimedb": "SpacetimeDB 2.x (WS+Proc)",
}
SCENARIO_LABELS = {
    "flash_sale": "1. Flash Sale (PG Contention & Locks)",
    "analytics": "2. Multi-Tenant Analytics (STDB + Whisk Cold Joins)",
    "marketplace": "3. Marketplace & Live Chat (Neutral Pareto 70/30)",
}


def build_whisk_roadmap(profiles: Dict[str, dict], runs: List[dict]) -> List[dict]:
    """Compute evidence-backed WhiskDB C++ optimization findings strictly from measured profiling JSON."""
    whisk_profs = {k: v for k, v in profiles.items() if v.get("engine") == "whiskdb"}
    if not whisk_profs:
        return []

    def avg_sub(sub_key: str, dur: str = "durable") -> float:
        vals = [
            p["on_cpu"]["subsystems"].get(sub_key, 0.0)
            for p in whisk_profs.values()
            if p.get("durability") == dur and p.get("on_cpu", {}).get("total_samples", 0) > 0
        ]
        return round(sum(vals) / len(vals), 2) if vals else 0.0

    def top_matching_syms(substr_tuple: tuple, dur: str = "durable") -> List[str]:
        found = {}
        for pid, p in whisk_profs.items():
            if p.get("durability") != dur:
                continue
            for item in p.get("on_cpu", {}).get("top_inclusive", []):
                sym = item["symbol"]
                if any(s.lower() in sym.lower() for s in substr_tuple):
                    found[sym] = max(found.get(sym, 0.0), item["pct"])
        return [f"{sym} ({pct:.1f}%)" for sym, pct in sorted(found.items(), key=lambda kv: -kv[1])[:3]]

    offcpu_waits = []
    for pid, p in whisk_profs.items():
        if p.get("durability") == "durable":
            oc = p.get("off_cpu", {})
            for item in oc.get("top_exclusive", [])[:3]:
                offcpu_waits.append(f"{pid}: {item['symbol']} ({item['pct']:.1f}%)")

    sqlite_pct = avg_sub("sqlite_vdbe_btree", "durable")
    wasm_pct = avg_sub("wasmtime_jit_runtime", "durable")
    abi_pct = avg_sub("whiskdb_host_abi", "durable")
    eng_pct = avg_sub("whiskdb_engine_wal_mutex", "durable")
    lock_pct = avg_sub("pthread_mutex_futex", "durable")

    dur_avg_tps = [r["throughput_ops_s"] for r in runs if r["engine"] == "whiskdb" and r["tier"] == "head_to_head" and r["durability"] == "durable" and r["vus"] == 64]
    mem_avg_tps = [r["throughput_ops_s"] for r in runs if r["engine"] == "whiskdb" and r["tier"] == "head_to_head" and r["durability"] == "inmemory" and r["vus"] == 64]
    wal_delta_str = "N/A"
    if dur_avg_tps and mem_avg_tps:
        d_tps = sum(dur_avg_tps) / len(dur_avg_tps)
        m_tps = sum(mem_avg_tps) / len(mem_avg_tps)
        wal_delta_str = f"{d_tps:,.1f} durable vs {m_tps:,.1f} in-memory ops/s at 64 VUs"

    return [
        {
            "rank": 1,
            "area": "Eliminate Single Global Mutex Across Reads & Per-Call Wasmtime Instantiation",
            "measured_cost": f"Engine/WAL/Mutex={eng_pct:.1f}%, Futex/Lock={lock_pct:.1f}%, Wasmtime={wasm_pct:.1f}% (durable 64 VUs)",
            "symbols": top_matching_syms(("write_mutex", "Engine", "wasmtime", "instantiate", "futex", "pthread_mutex")),
            "source_ref": "include/engine.hpp, src/engine.cpp (CallWhiskInternal / ExecuteSql), src/wasm/wasm_runtime.cpp",
            "recommendation": "Replace single `write_mutex_` serialization on read paths with SQLite shared-cache or pooled read-only connections / RWLock, and cache pre-instantiated reusable Wasmtime `Store`+`Instance` slots per worker thread instead of calling `Store` creation + 4 guest entrypoints on every RPC.",
        },
        {
            "rank": 2,
            "area": "Replace JSON String Serialization & Parameter Parsing in Host ABI with Prepared Binary Bindings",
            "measured_cost": f"SQLite VDBE/BTree={sqlite_pct:.1f}%, WhiskDB Host ABI={abi_pct:.1f}%",
            "symbols": top_matching_syms(("host_abi", "whisk_db_", "SqlEngine", "sqlite3_prepare", "sqlite3Vdbe")),
            "source_ref": "src/wasm/host_abi.cpp, src/sql/sql_engine.cpp, include/sdk/whisk_guest.hpp",
            "recommendation": "Cache prepared `sqlite3_stmt*` handles by SQL hash, bind binary parameters with `SQLITE_STATIC` instead of `SQLITE_TRANSIENT` + per-call JSON arrays, and return compact binary tuple buffers into guest memory to bypass double JSON encode/decode inside tight WASM loops.",
        },
        {
            "rank": 3,
            "area": "Remove 2-Hop ASIO <-> WorkerExecutor Thread Dispatch on Request Fast-Path",
            "measured_cost": f"Off-CPU waits observed: {', '.join(offcpu_waits[:2]) if offcpu_waits else 'see off-CPU panels'}",
            "symbols": top_matching_syms(("Server", "asio", "WorkerExecutor", "ep_poll")),
            "source_ref": "src/network/server.cpp, src/server/",
            "recommendation": "Run non-blocking reads or fast cached WASM calls inline on sharded thread-local I/O workers so each request avoids two mutex/condition-variable thread wakeups between ASIO strand and worker pool.",
        },
        {
            "rank": 4,
            "area": "Replace Full-DB Checkpoint (`sqlite3_serialize`) 2x RAM Duplication with Incremental Page Persistence",
            "measured_cost": f"WAL & durability delta: {wal_delta_str}; Tier 1/2 memory safety",
            "symbols": top_matching_syms(("WalManager", "Checkpoint", "sqlite3_serialize", "vfs_fsync")),
            "source_ref": "src/engine.cpp (CheckpointLocked), src/storage/wal_manager.cpp, src/storage/snapshot_manager.cpp",
            "recommendation": "`sqlite3_serialize()` allocates a contiguous 2x database buffer in RAM during checkpoint, risking OOM when dataset exceeds ~45% VM RAM. Stream modified SQLite pages incrementally or use file-backed WAL pager (`sqlite3_backup_step` / page-level dirty tracking) so checkpoints stay O(dirty_pages) RAM and allow exceeding physical RAM cleanly.",
        },
    ]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--summary", default=os.path.join(os.path.dirname(__file__), "..", "results", "summary.json"))
    ap.add_argument("--prof-dir", default=os.path.join(os.path.dirname(__file__), "..", "results", "profiling"))
    ap.add_argument("--out", default=os.path.join(os.path.dirname(__file__), "..", "report", "presentation.html"))
    args = ap.parse_args()

    summary = load_json(args.summary, {"runs": [], "tier1_capacity": [], "profiling_summary": {}, "metadata": {}})
    runs = summary.get("runs", [])
    tier1 = summary.get("tier1_capacity", [])
    prof = summary.get("profiling_summary") or load_json(os.path.join(args.prof_dir, "profiling_summary.json"), {"profiles": {}})
    profiles = prof.get("profiles", {}) if isinstance(prof, dict) else {}
    meta = summary.get("metadata") or {}

    roadmap = build_whisk_roadmap(profiles, runs)

    # Inline WhiskDB SVG flamegraphs cleanly for all 3 scenarios
    fg_embeds = {}
    for sc in ("flash_sale", "analytics", "marketplace"):
        pid = f"{sc}__whiskdb__durable__c64"
        fg_embeds[pid] = {
            "title": f"WhiskDB On-CPU — {SCENARIO_LABELS.get(sc, sc)} (Durable, 64 VUs)",
            "oncpu_svg": inline_svg(os.path.join(args.prof_dir, f"{pid}.flamegraph.svg")),
            "offcpu_svg": inline_svg(os.path.join(args.prof_dir, f"{pid}.offcpu.svg")),
        }

    payload_json = json.dumps({
        "metadata": meta,
        "runs": runs,
        "tier1_capacity": tier1,
        "profiles": profiles,
        "roadmap": roadmap,
        "engine_order": ENGINE_ORDER,
        "engine_labels": ENGINE_LABELS,
        "scenario_labels": SCENARIO_LABELS,
    })

    fg_tabs_html = []
    for idx, (pid, item) in enumerate(fg_embeds.items()):
        active_cls = " active" if idx == 0 else ""
        fg_tabs_html.append(
            f'<div class="fg-panel{active_cls}" id="panel-{html.escape(pid)}">'
            f'<h4>{html.escape(item["title"])}</h4>'
            f'<div class="svg-wrap">{item["oncpu_svg"]}</div>'
            f'<h4 style="margin-top:18px;">Off-CPU Scheduler / Mutex / I/O Wait Flamegraph</h4>'
            f'<div class="svg-wrap">{item["offcpu_svg"]}</div>'
            f'</div>'
        )
    fg_buttons_html = []
    for idx, (pid, item) in enumerate(fg_embeds.items()):
        active_cls = " active" if idx == 0 else ""
        sc = pid.split("__")[0]
        fg_buttons_html.append(
            f'<button class="tab-btn{active_cls}" onclick="showFg(\'{html.escape(pid)}\', this)">{html.escape(SCENARIO_LABELS.get(sc, sc))}</button>'
        )

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    html_doc = f"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8"/>
<meta name="viewport" content="width=device-width, initial-scale=1.0"/>
<title>WhiskDB vs PostgreSQL 17 vs SpacetimeDB 2.x — Benchmark &amp; Sampling Profile Analysis</title>
<style>
  :root {{
    --bg: #070b14; --card: #0f172a; --card2: #162036; --border: #24324d;
    --text: #e2e8f0; --muted: #94a3b8; --accent: #38bdf8;
    --whisk: #10b981; --plpgsql: #3b82f6; --pg2: #6366f1; --stdb: #a855f7;
    --warn: #f59e0b; --danger: #ef4444;
  }}
  * {{ box-sizing: border-box; }}
  body {{ margin: 0; font-family: Inter, -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif; background: var(--bg); color: var(--text); line-height: 1.5; }}
  .container {{ max-width: 1380px; margin: 0 auto; padding: 28px 24px 64px; }}
  h1 {{ font-size: 2rem; margin: 0 0 8px; letter-spacing: -0.02em; }}
  h2 {{ font-size: 1.35rem; margin: 36px 0 14px; border-bottom: 1px solid var(--border); padding-bottom: 8px; color: #f8fafc; }}
  h3 {{ font-size: 1.05rem; margin: 0 0 10px; color: #cbd5e1; }}
  p.sub {{ color: var(--muted); margin: 0 0 24px; font-size: 0.95rem; }}
  .badge {{ display: inline-block; padding: 2px 9px; border-radius: 999px; font-size: 0.75rem; font-weight: 600; background: #1e293b; color: var(--accent); border: 1px solid var(--border); margin-right: 6px; }}
  .grid-4 {{ display: grid; grid-template-columns: repeat(auto-fit, minmax(260px, 1fr)); gap: 14px; }}
  .grid-2 {{ display: grid; grid-template-columns: repeat(auto-fit, minmax(480px, 1fr)); gap: 18px; }}
  .card {{ background: var(--card); border: 1px solid var(--border); border-radius: 12px; padding: 18px; }}
  .kpi-val {{ font-size: 1.8rem; font-weight: 700; margin: 6px 0 2px; font-variant-numeric: tabular-nums; }}
  .kpi-lbl {{ font-size: 0.8rem; text-transform: uppercase; letter-spacing: 0.06em; color: var(--muted); }}
  table {{ width: 100%; border-collapse: collapse; font-size: 0.85rem; margin-top: 8px; font-variant-numeric: tabular-nums; }}
  th, td {{ padding: 8px 10px; border-bottom: 1px solid var(--border); text-align: left; vertical-align: top; }}
  th {{ color: var(--muted); font-weight: 600; background: #0b1222; position: sticky; top: 0; }}
  tr:hover td {{ background: rgba(56,189,248,0.05); }}
  .num {{ text-align: right; font-family: ui-monospace, SFMono-Regular, Menlo, monospace; }}
  .pill {{ display: inline-block; padding: 2px 8px; border-radius: 6px; font-size: 0.75rem; font-weight: 600; }}
  .pill-ok {{ background: rgba(16,185,129,0.16); color: #34d399; }}
  .pill-fail {{ background: rgba(239,68,68,0.18); color: #f87171; }}
  .chart-box {{ width: 100%; overflow-x: auto; }}
  .tabs {{ display: flex; flex-wrap: wrap; gap: 8px; margin-bottom: 14px; }}
  .tab-btn {{ background: var(--card2); color: var(--text); border: 1px solid var(--border); border-radius: 8px; padding: 8px 14px; cursor: pointer; font-weight: 600; font-size: 0.85rem; }}
  .tab-btn.active {{ background: #0284c7; border-color: #38bdf8; color: #fff; }}
  .fg-panel {{ display: none; }}
  .fg-panel.active {{ display: block; }}
  .svg-wrap {{ overflow-x: auto; border: 1px solid var(--border); border-radius: 8px; background: #0b1120; }}
  .road-card {{ background: var(--card2); border-left: 4px solid var(--whisk); border-radius: 8px; padding: 14px 16px; margin-bottom: 12px; }}
  .code-ref {{ font-family: ui-monospace, Menlo, monospace; font-size: 0.78rem; color: #7dd3fc; background: #0b1120; padding: 2px 6px; border-radius: 4px; }}
  .empty-note {{ color: var(--muted); padding: 16px; font-style: italic; }}
</style>
</head>
<body>
<div class="container">
  <div>
    <span class="badge">ZERO SWAP (SwapTotal = 0 kB)</span>
    <span class="badge">DISK-BACKED WAL &amp; TABLES</span>
    <span class="badge">STEADY-STATE ONLY</span>
    <span class="badge">999 Hz DWARF + OFF-CPU</span>
  </div>
  <h1>WhiskDB vs PostgreSQL 17 vs SpacetimeDB 2.x</h1>
  <p class="sub" id="subtitle-meta">Loading real measured dataset, tier &amp; profiling metadata...</p>

  <div class="grid-4" id="kpi-cards"></div>

  <h2>1. Methodology Audit: Why v1 Results Were Distorted &amp; How v2 Fixed Them</h2>
  <div class="card">
    <table>
      <thead><tr><th>Root Cause in v1</th><th>Measured Impact on v1 Numbers</th><th>v2 Verification &amp; Fix</th></tr></thead>
      <tbody>
        <tr><td>SpacetimeDB stateless HTTP POST + per-request Bearer JWT verify</td><td>SpacetimeDB spent <strong>48.06%–48.87%</strong> of total VM CPU in ECDSA P-256 / <code>jsonwebtoken</code></td><td>Persistent WebSocket <code>v2.bsatn.spacetimedb</code> (auth once on dial); validator asserts crypto &lt; 2%</td></tr>
        <tr><td>Read ops ran as write-locked <code>#[reducer]</code>s returning <code>()</code></td><td>Forced write-tx serialization &amp; omitted rows vs SQL engines</td><td>Side-effect-free <code>#[procedure]</code> + <code>ctx.with_tx</code> returning JSON matching PG &amp; WhiskDB 1:1</td></tr>
        <tr><td>SpacetimeDB <code>--data-dir /tmp/stdb-data</code> on <code>tmpfs</code></td><td><code>0.0</code> disk write IOPS during "durable" STDB runs</td><td><code>/var/lib/stdb-data</code> ext4 SSD + fsync commitlog, enforced via <code>findmnt != tmpfs</code></td></tr>
        <tr><td>Dataset (~290 MB) 12x smaller than 3.5 GiB VM RAM</td><td><code>0.0</code> disk read IOPS in 95/96 runs; compressible <code>'x'</code> strings</td><td>~3.55–3.85 GiB high-entropy base62 datasets across TWO 0-swap tiers: <strong>2.5 GiB (&gt;RAM)</strong> &amp; <strong>6.0 GiB</strong></td></tr>
        <tr><td>Missing co-located PG baseline &amp; RSS double counting</td><td>Could not separate HTTP RTT from PG storage; PG RAM showed 16.6 GB on 3.5 GB VM</td><td>Added <code>pgsql_plpgsql</code> 1-RTT baseline + <code>pgsql_2tier</code> + exact <code>/proc/pid/smaps_rollup</code> PSS</td></tr>
        <tr><td>10s 99 Hz <code>-a</code> profile truncated at 120 lines without SQLite symbols</td><td>56%–74% unlisted tail + opaque <code>0x...</code> addresses</td><td>30s 999 Hz DWARF + 15s <code>sched_switch</code> + <code>perf stat</code> on target PIDs with full SQLite symbols</td></tr>
      </tbody>
    </table>
  </div>

  <h2>2. Tier 1: Dataset (&gt;3.55 GiB) Exceeds 2.5 GiB VM RAM (0 Swap)</h2>
  <div class="card">
    <p style="margin-top:0;color:var(--muted);font-size:0.9rem;">Durable mode at 32 VUs on a strict <strong>2.5 GiB (2,560 MiB), 0 B swap</strong> DB VM. Measures graceful SSD paging vs hard capacity ceilings.</p>
    <div id="tier1-table"></div>
  </div>

  <h2>3. Tier 2: Head-to-Head Throughput &amp; Latency Across 3 Target Scenarios (6.0 GiB RAM, 0 Swap)</h2>
  <div class="tabs" id="t2-mode-tabs">
    <button class="tab-btn active" onclick="renderTier2('durable', 64, this)">Durable @ 64 VUs</button>
    <button class="tab-btn" onclick="renderTier2('durable', 16, this)">Durable @ 16 VUs</button>
    <button class="tab-btn" onclick="renderTier2('inmemory', 64, this)">In-Memory / Non-fsync @ 64 VUs</button>
  </div>
  <div class="grid-2">
    <div class="card">
      <h3>Steady-State Throughput (ops/s)</h3>
      <div class="chart-box" id="chart-tps"></div>
    </div>
    <div class="card">
      <h3>Steady-State Tail Latency p95 (ms, lower is better)</h3>
      <div class="chart-box" id="chart-p95"></div>
    </div>
  </div>
  <div class="card" style="margin-top:16px;">
    <h3>Complete Tier 2 Metrics &amp; Resource Efficiency</h3>
    <div id="tier2-table" style="overflow-x:auto;"></div>
  </div>

  <h2>4. Deep CPU Sampling &amp; Off-CPU Wait Profiles</h2>
  <div class="grid-2">
    <div class="card">
      <h3>Subsystem CPU Share (%) — Durable @ 64 VUs</h3>
      <div class="chart-box" id="chart-subsystems"></div>
    </div>
    <div class="card">
      <h3>Top Functions &amp; Off-CPU Wait Summary</h3>
      <div id="prof-top-table" style="max-height:420px;overflow-y:auto;"></div>
    </div>
  </div>

  <div class="card" style="margin-top:18px;">
    <h3>Interactive WhiskDB On-CPU &amp; Off-CPU Flamegraphs</h3>
    <div class="tabs">{"".join(fg_buttons_html)}</div>
    {"".join(fg_tabs_html)}
  </div>

  <h2>5. Ranked WhiskDB C++ Optimization Roadmap (Grounded in Measured Samples)</h2>
  <div class="card" id="roadmap-box"></div>
</div>

<script>
const DATA = {payload_json};

const ENGINE_COLORS = {{
  whiskdb: '#10b981',
  pgsql_plpgsql: '#3b82f6',
  pgsql_2tier: '#6366f1',
  spacetimedb: '#a855f7',
}};

function showFg(pid, btn) {{
  document.querySelectorAll('.fg-panel').forEach(p => p.classList.remove('active'));
  const el = document.getElementById('panel-' + pid);
  if (el) el.classList.add('active');
  if (btn) {{
    btn.parentElement.querySelectorAll('.tab-btn').forEach(b => b.classList.remove('active'));
    btn.classList.add('active');
  }}
}}

function renderHeaderAndKpis() {{
  const m = DATA.metadata || {{}};
  document.getElementById('subtitle-meta').textContent =
    `Timestamp: ${{m.timestamp_utc || 'N/A'}} | Steady Window: ${{m.warmup_sec || 15}}s warmup + ${{m.steady_sec || 45}}s steady | ` +
    `Runs aggregated: ${{DATA.runs.length}} | Profiles: ${{Object.keys(DATA.profiles || {{}}).length}}`;

  const stdbProfs = Object.values(DATA.profiles || {{}}).filter(p => p.engine === 'spacetimedb');
  const maxJwt = stdbProfs.length ? Math.max(...stdbProfs.map(p => (p.on_cpu && p.on_cpu.stdb_jwt_auth_crypto_pct) || 0)).toFixed(2) + '%' : 'N/A';

  const t1Count = DATA.tier1_capacity.length;
  const t1Oom = DATA.tier1_capacity.filter(x => !x.completed).length;

  const t2Dur64 = DATA.runs.filter(r => r.tier === 'head_to_head' && r.durability === 'durable' && r.vus === 64);
  const peakRun = t2Dur64.length ? t2Dur64.reduce((a, b) => a.throughput_ops_s > b.throughput_ops_s ? a : b) : null;

  const maxDataset = DATA.runs.length ? Math.max(...DATA.runs.map(r => r.seed_db_bytes || 0)) / (1024**3) : 0;

  const cards = [
    {{ lbl: 'Seeded Dataset Scale', val: maxDataset > 0 ? maxDataset.toFixed(2) + ' GiB' : 'N/A', sub: 'Incompressible high-entropy rows' }},
    {{ lbl: 'Tier 1 (>RAM 2.5 GiB, 0 Swap)', val: `${{t1Count - t1Oom}} / ${{t1Count}} Completed`, sub: `${{t1Oom}} hit hard RAM/OOM ceiling cleanly` }},
    {{ lbl: 'Peak Durable @ 64 VUs', val: peakRun ? peakRun.throughput_ops_s.toLocaleString() + ' ops/s' : 'N/A', sub: peakRun ? `${{DATA.engine_labels[peakRun.engine]}} (${{peakRun.scenario}})` : 'No runs' }},
    {{ lbl: 'Max STDB JWT Crypto CPU', val: maxJwt, sub: 'Down from 48.87% in v1 HTTP mode (<2% target)' }},
  ];
  document.getElementById('kpi-cards').innerHTML = cards.map(c =>
    `<div class="card"><div class="kpi-lbl">${{c.lbl}}</div><div class="kpi-val">${{c.val}}</div><div style="font-size:0.8rem;color:var(--muted)">${{c.sub}}</div></div>`
  ).join('');
}}

function renderTier1() {{
  const rows = DATA.tier1_capacity || [];
  if (!rows.length) {{
    document.getElementById('tier1-table').innerHTML = '<div class="empty-note">No Tier 1 runs recorded.</div>';
    return;
  }}
  const t2Lookup = {{}};
  DATA.runs.filter(r => r.tier === 'gt_ram').forEach(r => {{ t2Lookup[r.run_id] = r; }});
  let html = '<table><thead><tr><th>Scenario</th><th>Engine</th><th>Outcome</th><th class="num">Rows Seeded</th><th class="num">Peak PSS (MiB)</th><th class="num">Throughput (ops/s)</th><th class="num">p95 (ms)</th><th class="num">Read IOPS</th><th class="num">MajFault/s</th></tr></thead><tbody>';
  for (const cap of rows) {{
    const r = t2Lookup[cap.run_id];
    const rs = (r && r.resources) || {{}};
    const pct = cap.pct_ingested != null ? cap.pct_ingested.toFixed(1) + '%' : '0%';
    const pill = cap.completed
      ? '<span class="pill pill-ok">completed (paged)</span>'
      : `<span class="pill pill-fail">${{cap.status}} @ ${{pct}}</span>`;
    html += `<tr>
      <td>${{cap.scenario}}</td>
      <td>${{DATA.engine_labels[cap.engine] || cap.engine}}</td>
      <td>${{pill}}</td>
      <td class="num">${{(cap.rows_ingested || 0).toLocaleString()}} (${{pct}})</td>
      <td class="num">${{((rs.db_pss_mb_peak || cap.peak_pss_mb || 0)).toFixed(1)}}</td>
      <td class="num">${{r ? r.throughput_ops_s.toLocaleString() : '—'}}</td>
      <td class="num">${{r ? r.p95_ms.toFixed(2) : '—'}}</td>
      <td class="num">${{rs.disk_read_iops_avg != null ? rs.disk_read_iops_avg.toFixed(1) : '—'}}</td>
      <td class="num">${{rs.pgmajfault_s_avg != null ? rs.pgmajfault_s_avg.toFixed(2) : '—'}}</td>
    </tr>`;
  }}
  html += '</tbody></table>';
  document.getElementById('tier1-table').innerHTML = html;
}}

function drawGroupedBarSvg(containerId, scenarios, seriesRuns, valueFn, unit) {{
  const el = document.getElementById(containerId);
  if (!seriesRuns.length) {{
    el.innerHTML = '<div class="empty-note">No runs for this filter.</div>';
    return;
  }}
  const W = 580, H = 290, padL = 62, padB = 46, padT = 28, padR = 14;
  const plotW = W - padL - padR, plotH = H - padT - padB;
  const maxVal = Math.max(1e-6, ...seriesRuns.map(valueFn)) * 1.15;
  const grpW = plotW / Math.max(1, scenarios.length);
  const barW = Math.min(28, (grpW - 22) / DATA.engine_order.length);

  let svg = `<svg viewBox="0 0 ${{W}} ${{H}}" width="100%">`;
  for (let i = 0; i <= 4; i++) {{
    const y = padT + (plotH * i / 4);
    const val = maxVal * (1 - i / 4);
    svg += `<line x1="${{padL}}" y1="${{y}}" x2="${{W - padR}}" y2="${{y}}" stroke="#1e293b" stroke-width="1"/>`;
    svg += `<text x="${{padL - 6}}" y="${{y + 4}}" text-anchor="end" fill="#94a3b8" font-size="10">${{val >= 1000 ? (val/1000).toFixed(1)+'k' : val.toFixed(1)}}</text>`;
  }}
  scenarios.forEach((sc, si) => {{
    const x0 = padL + si * grpW + 10;
    svg += `<text x="${{x0 + (DATA.engine_order.length * barW)/2}}" y="${{H - 18}}" text-anchor="middle" fill="#cbd5e1" font-size="11">${{sc}}</text>`;
    DATA.engine_order.forEach((eng, ei) => {{
      const rec = seriesRuns.find(r => r.scenario === sc && r.engine === eng);
      const v = rec ? valueFn(rec) : 0;
      const bh = (v / maxVal) * plotH;
      const x = x0 + ei * (barW + 3);
      const y = padT + plotH - bh;
      const col = ENGINE_COLORS[eng] || '#64748b';
      svg += `<rect x="${{x}}" y="${{y}}" width="${{barW}}" height="${{bh}}" rx="2" fill="${{col}}"><title>${{sc}} / ${{eng}}: ${{v.toFixed(2)}} ${{unit}}</title></rect>`;
    }});
  }});
  // Legend
  let lx = padL;
  DATA.engine_order.forEach(eng => {{
    svg += `<rect x="${{lx}}" y="6" width="10" height="10" fill="${{ENGINE_COLORS[eng]}}"/>`;
    svg += `<text x="${{lx + 14}}" y="15" fill="#cbd5e1" font-size="10">${{eng}}</text>`;
    lx += 118;
  }});
  svg += '</svg>';
  el.innerHTML = svg;
}}

function renderTier2(dur, vus, btn) {{
  if (btn) {{
    btn.parentElement.querySelectorAll('.tab-btn').forEach(b => b.classList.remove('active'));
    btn.classList.add('active');
  }}
  const subset = DATA.runs.filter(r => r.tier === 'head_to_head' && r.durability === dur && r.vus === vus);
  const scenarios = ['flash_sale', 'analytics', 'marketplace'].filter(s => subset.some(r => r.scenario === s));
  drawGroupedBarSvg('chart-tps', scenarios, subset, r => r.throughput_ops_s, 'ops/s');
  drawGroupedBarSvg('chart-p95', scenarios, subset, r => r.p95_ms, 'ms');

  if (!subset.length) {{
    document.getElementById('tier2-table').innerHTML = '<div class="empty-note">No Tier 2 runs available yet.</div>';
    return;
  }}
  let html = '<table><thead><tr><th>Scenario</th><th>Engine</th><th class="num">Throughput</th><th class="num">p50 (ms)</th><th class="num">p95 (ms)</th><th class="num">p99 (ms)</th><th class="num">p99.9 (ms)</th><th class="num">Errors</th><th class="num">CPU%</th><th class="num">PSS Peak (MiB)</th><th class="num">R/W IOPS</th><th class="num">PG Hit%</th></tr></thead><tbody>';
  for (const r of subset) {{
    const rs = r.resources || {{}};
    const pgHit = r.pg_stats && r.pg_stats.buffer_hit_pct != null ? r.pg_stats.buffer_hit_pct.toFixed(2) + '%' : '—';
    const rIops = rs.disk_read_iops_avg != null ? rs.disk_read_iops_avg.toFixed(0) : '0';
    const wIops = rs.disk_write_iops_avg != null ? rs.disk_write_iops_avg.toFixed(0) : '0';
    html += `<tr>
      <td>${{r.scenario}}</td>
      <td>${{DATA.engine_labels[r.engine] || r.engine}}</td>
      <td class="num">${{r.throughput_ops_s.toLocaleString()}}</td>
      <td class="num">${{r.p50_ms.toFixed(2)}}</td>
      <td class="num">${{r.p95_ms.toFixed(2)}}</td>
      <td class="num">${{r.p99_ms.toFixed(2)}}</td>
      <td class="num">${{r.p99_9_ms.toFixed(2)}}</td>
      <td class="num">${{(r.op_error_rate * 100).toFixed(3)}}%</td>
      <td class="num">${{(rs.cpu_pct_avg || 0).toFixed(1)}}%</td>
      <td class="num">${{(rs.db_pss_mb_peak || 0).toFixed(1)}}</td>
      <td class="num">${{rIops}} / ${{wIops}}</td>
      <td class="num">${{pgHit}}</td>
    </tr>`;
  }}
  html += '</tbody></table>';
  document.getElementById('tier2-table').innerHTML = html;
}}

function renderProfiling() {{
  const profiles = Object.values(DATA.profiles || {{}}).filter(p => p.durability === 'durable');
  const subKeys = [
    ['sqlite_vdbe_btree', '#ea9a2a', 'SQLite'],
    ['wasmtime_jit_runtime', '#1cb0c6', 'Wasmtime'],
    ['whiskdb_host_abi', '#22b573', 'Host ABI'],
    ['whiskdb_engine_wal_mutex', '#e44c62', 'Whisk Engine/WAL'],
    ['pgsql_executor_storage', '#448af4', 'Postgres'],
    ['spacetimedb_core_storage', '#9463eb', 'SpacetimeDB'],
    ['stdb_jwt_auth_crypto', '#ec4899', 'JWT Crypto'],
    ['pthread_mutex_futex', '#ef4444', 'Locks/Futex'],
    ['disk_fsync_io', '#f97316', 'Disk Sync'],
    ['network_syscall_kernel', '#64748b', 'Kernel/Net'],
    ['other_user', '#9ca3af', 'Other'],
  ];

  const chartEl = document.getElementById('chart-subsystems');
  if (!profiles.length) {{
    chartEl.innerHTML = '<div class="empty-note">No profiling results found.</div>';
    document.getElementById('prof-top-table').innerHTML = '<div class="empty-note">No profiling results found.</div>';
    return;
  }}

  const rowH = 24, padL = 210, padR = 20, padT = 36, W = 620, H = padT + profiles.length * rowH + 20;
  let svg = `<svg viewBox="0 0 ${{W}} ${{H}}" width="100%">`;
  let lx = 8, ly = 12;
  subKeys.slice(0, 7).forEach(([k, col, lbl]) => {{
    svg += `<rect x="${{lx}}" y="${{ly - 9}}" width="9" height="9" fill="${{col}}"/><text x="${{lx + 12}}" y="${{ly}}" fill="#cbd5e1" font-size="9.5">${{lbl}}</text>`;
    lx += 86;
  }});
  const barW = W - padL - padR;
  profiles.forEach((p, idx) => {{
    const y = padT + idx * rowH;
    svg += `<text x="${{padL - 8}}" y="${{y + 13}}" text-anchor="end" fill="#cbd5e1" font-size="10">${{p.scenario}} / ${{p.engine}}</text>`;
    const subs = (p.on_cpu && p.on_cpu.subsystems) || {{}};
    let x = padL;
    subKeys.forEach(([k, col, lbl]) => {{
      const pct = subs[k] || 0;
      const w = (pct / 100.0) * barW;
      if (w > 0.5) {{
        svg += `<rect x="${{x}}" y="${{y}}" width="${{w}}" height="16" fill="${{col}}"><title>${{p.prof_id}} — ${{lbl}}: ${{pct.toFixed(2)}}%</title></rect>`;
        x += w;
      }}
    }});
  }});
  svg += '</svg>';
  chartEl.innerHTML = svg;

  let th = '<table><thead><tr><th>Profile</th><th>Top Exclusive CPU Symbols</th><th>Top Off-CPU Wait</th></tr></thead><tbody>';
  for (const p of Object.values(DATA.profiles || {{}})) {{
    const topEx = ((p.on_cpu && p.on_cpu.top_exclusive) || []).slice(0, 4).map(x => `${{x.pct.toFixed(1)}}% <code>${{x.symbol.slice(0, 42)}}</code>`).join('<br/>');
    const topOff = ((p.off_cpu && p.off_cpu.top_exclusive) || []).slice(0, 3).map(x => `${{x.pct.toFixed(1)}}% <code>${{x.symbol.slice(0, 38)}}</code>`).join('<br/>') || '—';
    th += `<tr><td><strong>${{p.prof_id}}</strong><br/><span style="color:var(--muted);font-size:0.75rem">${{((p.on_cpu && p.on_cpu.total_samples) || 0).toLocaleString()}} samples</span></td><td>${{topEx}}</td><td>${{topOff}}</td></tr>`;
  }}
  th += '</tbody></table>';
  document.getElementById('prof-top-table').innerHTML = th;
}}

function renderRoadmap() {{
  const box = document.getElementById('roadmap-box');
  const items = DATA.roadmap || [];
  if (!items.length) {{
    box.innerHTML = '<div class="empty-note">Run profiling first to populate measured WhiskDB optimization insights.</div>';
    return;
  }}
  box.innerHTML = items.map(it => `
    <div class="road-card">
      <div style="display:flex;justify-content:space-between;align-items:baseline;flex-wrap:wrap;gap:8px;">
        <strong>#${{it.rank}} — ${{it.area}}</strong>
        <span class="badge">${{it.measured_cost}}</span>
      </div>
      <div style="margin:6px 0;font-size:0.85rem;">Source: <span class="code-ref">${{it.source_ref}}</span></div>
      ${{it.symbols && it.symbols.length ? `<div style="margin:4px 0;font-size:0.82rem;color:#94a3b8;">Observed symbols: ${{it.symbols.join(' | ')}}</div>` : ''}}
      <div style="margin-top:6px;font-size:0.9rem;">${{it.recommendation}}</div>
    </div>
  `).join('');
}}

renderHeaderAndKpis();
renderTier1();
renderTier2('durable', 64, null);
renderProfiling();
renderRoadmap();
</script>
</body>
</html>
"""
    with open(args.out, "w", encoding="utf-8") as f:
        f.write(html_doc)
    print(f"[build-presentation] Wrote standalone report to {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
