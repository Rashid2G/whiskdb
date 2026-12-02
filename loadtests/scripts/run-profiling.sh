#!/usr/bin/env bash
# Deep sampling (perf cpu-clock @ 999 Hz DWARF) + off-CPU sched_switch + perf stat profiling
# across all 3 scenarios and all 4 engine modes on Tier 2 (6.0 GiB RAM, 0 swap).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/orch-common.sh
source "${SCRIPT_DIR}/orch-common.sh"

REUSE_VMS="${REUSE_VMS:-0}"
KEEP_VMS="${KEEP_VMS:-0}"
PROF_VUS="${PROF_VUS:-64}"
PROF_WARMUP="${PROF_WARMUP:-15}"
PROF_STEADY="${PROF_STEADY:-75}"

RES_DIR="${LOADTESTS_DIR}/results"
PROF_DIR="${RES_DIR}/profiling"
mkdir -p "$PROF_DIR"

detect_ssh_and_tf
ensure_local_artifacts

cleanup() {
  if [ "$KEEP_VMS" != "1" ]; then
    tf_destroy_vms
  else
    echo "==> KEEP_VMS=1: preserving profiling VMs"
  fi
}
trap cleanup EXIT

if [ "$REUSE_VMS" = "1" ]; then
  echo "==> REUSE_VMS=1: attaching to existing Tier 2 VMs..."
  read_tf_ips
  wait_for_vm_ready "$DB_IP" "db"
  wait_for_vm_ready "$K6_IP" "k6"
else
  tf_apply_vms 6144 4096
  upload_and_install_vms
fi

echo "==> [Profiling] Installing linux perf & enabling kernel symbols/sampling on DB_IP (${DB_IP})..."
vm_ssh "$DB_IP" '
  sudo apt-get update -qq
  sudo apt-get install -y -qq --no-install-recommends linux-tools-common linux-tools-generic "linux-tools-$(uname -r)" 2>/dev/null || \
    sudo apt-get install -y -qq --no-install-recommends linux-perf 2>/dev/null || true
  sudo sysctl -w kernel.perf_event_paranoid=-1 kernel.kptr_restrict=0 >/dev/null
  perf --version
'

profile_one() {
  local scenario="$1" engine="$2" dur="$3" vus="$4"
  local prof_id="${scenario}__${engine}__${dur}__c${vus}"
  echo ""
  echo "------------------------------------------------------------------"
  echo " PROFILING: ${prof_id}"
  echo "------------------------------------------------------------------"

  local prof_flag=""
  if [ "$engine" = "whiskdb" ]; then
    prof_flag="--prof"
  fi

  vm_ssh "$DB_IP" "bash /tmp/bench-scripts/provision-db.sh configure '${engine}' '${dur}' '${scenario}' 'head_to_head' '${prof_flag}'"

  local stdb_token=""
  local stdb_confirmed="true"
  if [ "$engine" = "spacetimedb" ]; then
    stdb_token="$(vm_ssh "$DB_IP" "cat /tmp/stdb_token.txt")"
    if [ "$dur" = "inmemory" ]; then
      stdb_confirmed="false"
    fi
  fi

  local proc_re k6_file
  proc_re="$(proc_regex_for_engine "$engine")"
  k6_file="$(scenario_k6_file "$scenario")"

  # Launch resource monitor & background steady-state k6 load
  vm_ssh "$DB_IP" "rm -f /tmp/prof_res.csv /tmp/mon_prof.pid; nohup bash /tmp/bench-scripts/monitor-resources.sh /tmp/prof_res.csv '${proc_re}' >/dev/null 2>&1 & echo \$! > /tmp/mon_prof.pid"

  vm_ssh "$K6_IP" \
    "ENGINE='${engine}' SCENARIO='${scenario}' DB_HOST='${DB_IP}' VUS='${vus}' WARMUP_SEC='${PROF_WARMUP}' STEADY_SEC='${PROF_STEADY}' STDB_TOKEN='${stdb_token}' STDB_CONFIRMED='${stdb_confirmed}' /tmp/k6-custom run --summary-export '/tmp/bench-results/prof_${prof_id}.json' '/tmp/bench-k6/${k6_file}'" \
    > "${PROF_DIR}/${prof_id}.k6.log" 2>&1 &
  local k6_bg_pid=$!

  # Allow full 15s warmup + 5s steady-state stabilization before sampling
  sleep $((PROF_WARMUP + 5))

  vm_ssh "$DB_IP" "bash -s" <<EOF
set -euo pipefail
PIDS=\$(pgrep -d, '${proc_re}' || true)
if [ -z "\$PIDS" ]; then
  echo "ERROR: No target PIDs matched '${proc_re}' for ${prof_id}" >&2
  exit 1
fi
echo "==> Sampling PIDs=[\$PIDS] for ${prof_id}..."

sudo rm -f /tmp/perf.data /tmp/perf-offcpu.data
sudo perf record -F 999 -e cpu-clock -p "\$PIDS" --call-graph dwarf,16384 -o /tmp/perf.data -- sleep 30

sudo perf report -i /tmp/perf.data --stdio -g graph,0.1,caller --percent-limit 0.05 > /tmp/${prof_id}.inclusive.perf.txt
sudo perf report -i /tmp/perf.data --stdio --no-children --sort dso,symbol --percent-limit 0.05 > /tmp/${prof_id}.exclusive.perf.txt
sudo perf script -i /tmp/perf.data | python3 /tmp/bench-scripts/make-flamegraph.py --collapse-only -o /tmp/${prof_id}.folded
sudo rm -f /tmp/perf.data

sudo perf stat -p "\$PIDS" \
  -e task-clock,context-switches,cpu-migrations,page-faults,minor-faults,major-faults,instructions,cycles,cache-misses,branches,branch-misses \
  -o /tmp/${prof_id}.stat.txt -- sleep 15 || true

sudo perf record -e sched:sched_switch -p "\$PIDS" --call-graph dwarf,16384 -o /tmp/perf-offcpu.data -- sleep 15 || true
if [ -f /tmp/perf-offcpu.data ]; then
  sudo perf report -i /tmp/perf-offcpu.data --stdio --no-children --sort dso,symbol --percent-limit 0.05 > /tmp/${prof_id}.offcpu.perf.txt || true
  sudo perf script -i /tmp/perf-offcpu.data | python3 /tmp/bench-scripts/make-flamegraph.py --collapse-only -o /tmp/${prof_id}.offcpu.folded || true
  sudo rm -f /tmp/perf-offcpu.data
fi
EOF

  wait "$k6_bg_pid" || true
  vm_ssh "$DB_IP" 'if [ -f /tmp/mon_prof.pid ]; then kill -TERM "$(cat /tmp/mon_prof.pid)" 2>/dev/null || true; sleep 0.5; fi'

  for ext in inclusive.perf.txt exclusive.perf.txt folded stat.txt offcpu.perf.txt offcpu.folded; do
    vm_scp_from "$DB_IP" "/tmp/${prof_id}.${ext}" "${PROF_DIR}/${prof_id}.${ext}" 2>/dev/null || true
  done
  vm_scp_from "$DB_IP" "/tmp/prof_res.csv" "${PROF_DIR}/${prof_id}.res.csv" || true
  vm_scp_from "$K6_IP" "/tmp/bench-results/prof_${prof_id}.json" "${PROF_DIR}/${prof_id}.k6.json" || true

  # Build interactive SVG flamegraphs locally right away
  if [ -s "${PROF_DIR}/${prof_id}.folded" ]; then
    python3 "${SCRIPTS_DIR}/make-flamegraph.py" \
      --folded-in "${PROF_DIR}/${prof_id}.folded" \
      --title "On-CPU Flamegraph: ${prof_id}" \
      --svg-out "${PROF_DIR}/${prof_id}.flamegraph.svg"
  fi
  if [ -s "${PROF_DIR}/${prof_id}.offcpu.folded" ]; then
    python3 "${SCRIPTS_DIR}/make-flamegraph.py" \
      --folded-in "${PROF_DIR}/${prof_id}.offcpu.folded" \
      --title "Off-CPU Wait Flamegraph: ${prof_id}" \
      --svg-out "${PROF_DIR}/${prof_id}.offcpu.svg"
  fi
}

# Durable 64-VU profiles across all 3 scenarios and 4 targets (12 profiles)
for scenario in flash_sale analytics marketplace; do
  for engine in whiskdb pgsql_plpgsql pgsql_2tier spacetimedb; do
    profile_one "$scenario" "$engine" "durable" "$PROF_VUS"
  done
done

# Additional WhiskDB inmemory profiles on flash_sale and analytics to isolate WAL cost from SQLite/Wasmtime CPU (2 profiles)
for scenario in flash_sale analytics; do
  profile_one "$scenario" "whiskdb" "inmemory" "$PROF_VUS"
done

echo "==> All 14 deep profiling passes complete! Outputs saved under ${PROF_DIR}."
