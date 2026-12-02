#!/usr/bin/env bash
# Shared orchestration helpers for run-all.sh and run-profiling.sh.

SCRIPTS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LOADTESTS_DIR="$(cd "${SCRIPTS_DIR}/.." && pwd)"
REPO_ROOT="$(cd "${LOADTESTS_DIR}/.." && pwd)"
TF_DIR="${LOADTESTS_DIR}/terraform"

export PATH="/home/rashid/.local/go/bin:$HOME/.local/go/bin:$HOME/.cargo/bin:$HOME/.local/bin:$PATH"

detect_ssh_and_tf() {
  if [ -z "${SSH_KEY:-}" ]; then
    for cand in "$HOME/.ssh/debian" "$HOME/.ssh/id_ed25519" "$HOME/.ssh/id_rsa"; do
      if [ -f "$cand" ]; then
        SSH_KEY="$cand"
        break
      fi
    done
  fi
  export SSH_KEY="${SSH_KEY:?Set SSH_KEY or ensure ~/.ssh/debian or ~/.ssh/id_ed25519 exists}"

  if [ -z "${TF_VAR_ssh_pubkey_path:-}" ]; then
    if [ -f "${SSH_KEY}.pub" ]; then
      export TF_VAR_ssh_pubkey_path="${SSH_KEY}.pub"
    elif [ -f "$HOME/.ssh/id_ed25519.pub" ]; then
      export TF_VAR_ssh_pubkey_path="$HOME/.ssh/id_ed25519.pub"
    fi
  fi

  if [ -z "${TF_VAR_libvirt_uri:-}" ]; then
    if ssh -o BatchMode=yes -o ConnectTimeout=5 -o StrictHostKeyChecking=no root@debian true 2>/dev/null; then
      export TF_VAR_libvirt_uri="qemu+ssh://root@debian/system"
    else
      export TF_VAR_libvirt_uri="${LIBVIRT_DEFAULT_URI:-qemu:///system}"
    fi
  fi

  SSH_OPTS=(
    -i "$SSH_KEY"
    -o StrictHostKeyChecking=no
    -o UserKnownHostsFile=/dev/null
    -o ConnectTimeout=10
    -o ServerAliveInterval=15
    -o ServerAliveCountMax=6
    -o LogLevel=ERROR
  )
  echo "==> SSH_KEY=${SSH_KEY} | TF_VAR_libvirt_uri=${TF_VAR_libvirt_uri}"
}

vm_ssh() {
  local ip="$1"
  shift
  ssh "${SSH_OPTS[@]}" "bench@${ip}" "$@"
}

vm_scp_to() {
  local src="$1" ip="$2" dst="$3"
  scp -r "${SSH_OPTS[@]}" "$src" "bench@${ip}:${dst}"
}

vm_scp_from() {
  local ip="$1" src="$2" dst="$3"
  scp -r "${SSH_OPTS[@]}" "bench@${ip}:${src}" "$dst"
}

ensure_local_artifacts() {
  if [ "${SKIP_BUILD:-0}" = "1" ]; then
    echo "==> SKIP_BUILD=1, using existing k6-custom, pg-server, and WASMs"
    return 0
  fi

  echo "==> [Build] Compiling k6-custom..."
  bash "${LOADTESTS_DIR}/k6-builder/build-k6.sh"

  echo "==> [Build] Compiling WhiskDB guest WASMs..."
  bash "${LOADTESTS_DIR}/workloads/whiskdb/build-wasms.sh"

  echo "==> [Build] Compiling SpacetimeDB WASMs..."
  bash "${LOADTESTS_DIR}/workloads/spacetimedb/build-stdb.sh"

  echo "==> [Build] Compiling PostgreSQL 2-tier Go server (linux/amd64)..."
  (
    cd "${LOADTESTS_DIR}/workloads/pgsql/server"
    go mod tidy
    go vet ./...
    CGO_ENABLED=0 GOOS=linux GOARCH=amd64 go build -o "${LOADTESTS_DIR}/workloads/pgsql/pg-server" .
  )
}

tf_destroy_vms() {
  echo "==> [Terraform] Destroying benchmark VMs..."
  (cd "$TF_DIR" && terraform destroy -auto-approve) || true
}

tf_apply_vms() {
  local db_ram_mb="$1"
  local k6_ram_mb="${2:-4096}"
  echo "==> [Terraform] Provisioning VMs (db_memory_mb=${db_ram_mb}, k6_memory_mb=${k6_ram_mb}, swap=0)..."
  (
    cd "$TF_DIR"
    terraform init -input=false >/dev/null
    terraform apply -auto-approve -input=false \
      -var="db_memory_mb=${db_ram_mb}" \
      -var="k6_memory_mb=${k6_ram_mb}"
  )
  read_tf_ips
  wait_for_vm_ready "$DB_IP" "db"
  wait_for_vm_ready "$K6_IP" "k6"
}

read_tf_ips() {
  local tf_json
  tf_json="$(cd "$TF_DIR" && terraform output -json)"
  DB_IP="$(python3 -c 'import json,sys; d=json.load(sys.stdin); print(d["db_ip"]["value"])' <<< "$tf_json")"
  K6_IP="$(python3 -c 'import json,sys; d=json.load(sys.stdin); print(d["k6_ip"]["value"])' <<< "$tf_json")"
  export DB_IP K6_IP
  echo "==> VMs ready: DB_IP=${DB_IP}, K6_IP=${K6_IP}"
}

wait_for_vm_ready() {
  local ip="$1" role="$2"
  echo "==> Waiting for ${role} VM (${ip}) cloud-init & zero-swap assertion..."
  local ok=0
  for _ in $(seq 1 90); do
    if vm_ssh "$ip" "test -f /tmp/cloud-init-done" 2>/dev/null; then
      ok=1
      break
    fi
    sleep 2
  done
  if [ "$ok" -ne 1 ]; then
    echo "ERROR: Timed out waiting for cloud-init on ${role} (${ip})" >&2
    exit 1
  fi
  vm_ssh "$ip" '
    sudo swapoff -a 2>/dev/null || true
    swap_kb=$(awk "/^SwapTotal:/ {print \$2}" /proc/meminfo)
    if [ "${swap_kb:-1}" -ne 0 ]; then
      echo "FATAL: SwapTotal=${swap_kb} kB on VM" >&2
      exit 99
    fi
    free -m
  '
}

upload_and_install_vms() {
  echo "==> Uploading WhiskDB source, binaries, WASMs, and scripts to DB_IP (${DB_IP})..."
  local tmp_tar="/tmp/whiskdb-src-$$.tar.gz"
  git -C "$REPO_ROOT" archive --format=tar.gz --prefix=whiskdb-src/ HEAD \
    ':(exclude)loadtests/results' ':(exclude)loadtests/terraform/.terraform' > "$tmp_tar"
  vm_scp_to "$tmp_tar" "$DB_IP" "/tmp/whiskdb-src.tar.gz"
  rm -f "$tmp_tar"

  vm_ssh "$DB_IP" '
    rm -rf /tmp/whiskdb-src /tmp/bench-scripts &&
    tar -xzf /tmp/whiskdb-src.tar.gz -C /tmp &&
    rm -f /tmp/whiskdb-src.tar.gz &&
    mkdir -p /tmp/bench-scripts/whisk-wasms /tmp/bench-scripts/stdb-wasms /tmp/bench-scripts/pgsql-schemas
  '

  vm_scp_to "${LOADTESTS_DIR}/workloads/pgsql/pg-server" "$DB_IP" "/tmp/pg-server"
  vm_scp_to "${LOADTESTS_DIR}/scripts/provision-db.sh" "$DB_IP" "/tmp/bench-scripts/provision-db.sh"
  vm_scp_to "${LOADTESTS_DIR}/scripts/monitor-resources.sh" "$DB_IP" "/tmp/bench-scripts/monitor-resources.sh"
  vm_scp_to "${LOADTESTS_DIR}/scripts/make-flamegraph.py" "$DB_IP" "/tmp/bench-scripts/make-flamegraph.py"
  vm_scp_to "${LOADTESTS_DIR}/scripts/seed_common.py" "$DB_IP" "/tmp/bench-scripts/seed_common.py"
  vm_scp_to "${LOADTESTS_DIR}/scripts/seed-pgsql.py" "$DB_IP" "/tmp/bench-scripts/seed-pgsql.py"
  vm_scp_to "${LOADTESTS_DIR}/scripts/seed-whiskdb.py" "$DB_IP" "/tmp/bench-scripts/seed-whiskdb.py"
  vm_scp_to "${LOADTESTS_DIR}/scripts/seed-spacetimedb.py" "$DB_IP" "/tmp/bench-scripts/seed-spacetimedb.py"
  vm_scp_to "${REPO_ROOT}/clients/python/whiskdb_client.py" "$DB_IP" "/tmp/bench-scripts/whiskdb_client.py"

  for sc in flash_sale analytics marketplace; do
    vm_scp_to "${LOADTESTS_DIR}/workloads/pgsql/${sc}_schema.sql" "$DB_IP" "/tmp/bench-scripts/pgsql-schemas/${sc}_schema.sql"
    vm_scp_to "${LOADTESTS_DIR}/workloads/whiskdb/${sc}_whisk.wasm" "$DB_IP" "/tmp/bench-scripts/whisk-wasms/${sc}_whisk.wasm"
    vm_scp_to "${LOADTESTS_DIR}/workloads/spacetimedb/${sc}.wasm" "$DB_IP" "/tmp/bench-scripts/stdb-wasms/${sc}.wasm"
  done

  vm_ssh "$DB_IP" "chmod +x /tmp/pg-server /tmp/bench-scripts/*.sh /tmp/bench-scripts/*.py"
  vm_ssh "$DB_IP" "bash /tmp/bench-scripts/provision-db.sh install whiskdb"
  vm_ssh "$DB_IP" "bash /tmp/bench-scripts/provision-db.sh install pgsql"
  vm_ssh "$DB_IP" "bash /tmp/bench-scripts/provision-db.sh install spacetimedb"

  echo "==> Uploading k6-custom & scenarios to K6_IP (${K6_IP})..."
  vm_ssh "$K6_IP" "mkdir -p /tmp/bench-k6/lib /tmp/bench-results"
  vm_scp_to "${LOADTESTS_DIR}/k6-builder/k6-custom" "$K6_IP" "/tmp/k6-custom"
  vm_scp_to "${LOADTESTS_DIR}/k6/lib/config.js" "$K6_IP" "/tmp/bench-k6/lib/config.js"
  for f in scenario1_flash_sale.js scenario2_analytics.js scenario3_marketplace.js smoke_verify.js; do
    vm_scp_to "${LOADTESTS_DIR}/k6/${f}" "$K6_IP" "/tmp/bench-k6/${f}"
  done
  vm_ssh "$K6_IP" "chmod +x /tmp/k6-custom"
}

scenario_k6_file() {
  case "$1" in
    flash_sale)  echo "scenario1_flash_sale.js" ;;
    analytics)   echo "scenario2_analytics.js" ;;
    marketplace) echo "scenario3_marketplace.js" ;;
    *) echo "Unknown scenario: $1" >&2; exit 1 ;;
  esac
}

proc_regex_for_engine() {
  case "$1" in
    whiskdb)       echo '^(whiskdb|whiskdb-prof)$' ;;
    pgsql_2tier)   echo '^(postgres|pg-server)$' ;;
    pgsql_plpgsql) echo '^postgres$' ;;
    spacetimedb)   echo '^(spacetimedb|spacetime)' ;;
    *) echo ".*" ;;
  esac
}

collect_pg_stats() {
  local out_file="$1"
  vm_ssh "$DB_IP" 'sudo -u postgres psql -d bench -t -A' <<'SQL' > "$out_file" || true
SELECT json_build_object(
  'database', (
    SELECT row_to_json(d) FROM (
      SELECT datname, numbackends, xact_commit, xact_rollback,
             blks_read, blks_hit, tup_returned, tup_fetched,
             tup_inserted, tup_updated, tup_deleted, conflicts,
             deadlocks, blk_read_time, blk_write_time
      FROM pg_stat_database WHERE datname = 'bench'
    ) d
  ),
  'stat_io', COALESCE((
    SELECT json_agg(row_to_json(io)) FROM (
      SELECT backend_type, object, context, reads, read_time, writes, write_time,
             extends, fsyncs, fsync_time, hits, evictions, reuses
      FROM pg_stat_io
      WHERE reads > 0 OR writes > 0 OR fsyncs > 0 OR hits > 0
      ORDER BY reads + writes DESC
    ) io
  ), '[]'::json),
  'top_statements', COALESCE((
    SELECT json_agg(row_to_json(s)) FROM (
      SELECT left(query, 180) AS query, calls, total_exec_time, mean_exec_time,
             rows, shared_blks_hit, shared_blks_read, shared_blks_dirtied, shared_blks_written,
             temp_blks_read, temp_blks_written
      FROM pg_stat_statements
      ORDER BY total_exec_time DESC
      LIMIT 20
    ) s
  ), '[]'::json)
)::text;
SQL
}
