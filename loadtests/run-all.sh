#!/usr/bin/env bash
# Orchestrates Tier 1 (>RAM 2.5 GiB, 0 swap) and Tier 2 (head-to-head 6.0 GiB, 0 swap) benchmarks across VMs.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/orch-common.sh
source "${SCRIPT_DIR}/scripts/orch-common.sh"

TIERS="${TIERS:-gt_ram head_to_head}"
ENGINES="${ENGINES:-whiskdb pgsql_2tier pgsql_plpgsql spacetimedb}"
SCENARIOS="${SCENARIOS:-flash_sale analytics marketplace}"
WARMUP_SEC="${WARMUP_SEC:-15}"
STEADY_SEC="${STEADY_SEC:-45}"
KEEP_VMS="${KEEP_VMS:-0}"

RES_DIR="${LOADTESTS_DIR}/results"
mkdir -p "${RES_DIR}/raw" "${RES_DIR}/tier1_capacity" \
         "${RES_DIR}/logs/k6" "${RES_DIR}/logs/resources" \
         "${RES_DIR}/logs/db" "${RES_DIR}/logs/vm" \
         "${RES_DIR}/logs/seed" "${RES_DIR}/logs/pg_stats"

detect_ssh_and_tf
ensure_local_artifacts

cleanup() {
  if [ "$KEEP_VMS" != "1" ]; then
    tf_destroy_vms
  else
    echo "==> KEEP_VMS=1: preserving active VMs"
  fi
}
trap cleanup EXIT

declare -A SMOKE_DONE

run_single_case() {
  local tier="$1" scenario="$2" engine="$3" dur="$4" vus="$5"
  local run_id="${tier}__${scenario}__${engine}__${dur}__c${vus}"
  echo ""
  echo "=================================================================="
  echo " RUN: ${run_id} (warmup=${WARMUP_SEC}s steady=${STEADY_SEC}s)"
  echo "=================================================================="

  local conf_rc=0
  set +e
  vm_ssh "$DB_IP" "bash /tmp/bench-scripts/provision-db.sh configure '${engine}' '${dur}' '${scenario}' '${tier}'"
  conf_rc=$?
  set -e

  if [ "$conf_rc" -eq 42 ]; then
    echo "==> [Tier 1 Capacity Wall] ${run_id} hit memory/OOM limit during seed/init (exit 42)."
    vm_scp_from "$DB_IP" "/tmp/seed_metrics.json" "${RES_DIR}/logs/seed/${run_id}.json" || true
    vm_scp_from "$DB_IP" "/tmp/db-engine.log" "${RES_DIR}/logs/db/${run_id}.log" || true
    vm_scp_from "$DB_IP" "/tmp/oom_dmesg.txt" "${RES_DIR}/logs/db/${run_id}.oom_dmesg.txt" || true
    python3 - "$tier" "$scenario" "$engine" "$dur" "$vus" "${RES_DIR}/logs/seed/${run_id}.json" "${RES_DIR}/tier1_capacity/${run_id}.json" <<'PY'
import json, sys
tier, scen, eng, dur, vus, seed_p, out_p = sys.argv[1:8]
seed = {}
try:
    with open(seed_p) as f: seed = json.load(f)
except OSError:
    pass
rec = {
    "run_id": f"{tier}__{scen}__{eng}__{dur}__c{vus}",
    "tier": tier, "scenario": scen, "engine": eng, "durability": dur, "vus": int(vus),
    "phase": "seed",
    "completed": False,
    "status": seed.get("status", "oom_during_seed"),
    "rows_ingested": seed.get("rows_ingested", 0),
    "target_rows": seed.get("target_rows", 0),
    "pct_ingested": seed.get("pct_ingested", 0.0),
    "peak_pss_mb": seed.get("peak_pss_mb", 0.0),
    "disk_bytes": seed.get("disk_bytes", 0),
    "error_message": seed.get("error_message", "exit 42"),
}
with open(out_p, "w") as f:
    json.dump(rec, f, indent=2)
PY
    return 0
  elif [ "$conf_rc" -ne 0 ]; then
    echo "ERROR: configure failed for ${run_id} with exit code ${conf_rc}" >&2
    vm_scp_from "$DB_IP" "/tmp/db-engine.log" "${RES_DIR}/logs/db/${run_id}.failed.log" || true
    exit "$conf_rc"
  fi

  vm_scp_from "$DB_IP" "/tmp/seed_metrics.json" "${RES_DIR}/logs/seed/${run_id}.json"
  vm_scp_from "$DB_IP" "/tmp/vm_sysinfo.json" "${RES_DIR}/logs/vm/${run_id}.json"

  local stdb_token=""
  local stdb_confirmed="true"
  if [ "$engine" = "spacetimedb" ]; then
    stdb_token="$(vm_ssh "$DB_IP" "cat /tmp/stdb_token.txt")"
    if [ "$dur" = "inmemory" ]; then
      stdb_confirmed="false"
    fi
  fi

  # Smoke verification once per (scenario, engine) on first healthy configure
  local smoke_key="${scenario}__${engine}"
  if [ -z "${SMOKE_DONE[$smoke_key]:-}" ]; then
    echo "==> Running payload parity smoke check for ${smoke_key}..."
    vm_ssh "$K6_IP" "ENGINE='${engine}' SCENARIO='${scenario}' DB_HOST='${DB_IP}' STDB_TOKEN='${stdb_token}' STDB_CONFIRMED='${stdb_confirmed}' /tmp/k6-custom run /tmp/bench-k6/smoke_verify.js"
    SMOKE_DONE[$smoke_key]=1
  fi

  local proc_re
  proc_re="$(proc_regex_for_engine "$engine")"
  vm_ssh "$DB_IP" "rm -f /tmp/res.csv /tmp/mon.pid; nohup bash /tmp/bench-scripts/monitor-resources.sh /tmp/res.csv '${proc_re}' >/dev/null 2>&1 & echo \$! > /tmp/mon.pid"

  local k6_file
  k6_file="$(scenario_k6_file "$scenario")"
  local k6_rc=0
  set +e
  vm_ssh "$K6_IP" \
    "ENGINE='${engine}' SCENARIO='${scenario}' DB_HOST='${DB_IP}' VUS='${vus}' WARMUP_SEC='${WARMUP_SEC}' STEADY_SEC='${STEADY_SEC}' STDB_TOKEN='${stdb_token}' STDB_CONFIRMED='${stdb_confirmed}' /tmp/k6-custom run --summary-export '/tmp/bench-results/${run_id}.json' '/tmp/bench-k6/${k6_file}'" \
    > "${RES_DIR}/logs/k6/${run_id}.log" 2>&1
  k6_rc=$?
  set -e

  vm_ssh "$DB_IP" 'if [ -f /tmp/mon.pid ]; then kill -TERM "$(cat /tmp/mon.pid)" 2>/dev/null || true; sleep 0.5; fi'
  vm_scp_from "$DB_IP" "/tmp/res.csv" "${RES_DIR}/logs/resources/${run_id}.csv" || true
  vm_scp_from "$DB_IP" "/tmp/db-engine.log" "${RES_DIR}/logs/db/${run_id}.log" || true
  if [ "$engine" = "pgsql_2tier" ] || [ "$engine" = "pgsql_plpgsql" ]; then
    collect_pg_stats "${RES_DIR}/logs/pg_stats/${run_id}.json"
  fi

  if [ -s "${RES_DIR}/logs/k6/${run_id}.log" ]; then
    tail -n 15 "${RES_DIR}/logs/k6/${run_id}.log" || true
  fi

  # Check if Tier 1 died mid-benchmark due to VM OOM
  if [ "$tier" = "gt_ram" ]; then
    local oom_lines=""
    oom_lines="$(vm_ssh "$DB_IP" "dmesg -T 2>/dev/null | grep -iE 'oom|killed' | tail -n 10 || true")"
    if [ "$k6_rc" -ne 0 ] || [ -n "$oom_lines" ]; then
      if [ -n "$oom_lines" ]; then
        printf "%s\n" "$oom_lines" > "${RES_DIR}/logs/db/${run_id}.oom_dmesg.txt"
      fi
    fi
    if [ "$k6_rc" -eq 0 ] && [ -z "$oom_lines" ]; then
      vm_scp_from "$K6_IP" "/tmp/bench-results/${run_id}.json" "${RES_DIR}/raw/${run_id}.json"
    fi
    python3 - "$tier" "$scenario" "$engine" "$dur" "$vus" "$k6_rc" "$oom_lines" "${RES_DIR}/logs/seed/${run_id}.json" "${RES_DIR}/tier1_capacity/${run_id}.json" <<'PY'
import json, sys
tier, scen, eng, dur, vus, k6_rc, oom_lines, seed_p, out_p = sys.argv[1:10]
with open(seed_p) as f: seed = json.load(f)
completed = (int(k6_rc) == 0 and not oom_lines.strip())
rec = {
    "run_id": f"{tier}__{scen}__{eng}__{dur}__c{vus}",
    "tier": tier, "scenario": scen, "engine": eng, "durability": dur, "vus": int(vus),
    "phase": "steady" if completed else "runtime_oom",
    "completed": completed,
    "status": "completed" if completed else "oom_during_run",
    "rows_ingested": seed.get("rows_ingested", 0),
    "target_rows": seed.get("target_rows", 0),
    "pct_ingested": seed.get("pct_ingested", 0.0),
    "peak_pss_mb": seed.get("peak_pss_mb", 0.0),
    "disk_bytes": seed.get("disk_bytes", 0),
    "oom_dmesg": oom_lines.strip(),
}
with open(out_p, "w") as f:
    json.dump(rec, f, indent=2)
PY
  else
    if [ "$k6_rc" -ne 0 ]; then
      echo "ERROR: k6 exited ${k6_rc} on Tier 2 run ${run_id}" >&2
      exit "$k6_rc"
    fi
    vm_scp_from "$K6_IP" "/tmp/bench-results/${run_id}.json" "${RES_DIR}/raw/${run_id}.json"
  fi
}

echo "==> Benchmark Suite Config: TIERS=[${TIERS}] ENGINES=[${ENGINES}] SCENARIOS=[${SCENARIOS}]"

for tier in $TIERS; do
  if [ "$tier" = "gt_ram" ]; then
    tf_apply_vms 2560 4096
    upload_and_install_vms
    for scenario in $SCENARIOS; do
      for engine in $ENGINES; do
        run_single_case "gt_ram" "$scenario" "$engine" "durable" 32
      done
    done
    tf_destroy_vms
  elif [ "$tier" = "head_to_head" ]; then
    tf_apply_vms 6144 4096
    upload_and_install_vms
    for scenario in $SCENARIOS; do
      for engine in $ENGINES; do
        run_single_case "head_to_head" "$scenario" "$engine" "durable" 16
        run_single_case "head_to_head" "$scenario" "$engine" "durable" 64
        run_single_case "head_to_head" "$scenario" "$engine" "inmemory" 64
      done
    done
  else
    echo "Unknown tier: $tier" >&2
    exit 1
  fi
done

python3 - "$RES_DIR" "$TIERS" "$ENGINES" "$SCENARIOS" "$WARMUP_SEC" "$STEADY_SEC" <<'PY'
import glob, json, os, sys, time
res_dir, tiers, engines, scenarios, w, s = sys.argv[1:7]
meta = {
    "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    "tiers": tiers.split(),
    "engines": engines.split(),
    "scenarios": scenarios.split(),
    "warmup_sec": int(w),
    "steady_sec": int(s),
    "swap_policy": "zero_swap_enforced",
    "tier1_ram_mib": 2560,
    "tier2_ram_mib": 6144,
    "raw_runs": sorted(os.path.basename(p) for p in glob.glob(os.path.join(res_dir, "raw", "*.json"))),
    "tier1_capacity_records": sorted(os.path.basename(p) for p in glob.glob(os.path.join(res_dir, "tier1_capacity", "*.json"))),
}
with open(os.path.join(res_dir, "metadata.json"), "w") as f:
    json.dump(meta, f, indent=2)
print("Wrote metadata.json")
PY

echo "==> All benchmark runs completed!"
