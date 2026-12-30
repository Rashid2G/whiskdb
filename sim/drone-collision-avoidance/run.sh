#!/usr/bin/env bash
# Reproducible one-command launcher for the WhiskDB Native 3D Drone Swarm Suite.
# Bootstrapped with official Google DeepMind Skydio X2 (MuJoCo) & Open Robotics X3 UAV (Gazebo Harmonic).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$SCRIPT_DIR"

WHISKDB_HOST="${WHISKDB_HOST:-127.0.0.1}"
WHISKDB_PORT="${WHISKDB_PORT:-8080}"
CTRL_PORT="${CTRL_PORT:-8090}"
SIM_CTRL_PORT="${SIM_CTRL_PORT:-$((CTRL_PORT + 1))}"

STARTED_LOCAL_WDB_PID=""
STARTED_CTRL_PID=""
STARTED_PANEL_PID=""

cleanup_bg() {
  if [ -n "$STARTED_PANEL_PID" ]; then
    kill "$STARTED_PANEL_PID" 2>/dev/null || true
  fi
  if [ -n "$STARTED_CTRL_PID" ]; then
    kill "$STARTED_CTRL_PID" 2>/dev/null || true
  fi
  if [ -n "$STARTED_LOCAL_WDB_PID" ]; then
    kill "$STARTED_LOCAL_WDB_PID" 2>/dev/null || true
  fi
}
trap cleanup_bg EXIT

ensure_whiskdb() {
  if curl -fsS "http://${WHISKDB_HOST}:${WHISKDB_PORT}/health" >/dev/null 2>&1; then
    echo "==> Using running WhiskDB at ${WHISKDB_HOST}:${WHISKDB_PORT}"
    return 0
  fi

  local native_bin="$REPO_ROOT/build/release/whiskdb"
  if [ -x "$native_bin" ] && [ "$WHISKDB_HOST" = "127.0.0.1" ]; then
    echo "==> Starting local WhiskDB server on 127.0.0.1:${WHISKDB_PORT}..."
    local data_dir="/tmp/whiskdb-sim-data-${WHISKDB_PORT}"
    mkdir -p "$data_dir"
    local wt_lib=""
    for cand in "$REPO_ROOT/build/_deps/wasmtime_c_api-src/lib" "/home/rashid/Projects/repos/whiskdb/build/_deps/wasmtime_c_api-src/lib" "/usr/local/lib"; do
      if [ -f "$cand/libwasmtime.so" ]; then wt_lib="$cand"; break; fi
    done
    LD_LIBRARY_PATH="${wt_lib}:${LD_LIBRARY_PATH:-}" \
      "$native_bin" --host 0.0.0.0 --port "$WHISKDB_PORT" --data-dir "$data_dir" --durability ephemeral \
      > "$data_dir/whiskdb.log" 2>&1 &
    STARTED_LOCAL_WDB_PID=$!
  else
    echo "==> Starting WhiskDB Docker container on port ${WHISKDB_PORT}..."
    WHISKDB_PORT="$WHISKDB_PORT" docker compose up -d --build whiskdb
  fi

  for _ in $(seq 1 50); do
    if curl -fsS "http://${WHISKDB_HOST}:${WHISKDB_PORT}/health" >/dev/null 2>&1; then
      echo "==> WhiskDB is ready at http://${WHISKDB_HOST}:${WHISKDB_PORT}/health"
      return 0
    fi
    sleep 0.15
  done
  echo "Error: WhiskDB failed to start on ${WHISKDB_HOST}:${WHISKDB_PORT}" >&2
  exit 1
}

ensure_wasm() {
  if [ -f "$SCRIPT_DIR/wasm/build/drone_control_whisk.wasm" ]; then
    return 0
  fi
  echo "==> Compiling drone_control_whisk.wasm via Docker clang+lld..."
  mkdir -p wasm/build
  docker compose --profile wasm build wasm-builder
  docker compose --profile wasm run --rm wasm-builder
}

ensure_display() {
  if [ -z "${DISPLAY:-}" ] && [ -d /tmp/.X11-unix ]; then
    local sock
    for sock in /tmp/.X11-unix/X*; do
      if [ -S "$sock" ]; then
        export DISPLAY=":${sock##*/X}"
        echo "==> Auto-detected X11/XWayland display: DISPLAY=${DISPLAY}"
        break
      fi
    done
  fi
  if [ -z "${WAYLAND_DISPLAY:-}" ] && [ -n "${XDG_RUNTIME_DIR:-}" ]; then
    local wsock
    for wsock in "${XDG_RUNTIME_DIR}"/wayland-*; do
      if [ -S "$wsock" ]; then
        export WAYLAND_DISPLAY="$(basename "$wsock")"
        break
      fi
    done
  fi
}

maybe_launch_desktop_panel() {
  local want_panel="$1"
  if [ "$want_panel" = "1" ]; then
    ensure_display
  fi
  if [ "$want_panel" = "1" ] && [ -n "${DISPLAY:-}" ]; then
    uv run python common/control_panel.py --url "http://127.0.0.1:${CTRL_PORT}" \
      > /tmp/whiskdb-desktop-panel.log 2>&1 &
    STARTED_PANEL_PID=$!
    echo "==> Native Desktop Control Panel launched alongside 3D viewer!"
  fi
}

usage() {
  cat <<'EOF'
WhiskDB Native 3D Drone Collision-Avoidance Swarm Launcher
Usage: ./run.sh <command> [options]

Native Interactive GUI Commands:
  mujoco-native      Auto-start WhiskDB + Native MuJoCo Skydio X2 GUI + Desktop Control Panel
                     Defaults to `sky_crossings` (64 drones, 3D multi-wave vortex crossings).
                     Options: --gui --scenario sky_crossings|falling_plane
                              --drones 64 --layers 2 --arena-radius 10.5 --cruise-speed 3.4
                              --rows 3 --cols 3 --failing 1 --reform 1 --avoidance 1
                              --no-auto-start --auto-start 0|1 --no-panel
  gazebo-gui         Auto-start WhiskDB + Native Gazebo Harmonic X3 GUI + Desktop Control Panel
                     Defaults to `sky_crossings` (32 drones, 3D multi-wave vortex crossings).
                     Options: --scenario sky_crossings|falling_plane
                              --drones 32 --layers 2 --arena-radius 8.5 --cruise-speed 3.2
                              --rows 3 --cols 3 --failing 1 --reform 1 --avoidance 1
                              --no-auto-start --auto-start 0|1 --no-panel
  panel              Open the Native Desktop Control Panel standalone (connects to local bridge)

CLI & Headless Commands:
  ctl <subcmd>       CLI controller for Native MuJoCo & Gazebo:
                       play | pause | step [N] | reset | next-wave | crossings --drones N
                       cruise-speed V | auto-start on|off | speed 0.25|0.5|1|2|max
                       fail | recover | fail-drone <id> on|off | reform on|off
                       avoidance on|off | tune | scale | status
  mujoco             Headless Docker MuJoCo run (writes PNG screenshots + summary.json)
  gazebo             Headless Docker Gazebo run (writes Ogre PNG screenshots + summary.json)
  build-wasm         Compile wasm/drone_control_whisk.cpp -> .wasm via Docker clang+lld
  bootstrap          Download official Skydio X2 (MuJoCo) & X3 UAV (Gazebo Fuel) 3D meshes
  down               Stop and clean up Docker Compose services

Examples:
  ./run.sh mujoco-native --gui                                         # 64-drone Sky-Crossings (MuJoCo)
  ./run.sh mujoco-native --gui --drones 120 --layers 3                 # 120-drone Mega-Swarm (MuJoCo)
  ./run.sh gazebo-gui                                                  # 32-drone Sky-Crossings (Gazebo X3)
  ./run.sh gazebo-gui --scenario falling_plane --rows 3 --cols 3       # Classic Falling-Plane (Gazebo X3)
  ./run.sh mujoco-native --gui --scenario falling_plane --rows 5 --cols 5 --failing 2
  ./run.sh ctl next-wave                                               # Jump to next crossing wave
  ./run.sh ctl avoidance off                                           # Crash-test prop-shatter physics!
EOF
}

CMD="${1:-help}"
shift || true

case "$CMD" in
  bootstrap)
    bash scripts/bootstrap_assets.sh
    ;;
  build-wasm)
    mkdir -p wasm/build
    docker compose --profile wasm build wasm-builder
    docker compose --profile wasm run --rm wasm-builder
    ls -lh wasm/build/drone_control_whisk.wasm
    ;;
  mujoco)
    docker compose --profile mujoco up --build --abort-on-container-exit --exit-code-from mujoco-sim
    ;;
  gazebo)
    docker compose --profile gazebo up --build --abort-on-container-exit --exit-code-from gazebo-sim
    ;;
  mujoco-native)
    bash scripts/bootstrap_assets.sh
    ensure_wasm
    ensure_whiskdb
    uv sync --quiet

    HAS_GUI=0
    NO_PANEL=0
    for arg in "$@"; do
      if [ "$arg" = "--gui" ]; then HAS_GUI=1; fi
      if [ "$arg" = "--no-panel" ]; then NO_PANEL=1; fi
    done

    uv run python common/sim_controller.py \
      --host "$WHISKDB_HOST" --port "$WHISKDB_PORT" --ctrl-port "$CTRL_PORT" \
      --mode proxy --sim-url "http://127.0.0.1:${SIM_CTRL_PORT}" \
      > /tmp/whiskdb-sim-ctrl.log 2>&1 &
    STARTED_CTRL_PID=$!

    if [ "$HAS_GUI" = "1" ]; then
      ensure_display
    fi
    if [ "$HAS_GUI" = "1" ] && [ "$NO_PANEL" = "0" ]; then
      maybe_launch_desktop_panel 1
    fi

    EXTRA_ARGS=()
    if [ -n "${AUTO_START:-}" ]; then
      EXTRA_ARGS+=(--auto-start "$AUTO_START")
    fi
    if [ -n "${SCENARIO:-}" ]; then
      EXTRA_ARGS+=(--scenario "$SCENARIO")
    fi
    uv run python mujoco/run_mujoco_sim.py \
      --host "$WHISKDB_HOST" --port "$WHISKDB_PORT" --ctrl-port "$SIM_CTRL_PORT" \
      "${EXTRA_ARGS[@]}" "$@"
    ;;
  gazebo-gui)
    bash scripts/bootstrap_assets.sh
    ensure_wasm
    ensure_whiskdb
    docker build -t whiskdb-gazebo-sim:local -f docker/Dockerfile.gazebo "$REPO_ROOT"
    ensure_display
    DISP="${DISPLAY:-:0}"
    if command -v xhost >/dev/null 2>&1; then
      DISPLAY="$DISP" xhost +local:docker >/dev/null 2>&1 || true
    fi
    uv sync --quiet

    NO_PANEL=0
    PASSTHRU=()
    for arg in "$@"; do
      if [ "$arg" = "--no-panel" ]; then
        NO_PANEL=1
      else
        PASSTHRU+=("$arg")
      fi
    done
    if [ -n "${AUTO_START:-}" ]; then
      PASSTHRU+=(--auto-start "$AUTO_START")
    fi

    echo "==> Launching Native Gazebo Harmonic GUI + Native Desktop Control Panel"
    if [ "$NO_PANEL" = "0" ]; then
      DISPLAY="$DISP" maybe_launch_desktop_panel 1
    fi
    DISPLAY="$DISP" uv run python common/sim_controller.py \
      --host "$WHISKDB_HOST" --port "$WHISKDB_PORT" --ctrl-port "$CTRL_PORT" \
      --mode gazebo --gazebo-gui \
      --scenario "${SCENARIO:-sky_crossings}" \
      --drones "${DRONES:-32}" --layers "${LAYERS:-2}" \
      --arena-radius "${ARENA_RADIUS:-8.5}" --cruise-speed "${CRUISE_SPEED:-3.2}" \
      --rows "${ROWS:-3}" --cols "${COLS:-3}" \
      --spacing "${SPACING:-1.45}" \
      --reform "${REFORM:-1}" --avoidance "${AVOIDANCE:-1}" "${PASSTHRU[@]}"
    ;;
  panel)
    ensure_display
    uv sync --quiet
    uv run python common/control_panel.py --url "http://127.0.0.1:${CTRL_PORT}" "$@"
    ;;
  ctl)
    uv run python common/whisk_ctl.py \
      --host "$WHISKDB_HOST" --port "$WHISKDB_PORT" --api-url "http://127.0.0.1:${CTRL_PORT}" "$@"
    ;;
  down)
    docker compose --profile mujoco --profile gazebo down -v
    ;;
  help|-h|--help)
    usage
    ;;
  *)
    echo "Unknown command: $CMD" >&2
    usage
    exit 1
    ;;
esac
