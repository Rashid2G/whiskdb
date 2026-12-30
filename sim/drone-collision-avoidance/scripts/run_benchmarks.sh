#!/usr/bin/env bash
# Reproducible Benchmark & Verification Suite: Native MuJoCo vs. Gazebo Harmonic on WhiskDB
# Runs BOTH `sky_crossings` (mega-swarm) and `falling_plane` across both physics simulators.
set -euo pipefail

SIM_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
REPO_ROOT="$(cd "$SIM_DIR/../.." && pwd)"
cd "$SIM_DIR"

HOST="${WHISKDB_HOST:-127.0.0.1}"
PORT="${WHISKDB_PORT:-18090}"
OUT_DIR="${OUT_DIR:-$SIM_DIR/artifacts/bench_$(date +%Y%m%d_%H%M%S)}"
mkdir -p "$OUT_DIR"

echo "==> Output directory: $OUT_DIR"

STARTED_DB=0
if ! curl -fsS "http://${HOST}:${PORT}/health" >/dev/null 2>&1; then
  echo "==> Starting WhiskDB Docker container on port $PORT..."
  docker build -t whiskdb:local "$REPO_ROOT" >/dev/null
  CID="$(docker run -d --rm -p "${PORT}:8080" whiskdb:local \
    --host 0.0.0.0 --port 8080 --data-dir /var/lib/whiskdb/data --durability ephemeral)"
  STARTED_DB=1
  trap '[ "$STARTED_DB" -eq 1 ] && docker stop "$CID" >/dev/null 2>&1 || true' EXIT
  for _ in $(seq 1 40); do
    if curl -fsS "http://${HOST}:${PORT}/health" >/dev/null 2>&1; then break; fi
    sleep 0.2
  done
fi

echo "==> Running MuJoCo Skydio X2 scenarios..."
for cfg in \
  "sky_crossings 64 2 10.5 1 18.0 mj_cross_64_on" \
  "sky_crossings 64 2 10.5 0 8.0 mj_cross_64_off" \
  "sky_crossings 100 3 12.0 1 16.0 mj_cross_100_on" \
  "sky_crossings 144 4 15.5 1 16.0 mj_cross_144_on"; do
  read -r SC N L R AV DUR TAG <<< "$cfg"
  MUJOCO_GL="${MUJOCO_GL:-egl}" uv run python mujoco/run_mujoco_sim.py \
    --host "$HOST" --port "$PORT" \
    --scenario "$SC" --drones "$N" --layers "$L" --arena-radius "$R" \
    --avoidance "$AV" --duration "$DUR" \
    --screenshots "$OUT_DIR/$TAG" \
    --out-json "$OUT_DIR/$TAG/summary.json"
done

MUJOCO_GL="${MUJOCO_GL:-egl}" uv run python mujoco/run_mujoco_sim.py \
  --host "$HOST" --port "$PORT" \
  --scenario falling_plane --rows 3 --cols 3 --failing 1 --reform 1 \
  --fail-at 1.2 --duration 6.5 \
  --screenshots "$OUT_DIR/mj_plane_3x3" \
  --out-json "$OUT_DIR/mj_plane_3x3/summary.json"

echo "==> Running Gazebo Harmonic X3 UAV scenarios (Docker)..."
docker build -t whiskdb-gazebo-sim:local -f "$SIM_DIR/docker/Dockerfile.gazebo" "$REPO_ROOT" >/dev/null

for cfg in \
  "32 2 8.5 1 16.0 gz_cross_32_on" \
  "32 2 8.5 0 8.0 gz_cross_32_off"; do
  read -r N L R AV DUR TAG <<< "$cfg"
  docker run --rm --network host \
    -v "$OUT_DIR:/artifacts" \
    whiskdb-gazebo-sim:local \
    --host "$HOST" --port "$PORT" --no-publish \
    --scenario sky_crossings --drones "$N" --layers "$L" --arena-radius "$R" \
    --avoidance "$AV" --duration "$DUR" \
    --screenshots "/artifacts/$TAG" \
    --out-json "/artifacts/$TAG/summary.json"
done

docker run --rm --network host \
  -v "$OUT_DIR:/artifacts" \
  whiskdb-gazebo-sim:local \
  --host "$HOST" --port "$PORT" --no-publish \
  --scenario falling_plane --rows 3 --cols 3 --failing 1 --reform 1 \
  --fail-at 1.2 --duration 10.0 \
  --screenshots "/artifacts/gz_plane_3x3" \
  --out-json "/artifacts/gz_plane_3x3/summary.json"

echo "==> Benchmark suite complete! Summaries in $OUT_DIR"
