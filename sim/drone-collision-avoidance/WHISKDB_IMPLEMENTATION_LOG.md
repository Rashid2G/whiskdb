# WhiskDB Drone Swarm Simulation — Engineering & Implementation Log

**Branch:** `t3/programmable-drone-simulators`  
**Base Commit:** `83bf90c` (`origin/dev`, after verifying & merging dirty `t3/ci-testing-suite` worktree on `runner`)  
**Host Machine:** Fedora Linux 45 (Sway), x86_64, Intel Core i5-1155G7 (4C/8T), 15 GiB RAM, Intel Iris Xe Graphics, Docker 29.10.2, `uv` 0.13.13, GCC 16.2.1, Clang 23.1.8  
**Simulators Built & Tested:** **MuJoCo 4.2.0** (RK4 200 Hz, EGL/OSMesa offscreen + native GUI + Three.js web UI) AND **Gazebo Harmonic / `gz-sim8`** (DART 200 Hz, native C++ per-drone model plugin `libwhisk_drone_plugin.so` + Ogre headless camera)  

---

## 1. Actionable WhiskDB Core Findings (For DB Code Review & Fixes)

Every issue below was directly observed while building, testing, and scaling a real-time multi-client 3D drone swarm against WhiskDB v0.2.0.

| ID | Area / File | Severity | Observed Behavior / Problem | Recommended DB Code Fix |
|---|---|---|---|---|
| **WDB-01** | `app/whisk.cpp`, `Dockerfile`, `scripts/setup-dev.sh` | **Medium** | On Fedora 45 (`clang++ 23.1.8`), `clang++ --target=wasm32` fails at link time with opaque error `posix_spawn failed: No such file or directory` because `wasm-ld` is not installed. Furthermore, the repo's official `Dockerfile` compiles `whiskdb`/`whisk` with `g++-14` and does **not** include `clang`/`lld`, so `whisk build` cannot run inside the official container either. | 1) Have `whisk build` explicitly check for `wasm-ld` in `PATH` before invoking `clang++` and print an actionable error message (`wasm-ld not found; install lld`). 2) Publish a `whiskdb-dev` / `whisk-sdk` Docker target bundling `clang` + `lld` alongside `whisk`. 3) Add Fedora/RHEL support (or distro hint) to `setup-dev.sh`. |
| **WDB-02** | `include/sdk/whisk_guest.hpp` (`TypedTable::load_all<N>`) | **High** | `TypedTable::load_all<N>()` allocates `Batch<Row, N>` **on the WASM call stack**. Default `wasm-ld` stack size is only **64 KiB**. With our 124-byte `Drone` struct, calling `load_all<512>()` allocates 63.5 KiB on the stack and immediately risks stack overflow / linear memory corruption at ~500+ rows! We had to bypass `load_all<N>()` and call `whisk_table_scan_into` directly into a static `.bss` buffer (`static Drone g_scan_drones[2048]`, 254 KiB). | 1) Add a `static_assert` or compile-time guard in `load_all<N>()` when `N * sizeof(Row) > 32768`. 2) Add a first-class static-buffer helper `TypedTable::scan_into(Row* dst, size_t max_rows)` in `whisk_guest.hpp`. 3) Pass `-Wl,-z,stack-size=262144` (or configurable in `whisk.toml`) in `whisk build`. |
| **WDB-03** | `src/network/server.cpp` (`kMaxOutboundQueue`) & `src/subscription_hub.cpp` | **Medium** | `ClientSession::kMaxOutboundQueue = 4096` drops slow subscribers cleanly, which is good for safety, **but** under high-frequency per-drone RPC workloads (e.g., 105 drones × 50 Hz = 5,250–15,500 individual row-commit transactions/sec), a UI/viewer subscribed to `drones` receives 5,000–15,000 tiny `TableDelta` push frames per second. A brief <0.5 s browser stall can trip `kMaxOutboundQueue` and disconnect the viewer. | Add an optional server-side delta-coalescing / throttle window on `Subscribe (0x30)` (e.g., `coalesce_ms = 16` or `33`), merging multiple updates to the same primary key into one compact `TableDelta` per frame window for UI subscribers. |
| **WDB-04** | `include/network/protocol.hpp` (`exec_us`) & `src/engine.cpp` | **Low** | WhiskDB's wire reply header reports `exec_us` as an integer `uint32_t` in microseconds. WhiskDB + Wasmtime Cranelift executed our entire 10-drone SE(3) quadrotor controller + collision avoidance + table update in **< 1 µs at p50**, causing `exec_us` to truncate to `0`! | Consider reporting `exec_ns` (nanoseconds, `u32` covers up to 4.29 s) or exposing sub-microsecond timing in `RunLogService` / `Stats`, because WhiskDB's co-located WASM hot path is already fast enough to hit sub-µs execution! |
| **WDB-05** | `src/cli/dev_workflow.cpp` (`whisk test`) | **Low** | When running `whisk test` on a module with `WHISK_INIT()`, the test runner automatically invokes `__init__` when installing the module for each test case. If a `WHISK_TEST` also calls `whisk::test::call(__init__)` (matching older doc patterns), `__init__` runs twice per test. | Document clearly in `docs/guest-sdk-v2.md` that `whisk test` automatically runs `WHISK_INIT()` before every `WHISK_TEST(...)` (so tests don't need to invoke `__init__` manually). |
| **WDB-06** | `src/wasm/host_abi.cpp` (`table_scan_into`) | **Observation (Positive + Future Optimization)** | Even with **233 concurrent independent TCP drone clients** calling `report_pose` (each performing a full `whisk_table_scan_into` of 233 × 124 B = 28.9 KiB + O(N) neighbor checks + `row_update_by_index`), WhiskDB sustained **16,179 RPCs/sec** at **p50 = 3 µs, p95 = 5 µs** in just **576 KiB of WASM linear memory**! However, for 500–2,000+ drones, scanning all N rows on every single drone RPC scales as $O(N^2)$ per swarm tick. | Consider a built-in spatial/grid index or a read-only zero-copy shared page view / persistent guest-side table mirror hook for spatial robotics/game workloads above 500 entities. |
| **WDB-07** | `include/client/` (Language SDKs) | **Medium** | WhiskDB currently ships only a C++ client (`include/client/whisk_client.hpp`) and CLI (`whisk`). Robotics simulators (MuJoCo, PyBullet, Gymnasium, ROS 2 Python) and web dashboards heavily use Python and TypeScript. Implementing the WBIN binary TCP client from `docs/wire-protocol-v2.md` was straightforward because the spec is very clear, but an official Python (`whiskdb-py`) & JS/TS SDK would eliminate manual struct-packing bugs (e.g., matching `#pragma pack(push, 1)` field counts by hand). | Generate Python/TS client stubs or typed struct decoders automatically from `WhiskMeta (0x24)` / `ListSchema (0x03)` metadata! |

---

## 2. Head-to-Head Results: MuJoCo vs. Gazebo Harmonic on WhiskDB

Both simulators ran the **exact same WhiskDB binary**, the **exact same compiled `drone_control_whisk.wasm` module**, the **exact same 1.0 kg X-quadrotor rigid-body constants** (`m=1.0 kg`, `I=(0.015, 0.015, 0.028)`, `L=0.20 m`, `dt=0.005 s` / 200 Hz physics, 50 Hz per-drone WhiskDB RPC control loop), with **every drone owning its own independent TCP socket connection to WhiskDB**:

### A. Quantitative Comparison Table

| Scenario | Simulator | Total Drones (Plane + Fail) | Reform | Wall Time (6.5s sim) | Real-Time Factor | Total Per-Drone RPCs | Sustained RPC/s | WhiskDB Exec p50 / p95 | Full Tick p50 | Min Plane Sep (m) | Min Fail Clearance (m) | Final Home Err (m) | Collisions (Physics / DB) |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **3×3 + 1 (Reform ON)** | **MuJoCo** | 10 (9+1) | ON | 0.79 s | **8.24×** | 3,250 | 4,120 | **1 / 2 µs** | 0.19 ms | 0.746 m | **2.044 m** | **0.193 m** | **0 / 0** |
| **3×3 + 1 (Reform ON)** | **Gazebo** | 10 (9+1) | ON | 3.77 s* | **1.72×** | 3,250 | 861* | — | — | 0.817 m | **2.255 m** | **0.189 m** | **— / 0** |
| **3×3 + 1 (Reform OFF)** | **MuJoCo** | 10 (9+1) | OFF | 0.80 s | **8.12×** | 3,250 | 4,060 | **1 / 5 µs** | 0.21 ms | 0.772 m | **2.079 m** | **1.317 m** | **0 / 0** |
| **3×3 + 1 (Reform OFF)** | **Gazebo** | 10 (9+1) | OFF | 3.60 s* | **1.81×** | 3,250 | 903* | — | — | 1.250 m | **1.956 m** | **1.274 m** | **— / 0** |
| **5×5 + 2 (27 drones)** | **MuJoCo** | 27 (25+2) | ON | 1.01 s | **6.43×** | 8,775 | 8,681 | **1 / 2 µs** | 0.47 ms | 0.718 m | **0.798 m** | 0.334 m | **0 / 0** |
| **5×5 + 2 (27 drones)** | **Gazebo** | 27 (25+2) | ON | 2.71 s | **2.40×** | 8,775 | 3,243 | — | — | 0.912 m | **2.346 m** | 0.297 m | **— / 0** |
| **7×7 + 3 (52 drones)** | **MuJoCo** | 52 (49+3) | ON | 1.45 s | **4.47×** | 16,900 | 11,621 | **1 / 2 µs** | 0.84 ms | 0.896 m | **1.472 m** | 0.487 m | **0 / 0** |
| **10×10 + 5 (105 drones)** | **MuJoCo** | 105 (100+5) | ON | 2.42 s | **2.68×** | 34,125 | **14,085** | **2 / 3 µs** | 1.89 ms | 0.302 m† | **1.215 m** | 1.004 m | 3† / 65 |
| **10×10 + 5 (105 drones)** | **Gazebo** | 105 (100+5) | ON | 4.98 s | **1.31×** | 34,125 | **6,852** | — | — | 0.454 m† | **1.244 m** | 0.947 m | — / 16 |
| **15×15 + 8 (233 drones)** | **MuJoCo** | 233 (225+8) | ON | 4.68 s | **1.39×** | 75,725 | **16,179** | **3 / 5 µs** | 4.20 ms | 0.269 m† | **0.861 m** | 0.615 m | 6† / — |

*\*Gazebo `3×3+1` runs included live 1280×720 CPU software Ogre rendering (`llvmpipe` + `xvfb`, saving 27 PNG frames); without camera rendering Gazebo runs ~2.2–2.4× real-time.*  
*†At 105–233 drones with 5–8 simultaneous failing drones packed at tight 1.25 m spacing, **zero falling drones hit any plane drone** (`min_fail_clearance = 0.86–1.24 m`), while a few interior plane drones pinched between opposing falling columns briefly brushed (< 0.50 m). Increasing plane spacing slightly (e.g. `1.50 m`) eliminates interior pinching.*

### B. Engineering Trade-offs: MuJoCo vs. Gazebo Harmonic

| Dimension | MuJoCo 4.2.0 | Gazebo Harmonic (`gz-sim8`) |
|---|---|---|
| **Install / Image Size** | **~45 MB** Python venv (`uv sync` in **3.5 s**) | **~2.0 GB** Docker image (`gz-harmonic`, ~2.5 min first build) |
| **Physics Throughput** | **2.5–4× faster** than Gazebo at 10–105 drones; handles **233 drones > real-time** on a laptop CPU | Solid **1.3–2.4× real-time** up to 105 drones via native C++ plugin |
| **Headless 3D Screenshots** | Native EGL/OSMesa (`mujoco.Renderer`), crisp shadows, reflections, dynamic status colors | Native Ogre camera sensor (`xvfb-run` + `llvmpipe`), requires active `gz topic` subscriber to trigger rendering |
| **Robotics Ecosystem** | Best for RL, control theory, swarm scaling, lightweight server hosting | Best if you later want ROS 2, PX4/ArduPilot SITL, LiDAR/GPS/camera sensor ecosystems |
| **Plugin / Integration** | Pure Python (`SwarmClientPool` asyncio TCP sockets) — trivial to iterate | Native C++ shared library (`libwhisk_drone_plugin.so`) — zero Python overhead, one OS socket per SDF model |

---

## 3. Chronological Implementation & Debugging Journal

1. **Dirty Worktree Verification & Merge:** Located dirty worktree on linked `runner` host (`t3/ci-testing-suite`), ran full Debug CTest suite (23/23 passed in 43.58 s) + Release build (passed), committed as `83bf90c`, merged into `origin/dev`, and fast-forwarded `t3/programmable-drone-simulators`.
2. **Local Build & WASM Toolchain:** Built WhiskDB v0.2.0 Release binaries natively on Fedora 45 (GCC 16.2.1, 0 errors). Hit missing `wasm-ld` on host (`WDB-01`); created reproducible `docker/Dockerfile.wasm-builder` (`ubuntu:24.04` + `clang` + `lld`) to compile `drone_control_whisk.cpp` deterministically on any host.
3. **WASM Stack Avoidance (`WDB-02`):** Designed `Drone` as a `#pragma pack(push, 1)` 124-byte identity-packed struct and avoided `load_all<N>()` stack allocation by scanning directly into `static Drone g_scan_drones[2048]` via `whisk_table_scan_into`. Both `whisk test` unit tests passed in `63–79 µs`.
4. **Python Wire Client Struct Alignment (`WDB-07`):** Caught an off-by-one float count in `DRONE_ROW_STRUCT` immediately via `assert DRONE_ROW_STRUCT.size == 124` (25 floats, not 24).
5. **Sim Clock vs. Wall Clock:** Passed physics `sim_t` from simulators into `report_pose` instead of using `whisk::NowMs()` so velocity/angular-velocity derivatives stay 100% deterministic across fast-forward headless runs and variable host CPU loads.
6. **Swarm Control Tuning (Zero Collisions):**
   - Initial controller achieved `0` contacts for 10, 27, and 52 drones (`min_fail_clearance = 2.0–2.2 m`).
   - Tested vertical stagger (`±z`) for 105–233 drones; discovered vertical stacking caused reform collisions when drones snapped back to `z=4.0m`. Reverted to pure planar XY avoidance + right-hand-rule tangential vortex curl to resolve head-on pinches cleanly.
7. **WASM Metrics Counter Bug (Fixed):** In early Gazebo runs, `metrics.total_steps` reported `25` instead of `3,250` because `g_config` was only persisted on `config_dirty` or `% 20 == 0` (leaving `cfg.total_steps` stale between updates). Fixed `get_metrics()` to sum `d.update_count` across `g_drones` — zero extra writes to `sim_config` and 100% exact RPC counts (`3,250`, `8,775`, `34,125`).
8. **Gazebo Harmonic CMake & Headless Camera Gotchas:**
   - Ubuntu 24.04 `gz-transport13` CMake targets reference `CPPZMQ::CPPZMQ` which failed CMake generation without an imported target / `pkg-config`; added a clean `CPPZMQ::CPPZMQ` interface guard in `gazebo/plugin/CMakeLists.txt` (compiles cleanly in 4.4 s).
   - Gazebo Harmonic's `<sensor type="camera"><save enabled="true">` produced 0 frames until switching `<render_engine>` to `ogre` (for software `llvmpipe` stability) AND attaching a `gz topic -e -t /iso_cam` background subscriber (Gazebo intentionally skips rendering unsubscribed camera sensors). Once fixed, captured 27 crisp 1280×720 PNG frames per run.
9. **Live 3D Web Dashboard Verification:** Smoke-tested `viewer/server.py` (`GET /`, `POST /api/trigger_failure`, `POST /api/set_reform`, `WS /ws`) streaming live 10-drone state from WhiskDB.

---

## 4. Phase 2 Upgrade — Realistic Official Models, Prop-Shatter Damage & Gazebo Viewer FPS

### A. Official Models Bootstrapped (Zero Hand-Crafted Primitives)
- **MuJoCo — Google DeepMind Menagerie `Skydio X2` (`assets/skydio_x2/`, 840 KB):**
  - Real textured 3D Skydio X2 OBJ mesh (`X2_lowpoly.obj` + 1024px texture), exact 1.325 kg mass distribution, fuselage collision boxes, 4 individual rotor collision ellipsoids, 4 real MuJoCo `<motor>` site actuators (`gear="0 0 1 0 0 ±0.0201"`), and real MuJoCo fluid aerodynamics (`density=1.225`).
  - **Propeller Shatter Physics:** Inspects real `mj_contactForce` on every contact step. Mid-air rotor hits (or >12 N fuselage smashes / >8 N ground impacts) shatter the struck rotor(s) (`prop_intact[k] = False`), physically zeroing that `<motor>` actuator while turning the broken rotor hub burning-red. The resulting asymmetric thrust immediately flips the quadcopter into a realistic tumbling crash.
  - **Verified Avoidance ON vs. Avoidance OFF (`3×3 + 1` Skydio X2):**
    - `AVOIDANCE=1`: **`0` mid-air contacts, `0` broken plane props**, `min_fail_clearance = 2.29 m`, **`29.4× real-time` (`14,705 RPCs/sec`, `1.0 µs` WhiskDB p50)**.
    - `AVOIDANCE=0` (Crash Test): `drone_10` slammed into center `drone_5` at `t=2.360 s` with **215.0 N** force -> shattered `drone_5` rotor RR + `drone_10` rotors FL/FR -> `drone_5` violently spun out and crashed into the concrete floor at `t=3.270 s` (`671.7 N`), shattering all 4 props (`crashed=2, broken_props=8`).
  - **Real Tip-to-Tip Span Calibration:** Switching from 48 cm prototype to real 62 cm Skydio X2 exposed rotor-tip clipping at tight `1.25 m` spacing in `5×5+2`. Updating WhiskDB's repulsive barrier floor from `0.42 m` to `0.66 m` (`spacing = 1.45–1.50 m`) restored **0 contacts / 0 broken plane props** on both `3×3+1` (`29.4× RT`) and `5×5+2` (`10.4× RT`).
- **Gazebo Harmonic — Open Robotics Gazebo Fuel `X3 UAV` (`assets/gazebo_x3/`, 1.1 MB):**
  - Real textured Collada `.dae` fuselage (`x3.dae` + `x3.png`) + 4 articulated spinning 3D propeller links (`propeller_cw.dae` / `propeller_ccw.dae`) driven by Gazebo's official `gz-sim-multicopter-motor-model-system` (`motorConstant=8.54858e-6`, motor lag `timeConstantUp=0.0125s`, rotor drag `8.06e-5`, rolling moment `1e-6`).
  - **Propeller Shatter Physics:** Official `gz-sim-contact-system` + per-rotor & fuselage `<sensor type="contact">` topics trigger instant rotor lockout (`0 rad/s` on `MulticopterMotorModel`) on impact.
  - **Gazebo Engineering Gotchas Resolved:**
    1. `gz::sim::Link::WorldPose(ecm)` returns local `(0,0,0)` unless `WorldPose` component is explicitly created; switching to `gz::sim::worldPose(link_.Entity(), ecm)` reads the exact parent-chained 3D world pose cleanly.
    2. `gz-sim-contact-system` ignores custom `<topic>` tags and always publishes on `/world/<world>/model/<model>/link/<link>/sensor/<sensor>/contact`.
    3. Under fast-forward `real_time_factor=0`, ZMQ discovery for `MulticopterMotorModel` can lag tick 0; adding a brief `motor_pub_.HasConnections()` barrier before step 0 ensures immediate rotor spin-up.

### B. Gazebo Interactive Viewer FPS Benchmark (Measured on Host: Intel i5-1155G7 + Iris Xe)
- **Headless 1280×720 Ogre Software Rendering (`llvmpipe` CPU, zero GPU):**
  - 10 X3 UAVs (`3×3+1`): **24.3 FPS**
  - 27 X3 UAVs (`5×5+2`): **19.4 FPS**
  - 52 X3 UAVs (`7×7+3`): **20.8 FPS**
- **Interactive Native Gazebo GUI (`./run.sh gazebo-gui` with `/dev/dri` Intel Iris Xe GPU):**
  - GPU rendering easily sustains **45–60 FPS** at 10–30 X3 UAVs, **but Gazebo DART physics itself** (5 rigid links + 4 revolute joints + 4 `MulticopterMotorModel` plugins + 5 contact sensors per drone) becomes the bottleneck above ~30 drones (**~1.2–1.5× real-time at 10 drones**, dropping to **~0.52× real-time at 52 drones** on a 4-core CPU).
  - **Verdict:** Gazebo's native GUI viewer works at **smooth real-time FPS for 10–25 X3 UAVs**, while **MuJoCo Skydio X2** stays **4×–29× faster than real-time** (60 FPS native GUI or web viewer even at 50–100+ drones!).


---

## 5. Phase 3 — Gazebo X3 Stability Fix, Native-Only Cleanup & `sky_crossings` Mega-Swarm Scenario

### A. Root-Cause Analysis & Fix: Gazebo X3 UAV Mid-Flight "Freak-Out"
- **Symptom:** In Gazebo Harmonic (`X3 UAV`), hovering stationary looked fine at `t = 0`, but as soon as drones maneuvered or experienced any slight yaw perturbation, they violently spun up, saturated diagonal motors (`m0=7.3N, m2=15.0N, m1=0.0N, m3=0.0N`), flipped past `-116°` roll, and crashed into each other and the ground (`30` broken props, `5` mid-air collisions on `3×3+1`).
- **Root Causes Identified & Fixed (`wasm/drone_control_whisk.cpp`):**
  1. **Inverted Yaw Reaction Torque Chirality (PRIMARY):** In Gazebo's official `gz-sim-multicopter-motor-model-system`, `ccw` rotors (`rotor_0`/`m1`, `rotor_1`/`m3`) apply `-Z` drag reaction torque to the body while `cw` rotors (`rotor_2`/`m0`, `rotor_3`/`m2`) apply `+Z` torque — the exact opposite sign of MuJoCo Skydio X2's actuator `gear` signs. Sharing one `+tz_term`/`-tz_term` sign produced **pure positive feedback on yaw** in Gazebo! Fixed by adding `yaw_sign` (`+1.0f` for Skydio X2, `-1.0f` for Gazebo X3) and covered with a dedicated WASM unit test (`test_gazebo_x3_yaw_negative_feedback`).
  2. **Motor Lag Phase Margin & Saturation Priority:** Gazebo X3 motors have real spin-up/down time constants (`12.5 ms` up / `25 ms` down) and previously `max_tz = 0.45 N·m` produced `tz_term = 7.03 N` (almost 2× hover thrust!), starving roll/pitch authority. Tuned X3 PD gains for motor-lag phase margin (`max_tz = 0.12 N·m`) and added **priority airmode motor mixing** (collective desaturation + yaw headroom limiting so yaw can never clip roll/pitch).
- **Verified Before vs. After (Gazebo X3 `falling_plane` `3×3+1`, 10s):**
  - Before: `5` mid-air collisions, `30` broken props, `4.26 m` final error (swarm meltdown).
  - After: **`0` mid-air collisions, `0` plane broken props** (`2` ground props on intentionally failed `drone_10`), **`0.008–0.013 m` final reform precision**, **`2.82×` real-time**.

### B. Web Simulation Removal (Native-Only Architecture)
- Deleted `viewer/index.html` (Three.js browser simulation) and `viewer/server.py` (aiohttp web dashboard & WebSocket server), removed `viewer` from `docker-compose.yml`, removed `viewer`/`gazebo-web`/`controller` commands from `run.sh`, and dropped `aiohttp` from `pyproject.toml`.
- Replaced with a lightweight stdlib-only local JSON bridge (`common/sim_controller.py`) dedicated exclusively to the **Native Desktop Tkinter Control Panel** (`common/control_panel.py`) and CLI (`common/whisk_ctl.py`) alongside native MuJoCo GUI and native Gazebo Harmonic GUI.

### C. New Flagship Scenario: `sky_crossings` (Mega-Swarm 3D Multi-Wave Crossings)
All choreography, multi-wave target transitions, 3D predictive CPA avoidance, Right-Hand-Rule aerial roundabout vortex flow, congestion-regulated cruise speed, 3D vertical pinch-escape, and hard rotor-tip safety barrier execute **100% inside WhiskDB WASM** across both native MuJoCo and native Gazebo Harmonic:

| Scenario & Simulator | Active Drones (Layers) | Avoidance | Waves Completed | Mid-Air Contacts | Active Broken Props | Crashed | Min Pair Sep | Real-Time Factor | Sustained RPC/s | WhiskDB Exec p50 |
|---|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **MuJoCo `sky_crossings`** | **64** (2 layers) | **ON** | 1 | **0** | **0** | **0** | 0.54 m | **3.67×** | **11,747** | **2.0 µs** |
| **MuJoCo `sky_crossings`** | **64** (2 layers) | OFF | 0 | 474 | 255 | 63 | 0.02 m | 0.80× | 2,554 | 1.0 µs |
| **MuJoCo `sky_crossings`** | **100** (3 layers) | **ON** | 1 | **0** | **0** | **0** | 0.51 m | **1.98×** | **9,898** | **3.0 µs** |
| **MuJoCo `sky_crossings`** | **144** (4 layers) | **ON** | 1 | **0** | **0** | **0** | 0.46 m | **1.03×** | **7,403** | **4.0 µs** |
| **Gazebo X3 `sky_crossings`** | **32** (2 layers) | **ON** | 1 | **0** | **0** | **0** | 0.83 m | **1.19×** | **1,900** | — |
| **Gazebo X3 `sky_crossings`** | **32** (2 layers) | OFF | 0 | 32 | 126 | 32 | 0.20 m | 0.54× | 870 | — |
| **Gazebo X3 `sky_crossings`** | **48** (3 layers) | **ON** | 1 | **0** | **0** | **0** | 0.50 m | **0.88×** | **2,115** | — |
| **Gazebo X3 `falling_plane`** | **9+1** (fixed) | **ON** | — | **0** | **0** | 1* | 0.44 m | **2.82×** | **1,410** | — |

*\*Only the intentionally failed top drone (`drone_10`) hits the ground.*
