#!/usr/bin/env python3
"""Pure-Python perf-script stack collapser and interactive standalone SVG flamegraph generator."""

import argparse
import html
import re
import sys
from collections import defaultdict
from typing import Dict, List, Tuple

HEADER_RE = re.compile(r"^(.+?)\s+(-?\d+)(?:/\d+)?\s+(?:\[\d+\]\s+)?[\d.]+:\s+.*$")
FRAME_RE = re.compile(r"^\s*[0-9a-fA-F]+\s+(.+?)\s+\(([^)]+)\)\s*$")


def clean_symbol(sym: str) -> str:
    sym = sym.strip()
    sym = re.sub(r"\+0x[0-9a-fA-F]+$", "", sym)
    if sym.startswith("[unknown]"):
        return "[unknown]"
    # Keep templates compact so SVG labels stay readable
    if len(sym) > 110:
        sym = sym[:107] + "..."
    return sym


def classify_subsystem(frame: str) -> str:
    low = frame.lower()
    if any(k in low for k in ("sqlite3", "vdbe", "btree", "sqlite_", "pcache", "pager")):
        return "sqlite"
    if any(k in low for k in ("wasmtime", "cranelift", "wasm_", "jit", "winch")):
        return "wasmtime"
    if any(k in low for k in ("host_abi", "whisk_", "database::wasm", "sql_engine", "sqlexec", "sqlquery")):
        return "whisk_abi"
    if any(k in low for k in ("wal_manager", "walmanager", "write_mutex", "database::engine", "snapshot", "checkpoint", "asio::", "worker_executor")):
        return "whisk_engine"
    if any(k in low for k in ("postgres", "heap_", "btget", "execproc", "lwlock", "xlog", "plpgsql", "pg_")):
        return "pgsql"
    if any(k in low for k in ("spacetimedb", "redb", "commitlog", "bsatn")):
        return "spacetimedb"
    if any(k in low for k in ("pthread_mutex", "pthread_cond", "futex", "__lll_lock", "sched_switch")):
        return "lock_sched"
    if any(k in low for k in ("vmlinux", "[kernel", "entry_syscall", "vfs_", "ext4_", "xfs_", "blk_", "tcp_", "sock_")):
        return "kernel"
    return "other"


SUBSYSTEM_COLORS: Dict[str, Tuple[int, int, int]] = {
    "sqlite": (234, 154, 42),       # warm amber
    "wasmtime": (28, 176, 198),     # cyan
    "whisk_abi": (34, 181, 115),    # emerald
    "whisk_engine": (228, 76, 98),  # coral red
    "pgsql": (68, 138, 244),        # cobalt
    "spacetimedb": (148, 99, 235),  # violet
    "lock_sched": (239, 68, 68),    # crimson
    "kernel": (110, 125, 145),      # slate
    "other": (164, 132, 96),        # bronze
}


def frame_color(frame: str) -> str:
    sub = classify_subsystem(frame)
    r, g, b = SUBSYSTEM_COLORS[sub]
    h = 2166136261
    for ch in frame.encode("utf-8", errors="ignore"):
        h = ((h ^ ch) * 16777619) & 0xFFFFFFFF
    jitter = (h % 29) - 14
    rr = max(20, min(248, r + jitter))
    gg = max(20, min(248, g + jitter // 2))
    bb = max(20, min(248, b - jitter // 2))
    return f"rgb({rr},{gg},{bb})"


def collapse_perf_script(lines) -> Dict[str, int]:
    counts: Dict[str, int] = defaultdict(int)
    cur_comm = None
    cur_frames: List[str] = []

    def flush():
        nonlocal cur_comm, cur_frames
        if cur_comm is not None:
            if cur_frames:
                stack = [cur_comm] + list(reversed(cur_frames))
            else:
                stack = [cur_comm, "[unknown]"]
            counts[";".join(stack)] += 1
        cur_comm = None
        cur_frames = []

    for raw in lines:
        line = raw.rstrip("\r\n")
        if not line.strip():
            flush()
            continue
        if not line[0].isspace():
            m = HEADER_RE.match(line)
            if m:
                flush()
                cur_comm = m.group(1).strip().replace(";", "_")
            continue
        fm = FRAME_RE.match(line)
        if fm and cur_comm is not None:
            sym = clean_symbol(fm.group(1))
            dso = fm.group(2).strip().rsplit("/", 1)[-1]
            tag = f"{sym} [{dso}]" if dso and dso not in sym else sym
            cur_frames.append(tag.replace(";", ":"))
        elif cur_comm is not None:
            stripped = line.strip()
            if stripped:
                cur_frames.append(clean_symbol(stripped).replace(";", ":"))

    flush()
    return counts


def write_folded(counts: Dict[str, int], out_path: str) -> None:
    items = sorted(counts.items(), key=lambda kv: (-kv[1], kv[0]))
    with open(out_path, "w", encoding="utf-8") as f:
        for stack, cnt in items:
            f.write(f"{stack} {cnt}\n")


def read_folded(in_path: str) -> Dict[str, int]:
    counts: Dict[str, int] = defaultdict(int)
    with open(in_path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            parts = line.rsplit(" ", 1)
            if len(parts) != 2:
                continue
            counts[parts[0]] += int(parts[1])
    return counts


def render_svg(counts: Dict[str, int], title: str, svg_out: str, min_width_pct: float = 0.1) -> None:
    total = sum(counts.values())
    if total <= 0:
        with open(svg_out, "w", encoding="utf-8") as f:
            f.write(
                f'<svg xmlns="http://www.w3.org/2000/svg" width="1200" height="80">'
                f'<rect width="1200" height="80" fill="#0f172a"/>'
                f'<text x="20" y="45" fill="#e2e8f0" font-family="monospace" font-size="14">'
                f'{html.escape(title)}: no samples captured</text></svg>\n'
            )
        return

    # Merge adjacent identical frames at each depth level sorted alphabetically cleanly
    # Structure: level -> list of (start_count, width_count, frame_name)
    root_children: Dict[str, dict] = {}

    def insert_path(node: dict, frames: List[str], val: int):
        if not frames:
            return
        head = frames[0]
        child = node.setdefault(head, {"val": 0, "children": {}})
        child["val"] += val
        insert_path(child["children"], frames[1:], val)

    for stack, cnt in counts.items():
        insert_path(root_children, stack.split(";"), cnt)

    rects: List[Tuple[int, int, int, str]] = []  # (depth, x_count, w_count, name)
    max_depth = 0

    def flatten(node: dict, depth: int, x_off: int):
        nonlocal max_depth
        if depth > max_depth and node:
            max_depth = depth
        cur_x = x_off
        for name in sorted(node.keys()):
            entry = node[name]
            w = entry["val"]
            if (100.0 * w / total) >= min_width_pct:
                rects.append((depth, cur_x, w, name))
                flatten(entry["children"], depth + 1, cur_x)
            cur_x += w

    flatten(root_children, 1, 0)
    rects.append((0, 0, total, f"all ({total} samples)"))

    svg_w = 1200
    x_pad = 12
    usable_w = svg_w - 2 * x_pad
    frame_h = 17
    top_margin = 48
    bottom_margin = 40
    svg_h = top_margin + (max_depth + 2) * frame_h + bottom_margin

    out: List[str] = [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {svg_w} {svg_h}" '
        f'width="100%" style="background:#0b1120;border-radius:8px;font-family:ui-monospace,SFMono-Regular,Menlo,monospace">',
        '<style>',
        '.fg-rect { stroke:#0b1120; stroke-width:0.6; cursor:pointer; }',
        '.fg-rect:hover { opacity:0.86; stroke:#f8fafc; stroke-width:1.1; }',
        '.fg-lbl { fill:#0f172a; font-size:10.5px; pointer-events:none; font-weight:600; }',
        '</style>',
        f'<text x="16" y="24" fill="#f1f5f9" font-size="14" font-weight="700">{html.escape(title)}</text>',
        '<text x="16" y="40" fill="#94a3b8" font-size="11">Legend: '
        '<tspan fill="#ea9a2a">■ SQLite</tspan>  '
        '<tspan fill="#1cb0c6">■ Wasmtime</tspan>  '
        '<tspan fill="#22b573">■ Host ABI</tspan>  '
        '<tspan fill="#e44c62">■ Engine/WAL/Mutex</tspan>  '
        '<tspan fill="#448af4">■ Postgres</tspan>  '
        '<tspan fill="#9463eb">■ SpacetimeDB</tspan>  '
        '<tspan fill="#6e7d91">■ Kernel</tspan> — Hover frame for exact %</text>',
        '<g id="fg-frames">',
    ]

    for depth, xc, wc, name in rects:
        x_px = x_pad + (xc / total) * usable_w
        w_px = (wc / total) * usable_w
        if w_px < 0.7:
            continue
        y_px = top_margin + (max_depth - depth) * frame_h
        pct = 100.0 * wc / total
        color = "#475569" if depth == 0 else frame_color(name)
        esc_name = html.escape(name, quote=True)
        tip = f"{esc_name} — {wc} samples ({pct:.2f}%)"
        max_chars = int((w_px - 6) / 6.3)
        lbl = ""
        if max_chars >= 4:
            raw_lbl = name if len(name) <= max_chars else name[: max_chars - 2] + ".."
            lbl = html.escape(raw_lbl)
        out.append(
            f'<g class="fg-frame" onmouseover="var s=this.ownerSVGElement.getElementById(\'fg-status\');if(s)s.textContent=this.getAttribute(\'data-tip\');" data-tip="{tip}">'
            f'<rect class="fg-rect" x="{x_px:.2f}" y="{y_px:.1f}" width="{w_px:.2f}" height="{frame_h - 1}" rx="1.5" fill="{color}">'
            f'<title>{tip}</title></rect>'
        )
        if lbl:
            out.append(f'<text class="fg-lbl" x="{x_px + 3:.2f}" y="{y_px + 12:.1f}">{lbl}</text>')
        out.append("</g>")

    status_y = svg_h - 14
    out.append("</g>")
    out.append(
        f'<text id="fg-status" x="16" y="{status_y}" fill="#cbd5e1" font-size="11.5">'
        f'Total samples: {total:,} | Hover any bar to inspect full symbol &amp; percentage</text>'
    )
    out.append("</svg>\n")

    with open(svg_out, "w", encoding="utf-8") as f:
        f.write("\n".join(out))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--script-in", help="Optional perf script file (default stdin if --collapse-only)")
    ap.add_argument("--folded-in", help="Pre-collapsed .folded file")
    ap.add_argument("--collapse-only", action="store_true")
    ap.add_argument("-o", "--folded-out", help="Output .folded file path")
    ap.add_argument("--svg-out", help="Output .svg flamegraph file path")
    ap.add_argument("--title", default="CPU Flamegraph")
    ap.add_argument("--min-width-pct", type=float, default=0.1)
    args = ap.parse_args()

    if args.folded_in:
        counts = read_folded(args.folded_in)
    else:
        if args.script_in:
            with open(args.script_in, "r", encoding="utf-8", errors="replace") as f:
                counts = collapse_perf_script(f)
        else:
            counts = collapse_perf_script(sys.stdin)

    if args.folded_out:
        write_folded(counts, args.folded_out)
    if args.svg_out and not args.collapse_only:
        render_svg(counts, args.title, args.svg_out, args.min_width_pct)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
