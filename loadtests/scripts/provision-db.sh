#!/usr/bin/env bash
# Runs ON the target DB VM to install, reset, seed, and configure engines under strict zero-swap parity.
# Usage:
#   bash provision-db.sh install   <whiskdb|pgsql|spacetimedb>
#   bash provision-db.sh configure <whiskdb|pgsql_2tier|pgsql_plpgsql|spacetimedb> <durable|inmemory> <flash_sale|analytics|marketplace> <gt_ram|head_to_head> [--prof]
set -euo pipefail

ACTION="${1:?Usage: provision-db.sh <install|configure> ...}"
ENGINE="${2:?Missing engine}"
export DEBIAN_FRONTEND=noninteractive
BENCH_SCRIPTS="/tmp/bench-scripts"
WHISK_DATA="/var/lib/whiskdb-data"
STDB_DATA="/var/lib/stdb-data"

enforce_zero_swap() {
  sudo swapoff -a 2>/dev/null || true
  local swap_kb
  swap_kb="$(awk '/^SwapTotal:/ {print $2}' /proc/meminfo)"
  if [ "${swap_kb:-1}" -ne 0 ]; then
    echo "FATAL: SwapTotal is ${swap_kb} kB (expected 0 kB). Refusing benchmark run." >&2
    exit 99
  fi
}

assert_not_tmpfs() {
  local dir="$1"
  sudo mkdir -p "$dir"
  local fstype
  fstype="$(findmnt -n -o FSTYPE -T "$dir" 2>/dev/null || echo unknown)"
  if [ "$fstype" = "tmpfs" ] || [ "$fstype" = "ramfs" ] || [ "$fstype" = "unknown" ]; then
    echo "FATAL: ${dir} is mounted on '${fstype}', refusing non-persistent backing store." >&2
    exit 98
  fi
}

stop_all_engines() {
  pkill -x whiskdb 2>/dev/null || true
  pkill -x whiskdb-prof 2>/dev/null || true
  pkill -x pg-server 2>/dev/null || true
  pkill -f "spacetimedb-standalone" 2>/dev/null || true
  pkill -f "spacetime start" 2>/dev/null || true
  sudo systemctl stop postgresql 2>/dev/null || true
  sleep 0.6
  pkill -9 -x whiskdb whiskdb-prof pg-server 2>/dev/null || true
  pkill -9 -f "spacetimedb-standalone" 2>/dev/null || true
  sleep 0.3
}

write_sysinfo() {
  local engine="$1" dur="$2" scen="$3" tier="$4" data_dir="$5"
  python3 - "$engine" "$dur" "$scen" "$tier" "$data_dir" <<'PY' >/tmp/vm_sysinfo.json
import json, os, subprocess, sys
engine, dur, scen, tier, data_dir = sys.argv[1:6]
mem = {}
with open("/proc/meminfo") as f:
    for line in f:
        k, v = line.split(":", 1)
        mem[k.strip()] = int(v.strip().split()[0])
fstype = subprocess.check_output(["findmnt", "-n", "-o", "FSTYPE", "-T", data_dir], text=True).strip()
cpus = os.cpu_count() or 0
info = {
    "engine": engine,
    "durability": dur,
    "scenario": scen,
    "tier": tier,
    "mem_total_kb": mem.get("MemTotal", 0),
    "mem_total_mib": round(mem.get("MemTotal", 0) / 1024.0, 2),
    "swap_total_kb": mem.get("SwapTotal", -1),
    "vcpus": cpus,
    "data_dir": data_dir,
    "data_fstype": fstype,
}
print(json.dumps(info, indent=2))
PY
}

do_install() {
  enforce_zero_swap
  sudo mkdir -p "$WHISK_DATA" "$STDB_DATA"
  sudo chown -R "$(whoami):$(whoami)" "$WHISK_DATA" "$STDB_DATA"

  case "$ENGINE" in
    whiskdb)
      echo "==> [DB VM] Installing WhiskDB deps (WITHOUT libsqlite3-dev so SQLite amalgamation builds with symbols)..."
      sudo apt-get update -qq
      sudo apt-get install -y -qq --no-install-recommends \
        ca-certificates cmake curl g++ git libasio-dev ninja-build python3 tar xz-utils unzip

      WASMTIME_VERSION="v50.0.1"
      if [ ! -d /opt/wasmtime/lib ]; then
        echo "==> [DB VM] Installing Wasmtime ${WASMTIME_VERSION}..."
        sudo mkdir -p /opt/wasmtime
        curl -fsSL "https://github.com/bytecodealliance/wasmtime/releases/download/${WASMTIME_VERSION}/wasmtime-${WASMTIME_VERSION}-x86_64-linux-c-api.tar.xz" \
          | sudo tar -xJ --strip-components=1 -C /opt/wasmtime
        echo "/opt/wasmtime/lib" | sudo tee /etc/ld.so.conf.d/wasmtime.conf >/dev/null
        sudo ldconfig
      fi

      cd /tmp/whiskdb-src
      echo "==> [DB VM] Building WhiskDB (Release)..."
      cmake -S . -B build/release -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DWASMTIME_ROOT=/opt/wasmtime
      cmake --build build/release --target whiskdb whisk -j"$(nproc)"
      sudo cp build/release/whiskdb build/release/whisk /usr/local/bin/

      echo "==> [DB VM] Building WhiskDB (RelWithDebInfo + full SQLite symbols -> whiskdb-prof)..."
      cmake -S . -B build/prof -G Ninja \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DCMAKE_C_FLAGS="-O3 -g3 -fno-omit-frame-pointer -fno-optimize-sibling-calls" \
        -DCMAKE_CXX_FLAGS="-O3 -g3 -fno-omit-frame-pointer -fno-optimize-sibling-calls" \
        -DWASMTIME_ROOT=/opt/wasmtime
      cmake --build build/prof --target whiskdb -j"$(nproc)"
      sudo cp build/prof/whiskdb /usr/local/bin/whiskdb-prof
      ;;

    pgsql)
      echo "==> [DB VM] Installing PostgreSQL..."
      sudo apt-get update -qq
      sudo apt-get install -y -qq --no-install-recommends postgresql postgresql-contrib curl python3
      PG_CONF_DIR="$(dirname "$(sudo -u postgres psql -t -P format=unaligned -c 'SHOW config_file;')")"
      for cidr in "192.168.0.0/16" "10.0.0.0/8" "127.0.0.1/32"; do
        if ! sudo grep -q "$cidr" "${PG_CONF_DIR}/pg_hba.conf"; then
          echo "host all all ${cidr} md5" | sudo tee -a "${PG_CONF_DIR}/pg_hba.conf" >/dev/null
        fi
      done
      sudo -u postgres psql -v ON_ERROR_STOP=1 <<'SQL'
DO $$
BEGIN
  IF NOT EXISTS (SELECT FROM pg_roles WHERE rolname = 'bench') THEN
    CREATE ROLE bench WITH LOGIN PASSWORD 'bench';
  END IF;
END
$$;
SQL
      chmod +x /tmp/pg-server
      psql --version
      ;;

    spacetimedb)
      echo "==> [DB VM] Installing SpacetimeDB 2.x..."
      sudo apt-get update -qq
      sudo apt-get install -y -qq --no-install-recommends ca-certificates curl jq python3
      curl -sSf https://install.spacetimedb.com | sh -s -- --yes
      export PATH="$HOME/.local/bin:$PATH"
      spacetime --version
      ;;

    *)
      echo "Unknown install engine: $ENGINE" >&2
      exit 1
      ;;
  esac
}

handle_seed_exit() {
  local rc="$1"
  if [ "$rc" -eq 42 ]; then
    echo "==> [DB VM] Seeder hit capacity/OOM wall (exit 42), capturing dmesg & stopping engine..." >&2
    dmesg -T 2>/dev/null | grep -iE "oom|killed|out of memory" | tail -n 20 > /tmp/oom_dmesg.txt || true
    stop_all_engines
    exit 42
  elif [ "$rc" -ne 0 ]; then
    echo "ERROR: Seeder failed unexpectedly with exit code ${rc}" >&2
    tail -n 50 /tmp/db-engine.log >&2 || true
    exit "$rc"
  fi
}

do_configure() {
  local dur="${3:?Missing durability (durable|inmemory)}"
  local scenario="${4:?Missing scenario (flash_sale|analytics|marketplace)}"
  local tier="${5:?Missing tier (gt_ram|head_to_head)}"
  local prof_flag="${6:-}"

  enforce_zero_swap
  stop_all_engines
  rm -f /tmp/seed_metrics.json /tmp/oom_dmesg.txt

  # Reclaim SSD space cleanly before preparing target engine
  sudo rm -rf "${WHISK_DATA:?}"/* "${STDB_DATA:?}"/*
  sudo mkdir -p "$WHISK_DATA" "$STDB_DATA"
  sudo chown -R "$(whoami):$(whoami)" "$WHISK_DATA" "$STDB_DATA"

  case "$ENGINE" in
    whiskdb)
      assert_not_tmpfs "$WHISK_DATA"
      local bin="/usr/local/bin/whiskdb"
      if [ "$prof_flag" = "--prof" ] && [ -x /usr/local/bin/whiskdb-prof ]; then
        bin="/usr/local/bin/whiskdb-prof"
      fi
      local dur_mode="group_commit"
      if [ "$dur" = "inmemory" ]; then
        dur_mode="memory_only"
      fi
      # checkpoint_wal_records = 0 prevents sqlite3_serialize()'s 2x RAM spike on a 6 GiB VM
      cat > /tmp/whiskdb.toml <<EOF
[config]
host = "0.0.0.0"
port = 8080
data_dir = "${WHISK_DATA}"
durability_mode = "${dur_mode}"
wal_group_commit_ms = 1
checkpoint_wal_records = 0
wasm_max_fuel = 100000000
wasm_max_memory_mb = 64
EOF
      : > /tmp/db-engine.log
      echo "==> [DB VM] Starting ${bin} (tier=${tier}, dur=${dur_mode}, scenario=${scenario})..."
      nohup "$bin" --config /tmp/whiskdb.toml --io-threads 4 >/tmp/db-engine.log 2>&1 &

      local ready=0
      for _ in $(seq 1 40); do
        if /usr/local/bin/whisk --host 127.0.0.1 --port 8080 ping >/dev/null 2>&1; then
          ready=1
          break
        fi
        sleep 0.25
      done
      if [ "$ready" -ne 1 ]; then
        echo "ERROR: WhiskDB failed to start" >&2
        cat /tmp/db-engine.log >&2 || true
        exit 1
      fi

      set +e
      python3 "${BENCH_SCRIPTS}/seed-whiskdb.py" \
        --scenario "$scenario" \
        --host 127.0.0.1 \
        --port 8080 \
        --wasm-path "${BENCH_SCRIPTS}/whisk-wasms/${scenario}_whisk.wasm" \
        --data-dir "$WHISK_DATA" \
        --metrics-out /tmp/seed_metrics.json
      rc=$?
      set -e
      handle_seed_exit "$rc"
      write_sysinfo "$ENGINE" "$dur" "$scenario" "$tier" "$WHISK_DATA"
      ;;

    pgsql_2tier|pgsql_plpgsql)
      PG_DATA_DIR="$(sudo -u postgres bash -c 'ls -d /var/lib/postgresql/*/main | head -n1')"
      assert_not_tmpfs "${PG_DATA_DIR:-/var/lib/postgresql}"
      # Point PG conf path deterministically without starting PG first
      PG_CONF_DIR="$(ls -d /etc/postgresql/*/main | head -n1)"
      local sb="1536MB" ecs="4608MB" wm="16MB"
      if [ "$tier" = "gt_ram" ]; then
        sb="640MB"; ecs="1792MB"; wm="8MB"
      fi
      local fsync_val="on" sync_val="on" fpw_val="on" cdelay="1000" csib="2"
      if [ "$dur" = "inmemory" ]; then
        fsync_val="off"; sync_val="off"; fpw_val="off"; cdelay="0"; csib="0"
      fi

      sudo tee "${PG_CONF_DIR}/conf.d/99-bench.conf" >/dev/null <<EOF
listen_addresses = '*'
max_connections = 200
shared_buffers = ${sb}
effective_cache_size = ${ecs}
work_mem = ${wm}
wal_buffers = 32MB
max_wal_size = 4GB
fsync = ${fsync_val}
synchronous_commit = ${sync_val}
full_page_writes = ${fpw_val}
commit_delay = ${cdelay}
commit_siblings = ${csib}
checkpoint_completion_target = 0.9
shared_preload_libraries = 'pg_stat_statements'
track_io_timing = on
EOF
      echo "==> [DB VM] Restarting PostgreSQL (tier=${tier}, dur=${dur}, sb=${sb}, scenario=${scenario})..."
      sudo systemctl start postgresql

      sudo -u postgres psql -v ON_ERROR_STOP=1 <<'SQL'
SELECT pg_terminate_backend(pid) FROM pg_stat_activity WHERE datname = 'bench' AND pid <> pg_backend_pid();
DROP DATABASE IF EXISTS bench;
CREATE DATABASE bench OWNER bench;
SQL
      sudo -u postgres psql -d bench -v ON_ERROR_STOP=1 -c "CREATE EXTENSION IF NOT EXISTS pg_stat_statements;" >/dev/null
      PGPASSWORD=bench psql -h 127.0.0.1 -U bench -d bench -v ON_ERROR_STOP=1 \
        -f "${BENCH_SCRIPTS}/pgsql-schemas/${scenario}_schema.sql" >/dev/null

      set +e
      python3 "${BENCH_SCRIPTS}/seed-pgsql.py" \
        --scenario "$scenario" \
        --host 127.0.0.1 \
        --port 5432 \
        --user bench \
        --password bench \
        --db bench \
        --metrics-out /tmp/seed_metrics.json
      rc=$?
      set -e
      handle_seed_exit "$rc"

      sudo -u postgres psql -d bench -v ON_ERROR_STOP=1 -c "SELECT pg_stat_statements_reset(); SELECT pg_stat_reset_shared('io'); SELECT pg_stat_reset();" >/dev/null 2>&1 || true

      : > /tmp/db-engine.log
      if [ "$ENGINE" = "pgsql_2tier" ]; then
        echo "==> [DB VM] Starting Go PG server on :8090..."
        nohup env DATABASE_URL="postgres://bench:bench@127.0.0.1:5432/bench?sslmode=disable" LISTEN_ADDR=":8090" \
          /tmp/pg-server >/tmp/db-engine.log 2>&1 &
        local ready=0
        for _ in $(seq 1 30); do
          if curl -fsS http://127.0.0.1:8090/health >/dev/null 2>&1; then
            ready=1; break
          fi
          sleep 0.25
        done
        if [ "$ready" -ne 1 ]; then
          echo "ERROR: pg-server failed to start" >&2
          cat /tmp/db-engine.log >&2 || true
          exit 1
        fi
      fi
      write_sysinfo "$ENGINE" "$dur" "$scenario" "$tier" "$PG_DATA_DIR"
      ;;

    spacetimedb)
      export PATH="$HOME/.local/bin:$PATH"
      assert_not_tmpfs "$STDB_DATA"
      : > /tmp/db-engine.log

      if [ "$dur" = "inmemory" ]; then
        echo "==> [DB VM] Starting SpacetimeDB in-memory (tier=${tier}, scenario=${scenario})..."
        nohup env RUST_LOG=error spacetime start --in-memory --listen-addr 0.0.0.0:3000 >/tmp/db-engine.log 2>&1 &
      else
        cat > "${STDB_DATA}/config.toml" <<'EOF'
[commitlog]
offset-index-require-segment-fsync = true
EOF
        echo "==> [DB VM] Starting SpacetimeDB durable with fsync commitlog in ${STDB_DATA}..."
        nohup env RUST_LOG=error spacetime start --data-dir "$STDB_DATA" --listen-addr 0.0.0.0:3000 >/tmp/db-engine.log 2>&1 &
      fi

      local ready=0
      for _ in $(seq 1 40); do
        if curl -fsS http://127.0.0.1:3000/v1/ping >/dev/null 2>&1; then
          ready=1; break
        fi
        sleep 0.5
      done
      if [ "$ready" -ne 1 ]; then
        echo "ERROR: SpacetimeDB failed to start" >&2
        cat /tmp/db-engine.log >&2 || true
        exit 1
      fi

      echo "==> [DB VM] Publishing SpacetimeDB module ${scenario}.wasm as 'bench'..."
      spacetime publish --bin-path "${BENCH_SCRIPTS}/stdb-wasms/${scenario}.wasm" \
        --server http://127.0.0.1:3000 \
        --anonymous \
        --delete-data=always \
        --yes \
        bench

      TOKEN="$(curl -fsS -X POST http://127.0.0.1:3000/v1/identity | jq -r '.token')"
      if [ -z "$TOKEN" ] || [ "$TOKEN" = "null" ]; then
        echo "ERROR: Failed to mint SpacetimeDB Bearer token" >&2
        exit 1
      fi
      printf "%s" "$TOKEN" > /tmp/stdb_token.txt

      set +e
      python3 "${BENCH_SCRIPTS}/seed-spacetimedb.py" \
        --scenario "$scenario" \
        --url "http://127.0.0.1:3000/v1/database/bench" \
        --token-file /tmp/stdb_token.txt \
        --data-dir "$STDB_DATA" \
        --metrics-out /tmp/seed_metrics.json
      rc=$?
      set -e
      handle_seed_exit "$rc"
      write_sysinfo "$ENGINE" "$dur" "$scenario" "$tier" "$STDB_DATA"
      ;;

    *)
      echo "Unknown configure engine: $ENGINE" >&2
      exit 1
      ;;
  esac

  # Drop OS page cache before steady-state benchmark so disk paging reflects real working-set behavior
  sync
  echo 3 | sudo tee /proc/sys/vm/drop_caches >/dev/null
  echo "==> [DB VM] ${ENGINE} (${tier}/${dur}/${scenario}) ready."
}

case "$ACTION" in
  install)   do_install ;;
  configure) do_configure "$@" ;;
  *) echo "Unknown action: $ACTION (expected install|configure)" >&2; exit 1 ;;
esac
