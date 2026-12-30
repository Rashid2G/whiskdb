# WhiskDB Native 3D Drone Collision-Avoidance Swarm (MuJoCo Skydio X2 + Gazebo Harmonic X3 UAV)

A **100% reproducible, native 3D multi-drone simulation suite** bootstrapped with **official off-the-shelf 3D quadrotor models**, **realistic propeller-shatter damage physics**, and **native interactive 3D desktop viewers + Tkinter control panel** — with **every drone acting as an independent TCP client** to **WhiskDB** and **100% of mission choreography, trajectory prediction, 3D collision avoidance, and SE(3) motor thrust calculation executing inside WhiskDB's co-located C++23 WASM engine**.

---

## Two Built-In Native Scenarios (Available on Both MuJoCo & Gazebo)

1. **`sky_crossings` (Default Flagship — Mega-Swarm 3D Multi-Wave Crossings):**
   - **64–144+ drones in MuJoCo / 24–48 drones in Gazebo**, color-coded into 4 squadrons (Cyan, Magenta, Emerald, Gold) across concentric 3D altitude layers.
   - WhiskDB continuously orchestrates **4 auto-cycling 3D airspace conflict waves** directly in the database tables:
     - **Wave 0 — Antipodal Vortex Swap:** Every drone charges straight through `(0, 0)` toward its exact antipodal point `(-x, -y, z)`, self-organizing via WhiskDB's predictive CPA + Right-Hand-Rule roundabout into a counter-rotating 3D whirlpool with **0 collisions**.
     - **Wave 1 — 4-Squadron Highway Crossfire:** All 4 squadrons intersect head-on and perpendicularly through a central 4-way aerial intersection.
     - **Wave 2 — 3D Double-Helix Altitude Inversion:** Upper and lower layers invert vertically while rotating 135° through each other in 3D.
     - **Wave 3 — Return Implosion Swap:** Full high-speed return through the center back to concentric rings.
   - Toggle **Avoidance OFF** live to watch a catastrophic mid-air mass pileup with shattering propellers!
2. **`falling_plane` (Classic Formation Defense):**
   - A tight `N×M` horizontal plane of drones hovering beneath failing top drone(s). WhiskDB predicts ballistic drop columns, parts the plane radially with peer-to-peer ripple yielding, and optionally reforms the grid.

---

## Bootstrapped Official 3D Models & Realism

Nothing is hand-built from primitive cylinders:
1. **MuJoCo (`Skydio X2`):** Bootstrapped from Google DeepMind's official [MuJoCo Menagerie `skydio_x2`](https://github.com/google-deepmind/mujoco_menagerie/tree/main/skydio_x2) — textured 3D OBJ mesh, exact 1.325 kg inertia & 4-rotor layout, real MuJoCo `<motor>` site actuators, real fluid aerodynamics (`density=1.225`), and **real per-rotor propeller shatter damage** on mid-air or hard ground impacts.
2. **Gazebo Harmonic (`X3 UAV`):** Bootstrapped from Open Robotics' official [Gazebo Fuel `X3 UAV`](https://app.gazebosim.org/OpenRobotics/fuel/models/X3%20UAV) — textured Collada `.dae` fuselage, 4 articulated spinning CW/CCW 3D propeller links, official `gz-sim-multicopter-motor-model-system` (blade drag, motor time constants, rolling moment), `gz-sim-contact-system` **per-rotor shatter damage**, and **native hardware-accelerated Gazebo GUI viewer** (`./run.sh gazebo-gui`).

---

## Strict WhiskDB Client/Server Architecture

- **Drones (Independent TCP Clients):** Zero flight math on the drone. Each drone opens its own dedicated Binary TCP socket to WhiskDB (`AsyncDroneClient` in MuJoCo, native C++ `libwhisk_drone_plugin.so` per SDF model in Gazebo), sends ONLY its raw live 3D pose `(x, y, z, qw, qx, qy, qz, sim_t)`, and receives the 4 rotor thrust commands `(m0, m1, m2, m3)` in Newtons.
- **WhiskDB WASM Module ([wasm/drone_control_whisk.cpp](wasm/drone_control_whisk.cpp)):**
  - Estimates 3D linear & angular velocities from the live pose stream.
  - Runs 3D predictive Closest-Point-of-Approach (CPA) avoidance, Right-Hand-Rule aerial roundabout vortex flow, congestion-regulated cruise speed, 3D vertical pinch-escape, and a hard rotor-tip safety barrier.
  - Executes SE(3) geometric attitude control with priority airmode desaturation and exact per-vehicle yaw torque chirality (`+1` for Skydio X2, `-1` for Gazebo X3 `MulticopterMotorModel`).

---

## One-Command Native Launch

```bash
cd sim/drone-collision-avoidance

# 1. Native MuJoCo Skydio X2 Interactive 3D GUI + Desktop Control Panel
./run.sh mujoco-native --gui                                         # 64-drone Sky-Crossings (default)
./run.sh mujoco-native --gui --drones 100 --layers 3                 # 100-drone 3D Mega-Swarm!
./run.sh mujoco-native --gui --drones 144 --layers 4 --arena-radius 15.5
./run.sh mujoco-native --gui --scenario falling_plane --rows 5 --cols 5 --failing 2

# 2. Native Gazebo Harmonic X3 UAV Interactive 3D GUI + Desktop Control Panel
./run.sh gazebo-gui                                                  # 32-drone Sky-Crossings (default)
./run.sh gazebo-gui --drones 48 --layers 3 --arena-radius 9.5        # 48-drone Gazebo Mega-Swarm
./run.sh gazebo-gui --scenario falling_plane --rows 3 --cols 3 --failing 1

# 3. Live CLI Controls (works identically on both MuJoCo & Gazebo)
./run.sh ctl next-wave            # Advance Sky-Crossings to the next 3D wave
./run.sh ctl avoidance off        # Trigger prop-shatter mid-air crash demo!
./run.sh ctl avoidance on         # Re-enable WhiskDB collision avoidance
./run.sh ctl reset                # Reset scenario, repair all shattered propellers & reset DB
./run.sh ctl status               # Live telemetry, wave state, min separation, RPC count

# 4. Headless Reproducible Verification Runs (Docker)
SCENARIO=sky_crossings DRONES=64 AVOIDANCE=1 ./run.sh mujoco
SCENARIO=sky_crossings DRONES=32 AVOIDANCE=1 ./run.sh gazebo
```

---

## Documentation & Engineering Log

- [WHISKDB_IMPLEMENTATION_LOG.md](WHISKDB_IMPLEMENTATION_LOG.md) — Complete engineering log, Gazebo X3 yaw-feedback root-cause analysis & fix, MuJoCo vs. Gazebo mega-swarm benchmarks, and actionable WhiskDB core findings (`WDB-01`–`WDB-07`).
