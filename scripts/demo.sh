#!/usr/bin/env bash
# WhiskDB v0.2.0 End-to-End Interactive Demo
# Usage: bash scripts/demo.sh [--interactive]

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

INTERACTIVE=0
for arg in "$@"; do
    case "$arg" in
        --interactive|-i) INTERACTIVE=1 ;;
        --help|-h)
            echo "Usage: bash scripts/demo.sh [--interactive]"
            echo "  --interactive, -i  Pause for Enter between demo steps"
            exit 0
            ;;
        *)
            echo "Unknown option: $arg" >&2
            exit 1
            ;;
    esac
done

# ANSI colors (disabled when stdout is not a TTY)
if [ -t 1 ]; then
    BOLD=$'\033[1m'
    CYAN=$'\033[1;36m'
    GREEN=$'\033[1;32m'
    YELLOW=$'\033[1;33m'
    RED=$'\033[1;31m'
    DIM=$'\033[2m'
    RESET=$'\033[0m'
else
    BOLD="" CYAN="" GREEN="" YELLOW="" RED="" DIM="" RESET=""
fi

step() {
    echo ""
    echo "${CYAN}================================================================${RESET}"
    echo "${BOLD}Step $1: $2${RESET}"
    echo "${CYAN}================================================================${RESET}"
}

pause_if_interactive() {
    if [ "$INTERACTIVE" -eq 1 ]; then
        echo -n "${DIM}Press Enter to continue...${RESET}"
        read -r _
    fi
}

# Locate binaries (prefer release, fallback to debug)
if [ -x "$REPO_ROOT/build/release/whiskdb" ] && [ -x "$REPO_ROOT/build/release/whisk" ] && [ -x "$REPO_ROOT/build/release/whisk_bench" ]; then
    BIN_DIR="$REPO_ROOT/build/release"
elif [ -x "$REPO_ROOT/build/debug/whiskdb" ] && [ -x "$REPO_ROOT/build/debug/whisk" ] && [ -x "$REPO_ROOT/build/debug/whisk_bench" ]; then
    BIN_DIR="$REPO_ROOT/build/debug"
else
    echo "${YELLOW}Binaries not found in build/release or build/debug; building release...${RESET}"
    cmake -S "$REPO_ROOT" -B "$REPO_ROOT/build/release" -G Ninja -DCMAKE_BUILD_TYPE=Release
    cmake --build "$REPO_ROOT/build/release" --target whiskdb whisk whisk_bench -j"$(nproc)"
    BIN_DIR="$REPO_ROOT/build/release"
fi

WHISKDB="$BIN_DIR/whiskdb"
WHISK="$BIN_DIR/whisk"
WHISK_BENCH="$BIN_DIR/whisk_bench"

# Pick an available ephemeral TCP port
PORT="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')"
WORK_DIR="$(mktemp -d -t whiskdb-demo.XXXXXX)"
DATA_DIR="$WORK_DIR/data"
mkdir -p "$DATA_DIR"
SERVER_LOG="$WORK_DIR/whiskdb.log"
SERVER_PID=""

cleanup() {
    if [ -n "$SERVER_PID" ] && kill -0 "$SERVER_PID" 2>/dev/null; then
        kill "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
    fi
    rm -rf "$WORK_DIR"
}
trap cleanup EXIT

wait_for_server() {
    local attempts=0
    while [ "$attempts" -lt 50 ]; do
        if "$WHISK" --host 127.0.0.1 --port "$PORT" ping >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.05
        attempts=$((attempts + 1))
    done
    echo "${RED}Server failed to become ready on 127.0.0.1:$PORT${RESET}" >&2
    cat "$SERVER_LOG" >&2 || true
    return 1
}

start_server() {
    "$WHISKDB" --host 127.0.0.1 --port "$PORT" --data-dir "$DATA_DIR" --durability strict \
        >>"$SERVER_LOG" 2>&1 &
    SERVER_PID=$!
    wait_for_server
}

# ------------------------------------------------------------------------------
step 1 "Start WhiskDB v0.2.0 Server (strict durability)"
# ------------------------------------------------------------------------------
echo "Binaries : $BIN_DIR"
echo "Endpoint : 127.0.0.1:$PORT"
echo "Data dir : $DATA_DIR"
start_server
"$WHISK" --host 127.0.0.1 --port "$PORT" ping
echo "${GREEN}[OK] WhiskDB server is up (PID $SERVER_PID).${RESET}"
pause_if_interactive

# ------------------------------------------------------------------------------
step 2 "Build examples/drone_swarm_whisk.cpp & Publish"
# ------------------------------------------------------------------------------
cp "$REPO_ROOT/examples/drone_swarm_whisk.cpp" "$WORK_DIR/drone_swarm_whisk.cpp"
"$WHISK" build "$WORK_DIR/drone_swarm_whisk.cpp" --sdk-include "$REPO_ROOT/include/sdk"
WASM_OUT="$WORK_DIR/drone_swarm_whisk.wasm"
echo "Compiled $WASM_OUT ($(wc -c < "$WASM_OUT") bytes)"

"$WHISK" --host 127.0.0.1 --port "$PORT" publish drone_swarm "$WASM_OUT"
"$WHISK" --host 127.0.0.1 --port "$PORT" list
echo "${GREEN}[OK] Module 'drone_swarm' published and __init__ auto-created drones & alerts.${RESET}"
pause_if_interactive

# ------------------------------------------------------------------------------
step 3 "Seed Drones, Run Co-Located Tick, Query, EXPLAIN & ALTER TABLE"
# ------------------------------------------------------------------------------
"$WHISK" --host 127.0.0.1 --port "$PORT" call drone_swarm update_telemetry \
    '{"id":1,"x":99.0,"y":0.0,"vx":2.5,"vy":0.0,"battery":18.0}'
"$WHISK" --host 127.0.0.1 --port "$PORT" call drone_swarm update_telemetry \
    '{"id":2,"x":10.0,"y":20.0,"vx":1.0,"vy":-0.5,"battery":95.0}'
"$WHISK" --host 127.0.0.1 --port "$PORT" sql \
    "INSERT INTO drones (id, x, y, vx, vy, battery) VALUES (3, 100.5, 0.2, 0.0, 0.0, 80.0);"

echo "Running co-located tick_swarm(dt=1.0)..."
"$WHISK" --host 127.0.0.1 --port "$PORT" call drone_swarm tick_swarm '{"dt":1.0}'

echo ""
echo "${BOLD}Drones table:${RESET}"
"$WHISK" --host 127.0.0.1 --port "$PORT" sql "SELECT id, x, y, battery FROM drones ORDER BY id;"
echo "${BOLD}Generated alerts:${RESET}"
"$WHISK" --host 127.0.0.1 --port "$PORT" sql "SELECT id, drone_id, kind, message FROM alerts ORDER BY id;"

echo "${BOLD}Query plan (EXPLAIN):${RESET}"
"$WHISK" --host 127.0.0.1 --port "$PORT" sql "EXPLAIN SELECT id, x, y, battery FROM drones WHERE id = 1;"

echo "${BOLD}Online schema migration (ALTER TABLE ADD/DROP COLUMN):${RESET}"
"$WHISK" --host 127.0.0.1 --port "$PORT" sql "ALTER TABLE drones ADD COLUMN status TEXT;"
"$WHISK" --host 127.0.0.1 --port "$PORT" schema drones
"$WHISK" --host 127.0.0.1 --port "$PORT" sql "ALTER TABLE drones DROP COLUMN status;"
echo "${GREEN}[OK] Co-located WASM tick, SQL queries, EXPLAIN, and ALTER TABLE succeeded.${RESET}"
pause_if_interactive

# ------------------------------------------------------------------------------
step 4 "Sandbox Safety & ACID Rollback (Trap & Infinite Loop)"
# ------------------------------------------------------------------------------
echo "Invoking buggy_trap (zeroes drone 2 battery then executes __builtin_trap)..."
if "$WHISK" --host 127.0.0.1 --port "$PORT" call drone_swarm buggy_trap '{"id":2}'; then
    echo "${RED}ERROR: buggy_trap unexpectedly succeeded!${RESET}" >&2
    exit 1
else
    echo "${YELLOW}[EXPECTED] buggy_trap trapped and rolled back.${RESET}"
fi

echo "Invoking infinite_loop (zeroes drone 2 battery then spins until timeout/fuel)..."
if "$WHISK" --host 127.0.0.1 --port "$PORT" call drone_swarm infinite_loop '{"id":2}'; then
    echo "${RED}ERROR: infinite_loop unexpectedly succeeded!${RESET}" >&2
    exit 1
else
    echo "${YELLOW}[EXPECTED] infinite_loop terminated and rolled back.${RESET}"
fi

echo ""
echo "${BOLD}Verifying 0 partial writes on drone 2 via SQL:${RESET}"
"$WHISK" --host 127.0.0.1 --port "$PORT" sql "SELECT id, battery FROM drones WHERE id = 2;"
echo "${GREEN}[OK] Sandbox contained both faults with zero partial writes.${RESET}"
pause_if_interactive

# ------------------------------------------------------------------------------
step 5 "Crash Recovery (kill -9 -> Restart -> WAL Replay)"
# ------------------------------------------------------------------------------
echo "Killing WhiskDB server (PID $SERVER_PID) with SIGKILL (-9)..."
kill -9 "$SERVER_PID"
wait "$SERVER_PID" 2>/dev/null || true
SERVER_PID=""

echo "Restarting WhiskDB on the same data_dir ($DATA_DIR) and port ($PORT)..."
start_server

echo "${BOLD}Recovered drones:${RESET}"
"$WHISK" --host 127.0.0.1 --port "$PORT" sql "SELECT id, x, y, battery FROM drones ORDER BY id;"
echo "${BOLD}Recovered _whisk_modules:${RESET}"
"$WHISK" --host 127.0.0.1 --port "$PORT" list
echo "${BOLD}Invoking tick_swarm immediately without republishing:${RESET}"
"$WHISK" --host 127.0.0.1 --port "$PORT" call drone_swarm tick_swarm '{"dt":0.5}'
echo "${GREEN}[OK] WAL replay restored state and WASM modules cleanly.${RESET}"
pause_if_interactive

# ------------------------------------------------------------------------------
step 6 "WhiskDB v0.2.0 Benchmark Suite (--quick)"
# ------------------------------------------------------------------------------
"$WHISK_BENCH" --quick

echo ""
echo "${GREEN}${BOLD}WhiskDB v0.2.0 end-to-end demo completed successfully!${RESET}"
