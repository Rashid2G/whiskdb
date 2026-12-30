#!/usr/bin/env python3
"""Reproducible Gazebo Harmonic X3 UAV 3D Drone Swarm Runner powered by WhiskDB.

Uses Open Robotics' official Gazebo Fuel X3 UAV 3D meshes + official
`gz-sim-multicopter-motor-model-system` + `gz-sim-contact-system` prop-shatter damage!
Supports BOTH scenarios:
  - `sky_crossings` : Mega-Swarm 3D Multi-Wave Crossings (Antipodal Vortex,
                      4-Squadron Highway Crossfire, 3D Double-Helix Inversion)
  - `falling_plane` : Tight formation plane evading failing top drone(s)
Supports BOTH headless mode (with Ogre camera PNG capture) AND native interactive
Gazebo Harmonic GUI viewer (`--gui`).
"""

from __future__ import annotations

import argparse
import json
import math
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import List

SIM_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(SIM_ROOT))
sys.path.insert(0, str(Path(__file__).resolve().parent))

from common.whisk_client import WAVE_NAMES, WhiskTcpClient  # noqa: E402
from sdf_gen import generate_sdf  # noqa: E402


def run_gazebo(args: argparse.Namespace) -> dict:
    wasm_path = Path(args.wasm)
    if not wasm_path.exists():
        raise FileNotFoundError(f"WASM module not found: {wasm_path}")

    admin = WhiskTcpClient(args.host, args.port)
    admin.connect()
    if not admin.ping():
        raise RuntimeError("WhiskDB PING failed")

    if not args.no_publish:
        version, sha = admin.publish_module(args.module, wasm_path.read_bytes())
        print(f"[whiskdb] Published '{args.module}' v{version} (sha256={sha[:12]}...)")

    # Select Profile 1 = Official Open Robotics Gazebo X3 UAV (1.52 kg, yaw_sign=-1)
    admin.set_vehicle_profile(1, module=args.module)
    admin.set_avoidance(bool(args.avoidance), module=args.module)

    if args.scenario == "sky_crossings":
        total_drones, cfg_us = admin.configure_crossing(
            swarm_count=args.drones,
            arena_radius=args.arena_radius,
            cruise_speed=args.cruise_speed,
            layers=args.layers,
            failing_count=args.failing,
            auto_cycle=bool(args.auto_cycle),
            module=args.module,
        )
        cfg_row = admin.get_config(module=args.module)
        print(
            f"[whiskdb] Configured Gazebo X3 UAV SKY-CROSSINGS: {args.drones} active + {args.failing} failing = "
            f"{total_drones} drones (layers={cfg_row.swarm_layers}, radius={cfg_row.arena_radius:.1f}m, "
            f"speed={cfg_row.cruise_speed:.1f}m/s, avoidance={bool(args.avoidance)}) in {cfg_us} us"
        )
    else:
        total_drones, cfg_us = admin.configure_swarm(
            plane_rows=args.rows,
            plane_cols=args.cols,
            failing_count=args.failing,
            plane_spacing=args.spacing,
            plane_altitude=args.plane_alt,
            failing_altitude=args.failing_alt,
            reform_enabled=bool(args.reform),
            module=args.module,
        )
        cfg_row = admin.get_config(module=args.module)
        print(
            f"[whiskdb] Configured Gazebo X3 UAV FALLING-PLANE {args.rows}x{args.cols} ({args.rows * args.cols}) + "
            f"{args.failing} failing = {total_drones} drones "
            f"(reform={bool(args.reform)}, avoidance={bool(args.avoidance)}) in {cfg_us} us"
        )

    tables = admin.list_tables()
    drones_tid = tables["drones"]
    initial_rows = sorted(admin.scan_drones(drones_tid), key=lambda r: r.id)

    tmp_dir = Path(tempfile.mkdtemp(prefix="whisk_gz_"))
    cam_dir = ""
    if args.screenshots and not args.gui:
        shot_dir = Path(args.screenshots)
        shot_dir.mkdir(parents=True, exist_ok=True)
        cam_dir = str(shot_dir / "raw_camera")
        Path(cam_dir).mkdir(parents=True, exist_ok=True)

    mesh_dir = str(SIM_ROOT / "assets" / "gazebo_x3" / "meshes")
    sdf_xml = generate_sdf(
        [(r.id, r.role, r.group_id, r.home_x, r.home_y, r.home_z) for r in initial_rows],
        whisk_host=args.host,
        whisk_port=args.port,
        module_name=args.module,
        ctrl_hz=args.ctrl_hz,
        plane_altitude=cfg_row.plane_altitude,
        failing_altitude=cfg_row.failing_altitude,
        scenario=args.scenario,
        arena_radius=cfg_row.arena_radius,
        camera_save_dir=cam_dir,
        realtime=args.gui or args.realtime,
        mesh_dir=mesh_dir,
    )
    world_path = tmp_dir / "whiskdb_x3_swarm.sdf"
    world_path.write_text(sdf_xml)

    iterations = int(round(args.duration / 0.005))  # 200 Hz DART physics
    auto_start = bool(args.auto_start)
    cmd: List[str] = []
    if not args.gui:
        if cam_dir and shutil.which("xvfb-run"):
            cmd.extend(["xvfb-run", "-a", "-s", "-screen 0 1280x720x24"])
        cmd.extend(["gz", "sim", "-s"])
        if auto_start:
            cmd.append("-r")
        if args.duration > 0 and not args.forever:
            cmd.extend(["--iterations", str(iterations)])
        if cam_dir:
            cmd.append("--headless-rendering")
    else:
        cmd.extend(["gz", "sim"])
        if auto_start:
            cmd.append("-r")
        if args.duration > 0 and not args.forever:
            cmd.extend(["--iterations", str(iterations)])
    cmd.append(str(world_path))

    env = os.environ.copy()
    plugin_dir = args.plugin_dir or str(Path(__file__).resolve().parent / "plugin" / "build")
    existing_plug = env.get("GZ_SIM_SYSTEM_PLUGIN_PATH", "")
    env["GZ_SIM_SYSTEM_PLUGIN_PATH"] = f"{plugin_dir}:{existing_plug}" if existing_plug else plugin_dir
    if cam_dir and not args.gui:
        env.setdefault("LIBGL_ALWAYS_SOFTWARE", "1")
        env.setdefault("MESA_GL_VERSION_OVERRIDE", "3.3")

    print(f"[gazebo] Launching: {' '.join(cmd)}")
    cam_sub = None
    if cam_dir:
        cam_sub = subprocess.Popen(
            ["gz", "topic", "-e", "-t", "/iso_cam"],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

    wall_start = time.perf_counter()
    proc = subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    prop_damage_lines: List[str] = []
    collision_lines: List[str] = []
    gz_tail: List[str] = []

    def _drain_stdout() -> None:
        assert proc.stdout is not None
        for line in proc.stdout:
            s = line.rstrip()
            gz_tail.append(s)
            if len(gz_tail) > 80:
                gz_tail.pop(0)
            if "[GAZEBO PROP SHATTER" in s:
                prop_damage_lines.append(s)
                print(s, flush=True)
            elif "[GAZEBO COLLISION" in s:
                collision_lines.append(s)
                print(s, flush=True)

    reader_thread = threading.Thread(target=_drain_stdout, daemon=True)
    reader_thread.start()

    failure_sent = (args.fail_at < 0 or args.failing <= 0)
    min_plane_pair_dist = 999.0
    min_fail_to_plane_dist = 999.0
    last_log_t = -1.0

    try:
        while proc.poll() is None:
            rows = admin.scan_drones(drones_tid)
            if not rows:
                time.sleep(0.02)
                continue
            sim_t = max(r.last_sim_t for r in rows)

            if sim_t + 0.05 < last_log_t:
                last_log_t = -1.0
                failure_sent = (args.fail_at < 0 or args.failing <= 0)
                min_plane_pair_dist = 999.0
                min_fail_to_plane_dist = 999.0
                prop_damage_lines.clear()
                collision_lines.clear()

            if not failure_sent and args.fail_at >= 0 and sim_t >= args.fail_at:
                admin.trigger_failure(True, module=args.module)
                failure_sent = True
                print(f"[gazebo t={sim_t:.2f}s] >>> TRIGGERED INTENTIONAL FAILURE ON TOP DRONE(S) <<<", flush=True)

            active_rows = [r for r in rows if r.role == 0]
            fail_rows = [r for r in rows if r.role == 1]

            for i in range(len(active_rows)):
                a = active_rows[i]
                for j in range(i + 1, len(active_rows)):
                    b = active_rows[j]
                    d = math.sqrt((a.x - b.x) ** 2 + (a.y - b.y) ** 2 + (a.z - b.z) ** 2)
                    if d < min_plane_pair_dist:
                        min_plane_pair_dist = d
                for f in fail_rows:
                    if f.z > 0.5:
                        df = math.sqrt((a.x - f.x) ** 2 + (a.y - f.y) ** 2 + (a.z - f.z) ** 2)
                        if df < min_fail_to_plane_dist:
                            min_fail_to_plane_dist = df

            if sim_t - last_log_t >= 0.5:
                last_log_t = sim_t
                evading = sum(1 for r in active_rows if r.status == 1)
                reforming = sum(1 for r in active_rows if r.status == 2)
                crashed = sum(1 for r in rows if r.status == 4)
                if args.scenario == "sky_crossings":
                    m = admin.get_metrics(module=args.module)
                    wname = WAVE_NAMES.get(m.wave_index % 4, "Wave")
                    print(
                        f"[gazebo t={sim_t:5.2f}s] wave={m.wave_index} ({wname}) | evading={evading:3d} "
                        f"in_transit={reforming:3d} crashed={crashed:2d} | broken_props={len(prop_damage_lines):2d} | "
                        f"min_sep={min_plane_pair_dist:.2f}m",
                        flush=True,
                    )
                else:
                    fail_z = min((r.z for r in fail_rows), default=0.0)
                    print(
                        f"[gazebo t={sim_t:5.2f}s] fail_z={fail_z:5.2f}m | evading={evading:3d} "
                        f"reforming={reforming:3d} crashed={crashed:2d} | broken_props={len(prop_damage_lines):2d} | "
                        f"min_plane_sep={min_plane_pair_dist:.2f}m min_fail_sep={min_fail_to_plane_dist:.2f}m",
                        flush=True,
                    )
            time.sleep(0.03)

        reader_thread.join(timeout=3.0)
        if proc.returncode != 0:
            print(f"[gazebo] WARNING: gz sim exited with code {proc.returncode}:\n" + "\n".join(gz_tail[-25:]))
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5)
        if cam_sub is not None and cam_sub.poll() is None:
            cam_sub.terminate()
            try:
                cam_sub.wait(timeout=2)
            except Exception:
                cam_sub.kill()

    wall_total = time.perf_counter() - wall_start
    metrics = admin.get_metrics(module=args.module)
    db_stats = admin.stats()
    final_rows = admin.scan_drones(drones_tid)
    goal_errs = [
        math.sqrt((r.x - r.cmd_x) ** 2 + (r.y - r.cmd_y) ** 2 + (r.z - r.cmd_z) ** 2)
        for r in final_rows
        if r.role == 0
    ]
    mean_final_err = sum(goal_errs) / len(goal_errs) if goal_errs else 0.0

    saved_frames: List[str] = []
    if cam_dir and Path(cam_dir).exists():
        saved_frames = sorted(str(p) for p in Path(cam_dir).glob("*.png"))

    summary = {
        "simulator": "gazebo-harmonic-x3",
        "scenario": args.scenario,
        "model": "Open Robotics Gazebo Fuel X3 UAV (1.52 kg) + MulticopterMotorModel",
        "total_drones": total_drones,
        "active_drones": metrics.plane_count,
        "failing_drones": metrics.failing_count,
        "waves_completed": metrics.wave_index,
        "reform_enabled": bool(args.reform),
        "avoidance_enabled": bool(args.avoidance),
        "duration_s": args.duration,
        "ctrl_hz": args.ctrl_hz,
        "wall_time_s": round(wall_total, 3),
        "realtime_factor": round(args.duration / max(wall_total, 1e-6), 2),
        "total_rpcs": metrics.total_steps,
        "throughput_rpcs_per_sec": round(metrics.total_steps / max(wall_total, 1e-6), 1),
        "broken_props_total": len(prop_damage_lines),
        "midair_collision_events": len(collision_lines),
        "whiskdb_collision_count": metrics.collision_count,
        "evasion_events": metrics.evasion_events,
        "crashed_drones": metrics.crashed_count,
        "min_active_pair_dist_m": round(min_plane_pair_dist, 3),
        "min_fail_to_plane_dist_m": round(min_fail_to_plane_dist, 3),
        "mean_final_goal_err_m": round(mean_final_err, 3),
        "whiskdb_lsn": db_stats["current_lsn"],
        "camera_frames_count": len(saved_frames),
        "prop_damage_log": prop_damage_lines[:20],
    }
    print("\n=== GAZEBO HARMONIC X3 UAV SIMULATION SUMMARY ===")
    print(json.dumps(summary, indent=2))
    if args.out_json:
        Path(args.out_json).parent.mkdir(parents=True, exist_ok=True)
        Path(args.out_json).write_text(json.dumps(summary, indent=2))

    shutil.rmtree(tmp_dir, ignore_errors=True)
    admin.close()
    return summary


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description="Gazebo Harmonic X3 UAV 3D Drone Swarm Simulation powered by WhiskDB")
    p.add_argument("--host", default=os.environ.get("WHISKDB_HOST", "127.0.0.1"))
    p.add_argument("--port", type=int, default=int(os.environ.get("WHISKDB_PORT", "8080")))
    p.add_argument("--module", default="drone_sim")
    p.add_argument("--wasm", default=str(SIM_ROOT / "wasm" / "build" / "drone_control_whisk.wasm"))
    p.add_argument("--no-publish", action="store_true")
    p.add_argument("--plugin-dir", default="/opt/whisk-gz-plugin")
    p.add_argument("--scenario", choices=["falling_plane", "sky_crossings"], default="sky_crossings")
    # Sky-Crossings parameters
    p.add_argument("--drones", type=int, default=32, help="Active drone count for sky_crossings")
    p.add_argument("--layers", type=int, default=2, help="Altitude layers for sky_crossings")
    p.add_argument("--arena-radius", type=float, default=None, help="Arena radius (m) for sky_crossings (auto-scales with drone count)")
    p.add_argument("--cruise-speed", type=float, default=3.2, help="Target cruise speed (m/s) for sky_crossings")
    p.add_argument("--auto-cycle", type=int, choices=[0, 1], default=1)
    # Falling-Plane parameters
    p.add_argument("--rows", type=int, default=3)
    p.add_argument("--cols", type=int, default=3)
    p.add_argument("--failing", type=int, default=None)
    p.add_argument("--spacing", type=float, default=1.45)
    p.add_argument("--plane-alt", type=float, default=4.0)
    p.add_argument("--failing-alt", type=float, default=10.0)
    p.add_argument("--reform", type=int, choices=[0, 1], default=1)
    p.add_argument("--avoidance", type=int, choices=[0, 1], default=1)
    p.add_argument("--fail-at", type=float, default=1.2)
    p.add_argument("--auto-start", type=int, choices=[0, 1], default=1, help="1=run immediately (-r), 0=start paused at t=0")
    p.add_argument("--no-auto-start", action="store_true", help="Alias for --auto-start 0 (start paused)")
    p.add_argument("--duration", type=float, default=12.0)
    p.add_argument("--ctrl-hz", type=float, default=50.0)
    p.add_argument("--realtime", action="store_true")
    p.add_argument("--gui", action="store_true", help="Launch native Gazebo Harmonic interactive GUI viewer")
    p.add_argument("--forever", action="store_true", help="Keep GUI open indefinitely until closed")
    p.add_argument("--screenshots", default="")
    p.add_argument("--out-json", default="")
    ns = p.parse_args()
    if ns.no_auto_start:
        ns.auto_start = 0
    if ns.failing is None:
        ns.failing = 0 if ns.scenario == "sky_crossings" else 1
    if ns.arena_radius is None:
        if ns.drones >= 44:
            ns.arena_radius = 9.5
        else:
            ns.arena_radius = 8.5
    return ns


if __name__ == "__main__":
    run_gazebo(parse_args())
