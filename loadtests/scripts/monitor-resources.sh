#!/usr/bin/env bash
# 1 Hz VM + engine resource monitor using exact /proc/<pid>/smaps_rollup PSS & root block device stats.
# Usage: bash monitor-resources.sh <output_csv> <proc_regex>
set -euo pipefail

OUT_CSV="${1:?Usage: monitor-resources.sh <output_csv> <proc_regex>}"
PROC_REGEX="${2:-^(whiskdb|postgres|pg-server|spacetimedb|spacetime)}"

ROOT_SRC="$(findmnt -n -o SOURCE / 2>/dev/null || echo "")"
ROOT_DEV=""
if [ -n "$ROOT_SRC" ]; then
  ROOT_DEV="$(lsblk -no PKNAME "$ROOT_SRC" 2>/dev/null | head -n1 || true)"
  if [ -z "$ROOT_DEV" ]; then
    ROOT_DEV="$(basename "$ROOT_SRC" | sed -E 's/p?[0-9]+$//')"
  fi
fi

exec python3 - "$OUT_CSV" "$PROC_REGEX" "$ROOT_DEV" <<'PY'
import os, re, signal, sys, time

out_csv, proc_re_str, root_dev = sys.argv[1:4]
proc_re = re.compile(proc_re_str)
running = True


def on_sig(_sig, _frm):
    global running
    running = False


signal.signal(signal.SIGTERM, on_sig)
signal.signal(signal.SIGINT, on_sig)


def read_cpu():
    with open("/proc/stat") as f:
        parts = [int(x) for x in f.readline().split()[1:]]
    # user, nice, system, idle, iowait, irq, softirq, steal
    total = sum(parts[:8])
    idle = parts[3] + parts[4]
    iowait = parts[4]
    return total, idle, iowait


def read_mem():
    kv = {}
    with open("/proc/meminfo") as f:
        for line in f:
            k, v = line.split(":", 1)
            kv[k.strip()] = int(v.strip().split()[0])
    total = kv.get("MemTotal", 0)
    avail = kv.get("MemAvailable", 0)
    cached = kv.get("Cached", 0) + kv.get("Buffers", 0)
    swap_used = max(0, kv.get("SwapTotal", 0) - kv.get("SwapFree", 0))
    used = max(0, total - avail)
    return used / 1024.0, avail / 1024.0, cached / 1024.0, swap_used / 1024.0


def read_pgmajfault():
    with open("/proc/vmstat") as f:
        for line in f:
            if line.startswith("pgmajfault "):
                return int(line.split()[1])
    return 0


def read_disk(dev_name):
    if not dev_name:
        return 0, 0, 0, 0
    with open("/proc/diskstats") as f:
        for line in f:
            cols = line.split()
            if len(cols) >= 14 and cols[2] == dev_name:
                return int(cols[3]), int(cols[5]), int(cols[7]), int(cols[9])
    return 0, 0, 0, 0


def read_db_mem():
    pss_kb = 0
    rss_kb = 0
    count = 0
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            with open(f"/proc/{entry}/comm") as f:
                comm = f.read().strip()
            if not proc_re.search(comm):
                continue
            count += 1
            with open(f"/proc/{entry}/smaps_rollup") as f:
                for line in f:
                    if line.startswith("Pss:"):
                        pss_kb += int(line.split()[1])
                    elif line.startswith("Rss:"):
                        rss_kb += int(line.split()[1])
        except OSError:
            continue
    return pss_kb / 1024.0, rss_kb / 1024.0, count


prev_t = time.monotonic()
prev_cpu = read_cpu()
prev_maj = read_pgmajfault()
prev_disk = read_disk(root_dev)

with open(out_csv, "w", encoding="utf-8", buffering=1) as out:
    out.write(
        "ts,cpu_pct,iowait_pct,vm_mem_used_mb,vm_mem_avail_mb,vm_cache_mb,swap_used_mb,"
        "db_pss_mb,db_rss_mb,db_proc_count,pgmajfault_s,disk_read_iops,disk_write_iops,disk_read_mbs,disk_write_mbs\n"
    )
    while running:
        time.sleep(1.0)
        if not running:
            break
        now_t = time.monotonic()
        dt = max(0.1, now_t - prev_t)
        cpu = read_cpu()
        maj = read_pgmajfault()
        disk = read_disk(root_dev)
        mem_used, mem_avail, cache_mb, swap_mb = read_mem()
        pss_mb, rss_mb, proc_cnt = read_db_mem()

        d_tot = max(1, cpu[0] - prev_cpu[0])
        d_idle = cpu[1] - prev_cpu[1]
        d_iow = cpu[2] - prev_cpu[2]
        cpu_pct = 100.0 * (d_tot - d_idle) / d_tot
        iow_pct = 100.0 * d_iow / d_tot

        maj_s = max(0, maj - prev_maj) / dt
        r_iops = max(0, disk[0] - prev_disk[0]) / dt
        w_iops = max(0, disk[2] - prev_disk[2]) / dt
        r_mbs = max(0, disk[1] - prev_disk[1]) * 512.0 / (dt * 1048576.0)
        w_mbs = max(0, disk[3] - prev_disk[3]) * 512.0 / (dt * 1048576.0)

        out.write(
            f"{int(time.time())},{cpu_pct:.2f},{iow_pct:.2f},{mem_used:.1f},{mem_avail:.1f},"
            f"{cache_mb:.1f},{swap_mb:.1f},{pss_mb:.1f},{rss_mb:.1f},{proc_cnt},"
            f"{maj_s:.2f},{r_iops:.1f},{w_iops:.1f},{r_mbs:.2f},{w_mbs:.2f}\n"
        )
        prev_t, prev_cpu, prev_maj, prev_disk = now_t, cpu, maj, disk
PY
