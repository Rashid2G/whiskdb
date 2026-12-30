#!/usr/bin/env bash
# Bootstraps official 3D drone models so nothing is hand-crafted from primitives:
#   1. Google DeepMind MuJoCo Menagerie: Skydio X2 (textured OBJ + 4 rotor actuators)
#   2. Open Robotics Gazebo Fuel: X3 UAV (textured Collada DAE + spinning CW/CCW props)
set -euo pipefail

ASSETS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/assets"

if [ ! -f "$ASSETS_DIR/skydio_x2/assets/X2_lowpoly.obj" ]; then
  echo "==> Bootstrapping Google DeepMind MuJoCo Menagerie: Skydio X2..."
  mkdir -p "$ASSETS_DIR/skydio_x2/assets"
  curl -fsSL https://raw.githubusercontent.com/google-deepmind/mujoco_menagerie/main/skydio_x2/x2.xml \
    -o "$ASSETS_DIR/skydio_x2/x2.xml"
  curl -fsSL https://raw.githubusercontent.com/google-deepmind/mujoco_menagerie/main/skydio_x2/LICENSE \
    -o "$ASSETS_DIR/skydio_x2/LICENSE"
  curl -fsSL https://raw.githubusercontent.com/google-deepmind/mujoco_menagerie/main/skydio_x2/assets/X2_lowpoly.obj \
    -o "$ASSETS_DIR/skydio_x2/assets/X2_lowpoly.obj"
  curl -fsSL https://raw.githubusercontent.com/google-deepmind/mujoco_menagerie/main/skydio_x2/assets/X2_lowpoly_texture_SpinningProps_1024.png \
    -o "$ASSETS_DIR/skydio_x2/assets/X2_lowpoly_texture_SpinningProps_1024.png"
fi

if [ ! -f "$ASSETS_DIR/gazebo_x3/meshes/x3.dae" ]; then
  echo "==> Bootstrapping Open Robotics Gazebo Fuel: X3 UAV..."
  mkdir -p "$ASSETS_DIR/gazebo_x3"
  TMP_ZIP="$(mktemp /tmp/x3_uav_XXXXXX.zip)"
  curl -fsSL "https://fuel.gazebosim.org/1.0/OpenRobotics/models/X3%20UAV/4/X3%20UAV.zip" -o "$TMP_ZIP"
  unzip -qo "$TMP_ZIP" -d "$ASSETS_DIR/gazebo_x3"
  rm -f "$TMP_ZIP"
  rm -f "$ASSETS_DIR/gazebo_x3/meshes"/{ardrone,firefly,hummingbird,iris,neo11*,neo9*,pelican,vi_*}.* || true
  rm -rf "$ASSETS_DIR/gazebo_x3/thumbnails"
fi

echo "==> Official 3D drone assets ready in $ASSETS_DIR"
