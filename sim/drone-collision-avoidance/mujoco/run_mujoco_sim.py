#!/usr/bin/env python3
"""Reproducible MuJoCo 3D Skydio X2 Drone Swarm Simulation powered by WhiskDB.

Uses Google DeepMind's official MuJoCo Menagerie Skydio X2 textured 3D mesh,
real MuJoCo `<motor>` site actuators, real fluid aerodynamics, AND genuine
per-rotor propeller shatter damage on mid-air / high-force collisions!

Supports BOTH native scenarios computed 100% inside WhiskDB:
  - `sky_crossings` : High-density 3D multi-wave crossings mega-swarm
                      (Antipodal Vortex Swap -> 4-Squadron Highway Crossfire ->
                       3D Double-Helix Vertical Inversion -> Return Implosion)
  - `falling_plane` : Tight formation plane evading failing top drone(s)

Live Interactive Controls (when --gui or --ctrl-port is used):
  - Full local HTTP Control API (Play/Pause/Step, instant in-place Reset,
    Auto-Start toggle, Auto-Fail timer, Speed multiplier, Scenario/Scale Respawn)
  - Direct keyboard hotkeys inside the MuJoCo native GUI window:
      Space / P : Play / Pause
      R         : Reset whole scenario (repairs props + resets WhiskDB)
      N         : Single-step (+50 ms) while paused
      W         : Advance to Next Wave (in sky_crossings)
      F         : Trigger / Recover top drone failure
      G         : Toggle Reform ON / OFF
      V         : Toggle Avoidance ON / OFF (prop-shatter crash demo)
      [ / ]     : Slower / Faster simulation speed
"""

from __future__ import annotations

import argparse
import json
import os
import queue
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

import numpy as np

SIM_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(SIM_ROOT))
sys.path.insert(0, str(Path(__file__).resolve().parent))

from common.sim_settings import load_settings, save_settings  # noqa: E402
from common.whisk_client import (  # noqa: E402
    WAVE_NAMES,
    MotorCommand,
    SwarmClientPool,
    WhiskTcpClient,
)
from mjcf_gen import generate_mjcf  # noqa: E402

ROTOR_NAMES = ("FL", "FR", "RR", "RL")
ROTOR_IMPACT_FORCE_N = 3.0
BODY_IMPACT_FORCE_N = 12.0

SPEED_PRESETS = (0.25, 0.5, 1.0, 2.0, 0.0)


def try_create_renderer(mujoco_mod, model, width: int = 1280, height: int = 720):
    try:
        return mujoco_mod.Renderer(model, height=height, width=width)
    except Exception as exc:
        print(f"[mujoco] Offscreen renderer unavailable ({exc}); continuing without PNG capture.")
        return None


def save_screenshot(renderer, data, camera_name: str, out_path: Path) -> bool:
    if renderer is None:
        return False
    from PIL import Image

    renderer.update_scene(data, camera=camera_name)
    pixels = renderer.render()
    out_path.parent.mkdir(parents=True, exist_ok=True)
    Image.fromarray(pixels).save(out_path)
    return True


class MuJoCoControlBridge:
    """Thread-safe control bridge & lightweight local JSON API for live MuJoCo GUI."""

    def __init__(self, initial_cfg: Dict[str, Any], auto_start: bool, auto_fail: bool, fail_at: float, speed: float) -> None:
        self.lock = threading.Lock()
        self.cmd_queue: "queue.Queue[Tuple[str, Dict[str, Any]]]" = queue.Queue()
        self.config: Dict[str, Any] = dict(initial_cfg)
        self.paused: bool = not auto_start
        self.auto_start: bool = auto_start
        self.auto_fail: bool = auto_fail
        self.fail_at: float = fail_at
        self.speed: float = speed
        self.live_stats: Dict[str, Any] = {
            "mode": "mujoco-skydio-x2-gui",
            "sim_t": 0.0,
            "paused": self.paused,
            "auto_start": self.auto_start,
            "auto_fail": self.auto_fail,
            "fail_at": self.fail_at,
            "speed": self.speed,
            "exec_us_p50": 0.0,
            "rtt_us_p50": 0.0,
            "tick_ms": 0.0,
            "physics_contacts": 0,
            "broken_props": 0,
            "active_clients": 0,
            "supports_speed": True,
            "supports_step": True,
        }
        self._httpd: Optional[ThreadingHTTPServer] = None

    def enqueue(self, action: str, payload: Optional[Dict[str, Any]] = None) -> None:
        self.cmd_queue.put((action, payload or {}))

    def snapshot(self) -> Dict[str, Any]:
        with self.lock:
            return {
                "ok": True,
                "config": dict(self.config),
                "runner": dict(self.live_stats),
            }

    def start_http(self, port: int) -> None:
        bridge = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, format: str, *args: Any) -> None:  # noqa: A002
                return

            def _send_json(self, code: int, obj: Dict[str, Any]) -> None:
                raw = json.dumps(obj).encode("utf-8")
                self.send_response(code)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(raw)))
                self.end_headers()
                self.wfile.write(raw)

            def _read_json(self) -> Dict[str, Any]:
                length = int(self.headers.get("Content-Length", "0") or "0")
                if length <= 0:
                    return {}
                raw = self.rfile.read(length)
                try:
                    val = json.loads(raw.decode("utf-8"))
                    return val if isinstance(val, dict) else {}
                except Exception:
                    return {}

            def do_GET(self) -> None:  # noqa: N802
                if self.path in ("/api/sim/status", "/health"):
                    self._send_json(200, bridge.snapshot())
                else:
                    self._send_json(404, {"ok": False, "error": "not found"})

            def do_POST(self) -> None:  # noqa: N802
                body = self._read_json()
                if self.path == "/api/sim/play":
                    bridge.enqueue("play")
                    self._send_json(200, {"ok": True, "paused": False})
                elif self.path == "/api/sim/pause":
                    bridge.enqueue("pause")
                    self._send_json(200, {"ok": True, "paused": True})
                elif self.path == "/api/sim/toggle_pause":
                    bridge.enqueue("toggle_pause")
                    self._send_json(200, {"ok": True})
                elif self.path == "/api/sim/step":
                    steps = max(1, min(200, int(body.get("steps", 10))))
                    bridge.enqueue("step", {"steps": steps})
                    self._send_json(200, {"ok": True, "steps": steps})
                elif self.path == "/api/sim/reset":
                    bridge.enqueue("reset", body)
                    self._send_json(200, {"ok": True, "reset": True})
                elif self.path == "/api/sim/speed":
                    spd = max(0.0, float(body.get("speed", 1.0)))
                    bridge.enqueue("speed", {"speed": spd})
                    self._send_json(200, {"ok": True, "speed": spd})
                elif self.path == "/api/sim/auto_start":
                    bridge.enqueue("auto_start", body)
                    self._send_json(200, {"ok": True, **body})
                elif self.path == "/api/sim/configure":
                    bridge.enqueue("configure", body)
                    self._send_json(200, {"ok": True, "rebuilding": True})
                else:
                    self._send_json(404, {"ok": False, "error": "not found"})

        ThreadingHTTPServer.allow_reuse_address = True
        self._httpd = ThreadingHTTPServer(("127.0.0.1", port), Handler)
        t = threading.Thread(target=self._httpd.serve_forever, daemon=True)
        t.start()
        print(f"[mujoco] Live control bridge listening on http://127.0.0.1:{port}", flush=True)

    def stop_http(self) -> None:
        if self._httpd is not None:
            try:
                self._httpd.shutdown()
                self._httpd.server_close()
            except Exception:
                pass
            self._httpd = None


def run_simulation(args: argparse.Namespace) -> dict:
    if not args.gui and not os.environ.get("MUJOCO_GL"):
        os.environ["MUJOCO_GL"] = "osmesa"

    import mujoco

    wasm_path = Path(args.wasm)
    if not wasm_path.exists():
        raise FileNotFoundError(f"WASM module not found: {wasm_path}")

    saved = load_settings()
    if args.gui:
        auto_start = saved["auto_start"] if args.auto_start is None else bool(args.auto_start)
        if args.auto_fail is None:
            auto_fail = (args.fail_at >= 0.0) if args.fail_at_explicit else saved["auto_fail"]
        else:
            auto_fail = bool(args.auto_fail)
        fail_at = args.fail_at if (args.fail_at_explicit and args.fail_at >= 0.0) else saved["fail_at"]
        speed = saved["speed"] if args.speed is None else float(args.speed)
    else:
        auto_start = True if args.auto_start is None else bool(args.auto_start)
        auto_fail = (args.fail_at >= 0.0) if args.auto_fail is None else bool(args.auto_fail)
        fail_at = max(0.0, args.fail_at) if args.fail_at >= 0.0 else 1.2
        speed = 1.0 if args.speed is None else float(args.speed)

    admin = WhiskTcpClient(args.host, args.port)
    admin.connect()
    if not admin.ping():
        raise RuntimeError("WhiskDB PING failed")

    if not args.no_publish:
        version, sha = admin.publish_module(args.module, wasm_path.read_bytes())
        print(f"[whiskdb] Published '{args.module}' v{version} (sha256={sha[:12]}...)")

    cur_cfg: Dict[str, Any] = {
        "scenario": args.scenario,
        "drones": args.drones,
        "layers": args.layers,
        "arena_radius": args.arena_radius,
        "cruise_speed": args.cruise_speed,
        "auto_cycle": bool(args.auto_cycle),
        "rows": args.rows,
        "cols": args.cols,
        "failing": args.failing,
        "spacing": args.spacing,
        "plane_alt": args.plane_alt,
        "failing_alt": args.failing_alt,
        "reform": bool(args.reform),
        "avoidance": bool(args.avoidance),
        "ctrl_hz": args.ctrl_hz,
    }

    bridge = MuJoCoControlBridge(cur_cfg, auto_start=auto_start, auto_fail=auto_fail, fail_at=fail_at, speed=speed)
    bridge.live_stats["mode"] = "mujoco-skydio-x2-gui" if args.gui else "mujoco-skydio-x2"
    if args.ctrl_port > 0:
        bridge.start_http(args.ctrl_port)

    run_forever = bool(args.forever or (args.gui and args.duration <= 0))

    summary: dict = {}
    rebuild_requested = False

    try:
        while True:
            rebuild_requested = False
            cfg = dict(cur_cfg)
            scenario = str(cfg["scenario"])
            admin.set_vehicle_profile(0, module=args.module)  # 0 = DeepMind Skydio X2 (1.325 kg)
            admin.set_avoidance(bool(cfg["avoidance"]), module=args.module)

            if scenario == "sky_crossings":
                total_drones, cfg_us = admin.configure_crossing(
                    swarm_count=int(cfg["drones"]),
                    arena_radius=float(cfg["arena_radius"]),
                    cruise_speed=float(cfg["cruise_speed"]),
                    layers=int(cfg["layers"]),
                    failing_count=int(cfg["failing"]),
                    auto_cycle=bool(cfg["auto_cycle"]),
                    module=args.module,
                )
                cfg_row = admin.get_config(module=args.module)
                print(
                    f"[whiskdb] Configured Skydio X2 SKY-CROSSINGS: {cfg['drones']} active + {cfg['failing']} failing = "
                    f"{total_drones} drones (layers={cfg_row.swarm_layers}, radius={cfg_row.arena_radius:.1f}m, "
                    f"speed={cfg_row.cruise_speed:.1f}m/s, avoidance={cfg['avoidance']}) in {cfg_us} us",
                    flush=True,
                )
            else:
                total_drones, cfg_us = admin.configure_swarm(
                    plane_rows=int(cfg["rows"]),
                    plane_cols=int(cfg["cols"]),
                    failing_count=int(cfg["failing"]),
                    plane_spacing=float(cfg["spacing"]),
                    plane_altitude=float(cfg["plane_alt"]),
                    failing_altitude=float(cfg["failing_alt"]),
                    reform_enabled=bool(cfg["reform"]),
                    module=args.module,
                )
                cfg_row = admin.get_config(module=args.module)
                print(
                    f"[whiskdb] Configured Skydio X2 FALLING-PLANE {cfg['rows']}x{cfg['cols']} ({cfg['rows'] * cfg['cols']}) + "
                    f"{cfg['failing']} failing = {total_drones} drones "
                    f"(reform={cfg['reform']}, avoidance={cfg['avoidance']}) in {cfg_us} us",
                    flush=True,
                )

            tables = admin.list_tables()
            drones_tid = tables["drones"]
            initial_rows = sorted(admin.scan_drones(drones_tid), key=lambda r: r.id)

            mjcf_xml = generate_mjcf(
                [(r.id, r.role, r.group_id, r.home_x, r.home_y, r.home_z) for r in initial_rows],
                plane_altitude=cfg_row.plane_altitude,
                failing_altitude=cfg_row.failing_altitude,
                scenario=scenario,
                arena_radius=cfg_row.arena_radius,
            )
            model = mujoco.MjModel.from_xml_string(mjcf_xml)
            data = mujoco.MjData(model)
            mujoco.mj_forward(model, data)

            drone_ids = [r.id for r in initial_rows]
            role_by_id = {r.id: r.role for r in initial_rows}
            group_by_id = {r.id: r.group_id for r in initial_rows}
            qpos_adr_map: Dict[int, int] = {}
            led_geom_map: Dict[int, int] = {}
            rotor_geom_map: Dict[int, List[int]] = {}
            rotor_orig_mat: Dict[int, List[int]] = {}
            rotor_orig_size: Dict[int, List[np.ndarray]] = {}
            act_id_map: Dict[int, List[int]] = {}
            geom_to_drone: Dict[int, Tuple[int, int]] = {}

            mat_ids = {
                "plane": mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_MATERIAL, "mat_led_plane"),
                "evade": mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_MATERIAL, "mat_led_evade"),
                "reform": mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_MATERIAL, "mat_led_reform"),
                "fail": mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_MATERIAL, "mat_led_fail"),
                "damaged": mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_MATERIAL, "mat_led_damaged"),
                "crashed": mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_MATERIAL, "mat_led_crashed"),
                "rotor_broken": mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_MATERIAL, "mat_rotor_broken"),
                "squad_0": mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_MATERIAL, "mat_squad_led_0"),
                "squad_1": mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_MATERIAL, "mat_squad_led_1"),
                "squad_2": mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_MATERIAL, "mat_squad_led_2"),
                "squad_3": mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_MATERIAL, "mat_squad_led_3"),
            }

            def default_led_mat(did: int) -> int:
                if role_by_id[did] == 1:
                    return mat_ids["fail"]
                if scenario == "sky_crossings":
                    return mat_ids[f"squad_{group_by_id[did] % 4}"]
                return mat_ids["plane"]

            for did in drone_ids:
                bname = f"drone_{did}"
                jid = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_JOINT, f"j_{bname}")
                qpos_adr_map[did] = int(model.jnt_qposadr[jid])
                led_geom_map[did] = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_GEOM, f"g_{bname}_led")

                rgeoms: List[int] = []
                rmats: List[int] = []
                rsizes: List[np.ndarray] = []
                aids: List[int] = []
                for ridx in range(4):
                    rgid = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_GEOM, f"g_{bname}_r{ridx}")
                    aid = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_ACTUATOR, f"act_{bname}_m{ridx}")
                    rgeoms.append(rgid)
                    rmats.append(int(model.geom_matid[rgid]))
                    rsizes.append(model.geom_size[rgid].copy())
                    aids.append(aid)
                    geom_to_drone[rgid] = (did, ridx)
                rotor_geom_map[did] = rgeoms
                rotor_orig_mat[did] = rmats
                rotor_orig_size[did] = rsizes
                act_id_map[did] = aids

                for bpart in ("body1", "body2", "body3"):
                    bgid = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_GEOM, f"g_{bname}_{bpart}")
                    if bgid >= 0:
                        geom_to_drone[bgid] = (did, -1)

            prop_intact: Dict[int, List[bool]] = {did: [True, True, True, True] for did in drone_ids}
            prop_damage_events: List[dict] = []

            def break_rotor(did: int, ridx: int, sim_t: float, other_label: str, force_n: float) -> None:
                if not prop_intact[did][ridx]:
                    return
                prop_intact[did][ridx] = False
                rgid = rotor_geom_map[did][ridx]
                model.geom_matid[rgid] = mat_ids["rotor_broken"]
                model.geom_size[rgid] = np.array([0.055, 0.025, 0.018])
                ev = {
                    "t": round(sim_t, 3),
                    "drone_id": did,
                    "rotor": ROTOR_NAMES[ridx],
                    "hit_by": other_label,
                    "impact_force_n": round(force_n, 2),
                }
                prop_damage_events.append(ev)
                print(
                    f"[PROP SHATTER t={sim_t:.3f}s] drone_{did} rotor {ROTOR_NAMES[ridx]} SHATTERED "
                    f"(hit={other_label}, F={force_n:.1f}N) -> motor torque lost!",
                    flush=True,
                )

            def reset_in_place(pause_after: bool) -> None:
                mujoco.mj_resetData(model, data)
                hover_init = 1.325 * 9.81 * 0.25
                for did in drone_ids:
                    prop_intact[did] = [True, True, True, True]
                    lgid = led_geom_map[did]
                    model.geom_matid[lgid] = default_led_mat(did)
                    for ridx in range(4):
                        rgid = rotor_geom_map[did][ridx]
                        model.geom_matid[rgid] = rotor_orig_mat[did][ridx]
                        model.geom_size[rgid] = rotor_orig_size[did][ridx].copy()
                        data.ctrl[act_id_map[did][ridx]] = hover_init
                mujoco.mj_forward(model, data)
                prop_damage_events.clear()
                admin.reset_scenario(module=args.module)
                with bridge.lock:
                    bridge.paused = pause_after
                    bridge.live_stats.update({
                        "sim_t": 0.0,
                        "paused": pause_after,
                        "physics_contacts": 0,
                        "broken_props": 0,
                    })
                print(
                    f"[mujoco] Scenario RESET in-place (props repaired, WhiskDB reset, "
                    f"{'PAUSED' if pause_after else 'RUNNING'})",
                    flush=True,
                )

            t_conn0 = time.perf_counter()
            pool = SwarmClientPool(drone_ids, host=args.host, port=args.port, module=args.module)
            pool.connect_all()
            conn_ms = (time.perf_counter() - t_conn0) * 1000.0
            print(f"[mujoco] Connected {len(drone_ids)} independent Skydio X2 TCP clients in {conn_ms:.1f} ms", flush=True)

            with bridge.lock:
                bridge.config = dict(cfg)
                bridge.paused = not bridge.auto_start
                bridge.live_stats["active_clients"] = len(drone_ids)
                bridge.live_stats["physics_contacts"] = 0
                bridge.live_stats["broken_props"] = 0
                bridge.live_stats["sim_t"] = 0.0
                bridge.live_stats["paused"] = bridge.paused

            renderer = None
            screenshot_dir = Path(args.screenshots) if args.screenshots else None
            if screenshot_dir is not None and not args.gui:
                renderer = try_create_renderer(mujoco, model)

            viewer = None
            if args.gui:
                import mujoco.viewer

                def on_key(keycode: int) -> None:
                    if keycode in (32, ord("P"), ord("p")):
                        bridge.enqueue("toggle_pause")
                    elif keycode in (ord("R"), ord("r")):
                        bridge.enqueue("reset")
                    elif keycode in (ord("N"), ord("n")):
                        bridge.enqueue("step", {"steps": 10})
                    elif keycode in (ord("W"), ord("w")):
                        bridge.enqueue("next_wave")
                    elif keycode in (ord("F"), ord("f")):
                        bridge.enqueue("toggle_failure")
                    elif keycode in (ord("G"), ord("g")):
                        bridge.enqueue("toggle_reform")
                    elif keycode in (ord("V"), ord("v")):
                        bridge.enqueue("toggle_avoidance")
                    elif keycode == ord("["):
                        bridge.enqueue("speed_delta", {"dir": -1})
                    elif keycode == ord("]"):
                        bridge.enqueue("speed_delta", {"dir": 1})

                viewer = mujoco.viewer.launch_passive(model, data, key_callback=on_key)

            physics_dt = float(model.opt.timestep)
            control_substeps = max(1, int(round((1.0 / float(cfg["ctrl_hz"])) / physics_dt)))
            run_realtime = bool(args.realtime or args.gui)
            total_sim_steps = 10**9 if run_forever else int(round(args.duration / physics_dt))

            if args.gui:
                print(
                    "[mujoco] Native GUI ready! Hotkeys inside MuJoCo window:\n"
                    "         Space/P: Play/Pause | R: Reset | N: Step (+50ms) | W: Next Wave\n"
                    "         F: Drop/Recover Top | G: Reform ON/OFF | V: Avoidance ON/OFF | [ / ]: Speed\n"
                    f"         Initial state: {'RUNNING (auto-start ON)' if not bridge.paused else 'PAUSED (auto-start OFF - press Space or Play)'}",
                    flush=True,
                )

            if scenario == "sky_crossings":
                shot_targets = [
                    (0.4, "01_start_rings"),
                    (2.8, "02_center_vortex"),
                    (5.5, "03_antipodal_emerge"),
                    (max(8.5, args.duration - 0.2), "04_multiwave_crossing"),
                ]
            else:
                shot_targets = [
                    (max(0.4, fail_at - 0.3), "01_hover_formation"),
                    (fail_at + 0.72, "02_mid_drop"),
                    (fail_at + 1.12, "03_plane_crossing"),
                    (min(max(args.duration, 6.5) - 0.1, fail_at + 3.2), "04_post_impact"),
                ]
            shots_taken: Dict[str, str] = {}

            hover_n = 1.325 * 9.81 * 0.25
            last_cmds: Dict[int, MotorCommand] = {
                did: MotorCommand(hover_n, hover_n, hover_n, hover_n, 0, 99.0, 0.0, 0.0)
                for did in drone_ids
            }

            exec_us_samples: List[int] = []
            rtt_us_samples: List[float] = []
            tick_wall_ms_samples: List[float] = []
            physics_drone_contacts = 0
            contact_pairs_seen = set()
            min_plane_pair_dist = 999.0
            min_fail_to_plane_dist = 999.0
            failure_sent = (int(cfg["failing"]) <= 0)
            cforce = np.zeros(6, dtype=np.float64)

            step = 0
            pending_steps = 0
            wall_start = time.perf_counter()
            wall_sim_origin = wall_start
            sim_t_origin = 0.0

            try:
                while step < total_sim_steps:
                    while True:
                        try:
                            action, payload = bridge.cmd_queue.get_nowait()
                        except queue.Empty:
                            break

                        if action == "play":
                            with bridge.lock:
                                bridge.paused = False
                                bridge.live_stats["paused"] = False
                            wall_sim_origin = time.perf_counter()
                            sim_t_origin = step * physics_dt
                        elif action == "pause":
                            with bridge.lock:
                                bridge.paused = True
                                bridge.live_stats["paused"] = True
                        elif action == "toggle_pause":
                            with bridge.lock:
                                bridge.paused = not bridge.paused
                                bridge.live_stats["paused"] = bridge.paused
                                now_paused = bridge.paused
                            if not now_paused:
                                wall_sim_origin = time.perf_counter()
                                sim_t_origin = step * physics_dt
                            print(f"[mujoco] {'PAUSED' if now_paused else 'RUNNING'}", flush=True)
                        elif action == "step":
                            with bridge.lock:
                                bridge.paused = True
                                bridge.live_stats["paused"] = True
                            pending_steps += max(1, int(payload.get("steps", 10)))
                        elif action == "next_wave":
                            w = admin.next_wave(module=args.module)
                            print(f"[mujoco] Advanced to Wave {w} ({WAVE_NAMES.get(w % 4, 'Wave')})", flush=True)
                        elif action == "reset":
                            pause_after = not bool(payload.get("auto_start", bridge.auto_start))
                            reset_in_place(pause_after=pause_after)
                            step = 0
                            pending_steps = 0
                            failure_sent = (int(cfg["failing"]) <= 0)
                            physics_drone_contacts = 0
                            contact_pairs_seen.clear()
                            min_plane_pair_dist = 999.0
                            min_fail_to_plane_dist = 999.0
                            last_cmds = {
                                did: MotorCommand(hover_n, hover_n, hover_n, hover_n, 0, 99.0, 0.0, 0.0)
                                for did in drone_ids
                            }
                            wall_sim_origin = time.perf_counter()
                            sim_t_origin = 0.0
                        elif action == "speed":
                            spd = max(0.0, float(payload.get("speed", 1.0)))
                            with bridge.lock:
                                bridge.speed = spd
                                bridge.live_stats["speed"] = spd
                            save_settings({"speed": spd})
                            wall_sim_origin = time.perf_counter()
                            sim_t_origin = step * physics_dt
                        elif action == "speed_delta":
                            direction = int(payload.get("dir", 1))
                            with bridge.lock:
                                cur_spd = bridge.speed
                            try:
                                idx = SPEED_PRESETS.index(cur_spd)
                            except ValueError:
                                idx = 2
                            new_spd = SPEED_PRESETS[max(0, min(len(SPEED_PRESETS) - 1, idx + direction))]
                            with bridge.lock:
                                bridge.speed = new_spd
                                bridge.live_stats["speed"] = new_spd
                            save_settings({"speed": new_spd})
                            wall_sim_origin = time.perf_counter()
                            sim_t_origin = step * physics_dt
                        elif action == "auto_start":
                            updates: Dict[str, Any] = {}
                            with bridge.lock:
                                if "auto_start" in payload:
                                    bridge.auto_start = bool(payload["auto_start"])
                                    bridge.live_stats["auto_start"] = bridge.auto_start
                                    updates["auto_start"] = bridge.auto_start
                                if "auto_fail" in payload:
                                    bridge.auto_fail = bool(payload["auto_fail"])
                                    bridge.live_stats["auto_fail"] = bridge.auto_fail
                                    updates["auto_fail"] = bridge.auto_fail
                                if "fail_at" in payload:
                                    bridge.fail_at = max(0.0, float(payload["fail_at"]))
                                    bridge.live_stats["fail_at"] = bridge.fail_at
                                    updates["fail_at"] = bridge.fail_at
                            save_settings(updates)
                        elif action == "toggle_failure":
                            m = admin.get_metrics(module=args.module)
                            new_val = not bool(m.failure_triggered)
                            admin.trigger_failure(new_val, module=args.module)
                            failure_sent = new_val
                        elif action == "toggle_reform":
                            m = admin.get_metrics(module=args.module)
                            new_val = not bool(m.reform_enabled)
                            admin.set_reform(new_val, module=args.module)
                            cur_cfg["reform"] = new_val
                        elif action == "toggle_avoidance":
                            c = admin.get_config(module=args.module)
                            new_val = not bool(c.avoidance_enabled)
                            admin.set_avoidance(new_val, module=args.module)
                            cur_cfg["avoidance"] = new_val
                        elif action == "configure":
                            for k in (
                                "scenario", "drones", "layers", "arena_radius", "cruise_speed", "auto_cycle",
                                "rows", "cols", "failing", "spacing", "plane_alt", "failing_alt", "reform", "avoidance",
                            ):
                                if k in payload and payload[k] is not None:
                                    cur_cfg[k] = payload[k]
                            if "auto_start" in payload:
                                with bridge.lock:
                                    bridge.auto_start = bool(payload["auto_start"])
                                    bridge.live_stats["auto_start"] = bridge.auto_start
                                save_settings({"auto_start": bridge.auto_start})
                            if "auto_fail" in payload:
                                with bridge.lock:
                                    bridge.auto_fail = bool(payload["auto_fail"])
                                    bridge.live_stats["auto_fail"] = bridge.auto_fail
                                save_settings({"auto_fail": bridge.auto_fail})
                            if "fail_at" in payload:
                                with bridge.lock:
                                    bridge.fail_at = max(0.0, float(payload["fail_at"]))
                                    bridge.live_stats["fail_at"] = bridge.fail_at
                                save_settings({"fail_at": bridge.fail_at})
                            rebuild_requested = True
                            break

                    if rebuild_requested:
                        break

                    if viewer is not None and not viewer.is_running():
                        break

                    if bridge.paused and pending_steps <= 0:
                        if viewer is not None:
                            viewer.sync()
                        time.sleep(0.015)
                        wall_sim_origin = time.perf_counter()
                        sim_t_origin = step * physics_dt
                        continue

                    sim_t = step * physics_dt

                    if bridge.auto_fail and not failure_sent and sim_t >= bridge.fail_at:
                        admin.trigger_failure(True, module=args.module)
                        failure_sent = True
                        print(f"[sim t={sim_t:.2f}s] >>> AUTO-TRIGGERED INTENTIONAL FAILURE ON TOP DRONE(S) <<<", flush=True)

                    if step % control_substeps == 0:
                        poses: Dict[int, Tuple[float, float, float, float, float, float, float]] = {}
                        for did in drone_ids:
                            qa = qpos_adr_map[did]
                            qp = data.qpos[qa : qa + 7]
                            poses[did] = (
                                float(qp[0]), float(qp[1]), float(qp[2]),
                                float(qp[3]), float(qp[4]), float(qp[5]), float(qp[6]),
                            )

                        t_tick0 = time.perf_counter()
                        last_cmds = pool.step_all_drones(poses, sim_t)
                        tick_ms = (time.perf_counter() - t_tick0) * 1000.0
                        tick_wall_ms_samples.append(tick_ms)

                        step_execs: List[int] = []
                        step_rtts: List[float] = []
                        for did, cmd in last_cmds.items():
                            exec_us_samples.append(cmd.exec_us)
                            rtt_us_samples.append(cmd.rtt_us)
                            step_execs.append(cmd.exec_us)
                            step_rtts.append(cmd.rtt_us)
                            lgid = led_geom_map[did]
                            has_dmg = not all(prop_intact[did])
                            if cmd.status == 4:
                                model.geom_matid[lgid] = mat_ids["crashed"]
                            elif has_dmg:
                                model.geom_matid[lgid] = mat_ids["damaged"]
                            elif role_by_id[did] == 1 or cmd.status == 3:
                                model.geom_matid[lgid] = mat_ids["fail"]
                            elif cmd.status == 1:
                                model.geom_matid[lgid] = mat_ids["evade"]
                            elif scenario == "sky_crossings":
                                model.geom_matid[lgid] = default_led_mat(did)
                            elif cmd.status == 2:
                                model.geom_matid[lgid] = mat_ids["reform"]
                            else:
                                model.geom_matid[lgid] = mat_ids["plane"]

                        broken_cnt = sum(4 - sum(v) for v in prop_intact.values())
                        with bridge.lock:
                            bridge.live_stats.update({
                                "sim_t": round(sim_t, 2),
                                "exec_us_p50": round(float(np.median(step_execs)), 2) if step_execs else 0.0,
                                "rtt_us_p50": round(float(np.median(step_rtts)), 1) if step_rtts else 0.0,
                                "tick_ms": round(tick_ms, 3),
                                "physics_contacts": physics_drone_contacts,
                                "broken_props": broken_cnt,
                            })

                        active_pts = np.array([poses[d][:3] for d in drone_ids if role_by_id[d] == 0], dtype=np.float64)
                        fail_pts = np.array([poses[d][:3] for d in drone_ids if role_by_id[d] == 1], dtype=np.float64)
                        if len(active_pts) > 1:
                            diff = active_pts[:, None, :] - active_pts[None, :, :]
                            dmat = np.linalg.norm(diff, axis=-1)
                            np.fill_diagonal(dmat, 999.0)
                            min_plane_pair_dist = min(min_plane_pair_dist, float(dmat.min()))
                        if len(active_pts) > 0 and len(fail_pts) > 0:
                            airborne_fail = fail_pts[fail_pts[:, 2] > 0.5]
                            if len(airborne_fail) > 0:
                                fdiff = active_pts[:, None, :] - airborne_fail[None, :, :]
                                min_fail_to_plane_dist = min(
                                    min_fail_to_plane_dist, float(np.linalg.norm(fdiff, axis=-1).min())
                                )

                        if step % (control_substeps * 25) == 0:
                            evading = sum(1 for c in last_cmds.values() if c.status == 1)
                            reforming = sum(1 for c in last_cmds.values() if c.status == 2)
                            crashed = sum(1 for c in last_cmds.values() if c.status == 4)
                            if scenario == "sky_crossings":
                                m_now = admin.get_metrics(module=args.module)
                                wname = WAVE_NAMES.get(m_now.wave_index % 4, "Wave")
                                print(
                                    f"[sim t={sim_t:5.2f}s] wave={m_now.wave_index} ({wname}) | "
                                    f"evading={evading:3d} in_transit={reforming:3d} crashed={crashed:2d} | "
                                    f"min_sep={min_plane_pair_dist:.2f}m contacts={physics_drone_contacts} "
                                    f"broken_props={broken_cnt:2d} | tick={tick_ms:.2f}ms",
                                    flush=True,
                                )
                            else:
                                fail_z = min((poses[d][2] for d in drone_ids if role_by_id[d] == 1), default=0.0)
                                print(
                                    f"[sim t={sim_t:5.2f}s] fail_z={fail_z:5.2f}m | evading={evading:3d} "
                                    f"reforming={reforming:3d} crashed={crashed:2d} | broken_props={broken_cnt:2d} "
                                    f"contacts={physics_drone_contacts} | tick={tick_ms:.2f}ms",
                                    flush=True,
                                )

                    for did in drone_ids:
                        cmd = last_cmds[did]
                        motors = (cmd.m0, cmd.m1, cmd.m2, cmd.m3)
                        aids = act_id_map[did]
                        intact = prop_intact[did]
                        for ridx in range(4):
                            data.ctrl[aids[ridx]] = motors[ridx] if intact[ridx] else 0.0

                    mujoco.mj_step(model, data)

                    for ci in range(data.ncon):
                        con = data.contact[ci]
                        g1, g2 = int(con.geom1), int(con.geom2)
                        info1 = geom_to_drone.get(g1)
                        info2 = geom_to_drone.get(g2)
                        mujoco.mj_contactForce(model, data, ci, cforce)
                        fmag = float(np.linalg.norm(cforce[:3]))

                        if info1 is not None and info2 is not None and info1[0] != info2[0]:
                            d1, r1 = info1
                            d2, r2 = info2
                            pair = (min(d1, d2), max(d1, d2))
                            if pair not in contact_pairs_seen:
                                contact_pairs_seen.add(pair)
                                physics_drone_contacts += 1
                                print(
                                    f"[COLLISION t={sim_t:.3f}s] Mid-air impact: drone_{pair[0]} <-> drone_{pair[1]} (F={fmag:.1f}N)",
                                    flush=True,
                                )
                            if r1 >= 0:
                                break_rotor(d1, r1, sim_t, f"drone_{d2}", fmag)
                            elif fmag > BODY_IMPACT_FORCE_N:
                                break_rotor(d1, 0, sim_t, f"drone_{d2}_body", fmag)
                                break_rotor(d1, 1, sim_t, f"drone_{d2}_body", fmag)
                            if r2 >= 0:
                                break_rotor(d2, r2, sim_t, f"drone_{d1}", fmag)
                            elif fmag > BODY_IMPACT_FORCE_N:
                                break_rotor(d2, 0, sim_t, f"drone_{d1}_body", fmag)
                                break_rotor(d2, 1, sim_t, f"drone_{d1}_body", fmag)
                        elif (info1 is not None) ^ (info2 is not None):
                            d_info = info1 if info1 is not None else info2
                            assert d_info is not None
                            did, ridx = d_info
                            if ridx >= 0 and fmag > 8.0:
                                break_rotor(did, ridx, sim_t, "ground", fmag)

                    if renderer is not None and screenshot_dir is not None:
                        for target_t, label in shot_targets:
                            if label not in shots_taken and sim_t >= target_t:
                                iso_path = screenshot_dir / f"{label}_iso.png"
                                top_path = screenshot_dir / f"{label}_top.png"
                                if save_screenshot(renderer, data, "iso_hero", iso_path):
                                    shots_taken[label] = str(iso_path)
                                    save_screenshot(renderer, data, "top_down", top_path)
                                    print(f"[mujoco] Captured screenshot: {iso_path} (+ top_down)")

                    step += 1
                    if pending_steps > 0:
                        pending_steps -= 1

                    if viewer is not None:
                        viewer.sync()

                    if run_realtime and pending_steps == 0 and not bridge.paused and bridge.speed > 0.0:
                        target_elapsed = ((step * physics_dt) - sim_t_origin) / bridge.speed
                        actual_elapsed = time.perf_counter() - wall_sim_origin
                        if target_elapsed > actual_elapsed:
                            time.sleep(min(target_elapsed - actual_elapsed, 0.02))

                if not rebuild_requested:
                    wall_total = time.perf_counter() - wall_start
                    metrics = admin.get_metrics(module=args.module)
                    final_rows = admin.scan_drones(drones_tid)
                    goal_errs = [
                        float(np.sqrt((r.x - r.cmd_x) ** 2 + (r.y - r.cmd_y) ** 2 + (r.z - r.cmd_z) ** 2))
                        for r in final_rows
                        if r.role == 0
                    ]
                    mean_final_err = float(np.mean(goal_errs)) if goal_errs else 0.0

                    exec_arr = np.array(exec_us_samples, dtype=np.float64) if exec_us_samples else np.array([0.0])
                    rtt_arr = np.array(rtt_us_samples, dtype=np.float64) if rtt_us_samples else np.array([0.0])
                    tick_arr = np.array(tick_wall_ms_samples, dtype=np.float64) if tick_wall_ms_samples else np.array([0.0])

                    damaged_active = sum(1 for d in drone_ids if role_by_id[d] == 0 and not all(prop_intact[d]))
                    broken_props_active = sum(4 - sum(prop_intact[d]) for d in drone_ids if role_by_id[d] == 0)
                    broken_props_total = sum(4 - sum(prop_intact[d]) for d in drone_ids)
                    sim_elapsed = step * physics_dt

                    summary = {
                        "simulator": "mujoco-skydio-x2",
                        "scenario": scenario,
                        "model": "DeepMind MuJoCo Menagerie Skydio X2 (1.325 kg)",
                        "active_drones": metrics.plane_count,
                        "failing_drones": metrics.failing_count,
                        "total_drones": total_drones,
                        "waves_completed": metrics.wave_index,
                        "reform_enabled": bool(cfg["reform"]),
                        "avoidance_enabled": bool(cfg["avoidance"]),
                        "duration_s": round(sim_elapsed, 3),
                        "ctrl_hz": float(cfg["ctrl_hz"]),
                        "wall_time_s": round(wall_total, 3),
                        "realtime_factor": round(sim_elapsed / max(wall_total, 1e-6), 2),
                        "total_rpcs": len(exec_us_samples),
                        "throughput_rpcs_per_sec": round(len(exec_us_samples) / max(wall_total, 1e-6), 1),
                        "whiskdb_exec_us_p50": round(float(np.percentile(exec_arr, 50)), 2),
                        "whiskdb_exec_us_p95": round(float(np.percentile(exec_arr, 95)), 2),
                        "client_rtt_us_p50": round(float(np.percentile(rtt_arr, 50)), 1),
                        "control_tick_ms_p50": round(float(np.percentile(tick_arr, 50)), 3),
                        "physics_drone_contacts": physics_drone_contacts,
                        "broken_props_active": broken_props_active,
                        "broken_props_total": broken_props_total,
                        "damaged_active_drones": damaged_active,
                        "crashed_drones": metrics.crashed_count,
                        "whiskdb_collision_count": metrics.collision_count,
                        "evasion_events": metrics.evasion_events,
                        "min_active_pair_dist_m": round(min_plane_pair_dist, 3),
                        "min_fail_to_plane_dist_m": round(min_fail_to_plane_dist, 3),
                        "mean_final_goal_err_m": round(mean_final_err, 3),
                        "prop_damage_events": prop_damage_events[:20],
                        "screenshots": shots_taken,
                    }
                    print("\n=== MUJOCO SKYDIO X2 SIMULATION SUMMARY ===")
                    print(json.dumps(summary, indent=2))
                    if args.out_json:
                        Path(args.out_json).parent.mkdir(parents=True, exist_ok=True)
                        Path(args.out_json).write_text(json.dumps(summary, indent=2))
            finally:
                if viewer is not None:
                    viewer.close()
                if renderer is not None:
                    renderer.close()
                pool.close_all()

            if not rebuild_requested:
                break
        return summary
    finally:
        bridge.stop_http()
        admin.close()


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description="MuJoCo Skydio X2 3D Drone Swarm Simulation powered by WhiskDB")
    p.add_argument("--host", default=os.environ.get("WHISKDB_HOST", "127.0.0.1"))
    p.add_argument("--port", type=int, default=int(os.environ.get("WHISKDB_PORT", "8080")))
    p.add_argument("--ctrl-port", type=int, default=int(os.environ.get("SIM_CTRL_PORT", "0")),
                   help="Expose live local HTTP control bridge on this localhost port")
    p.add_argument("--module", default="drone_sim")
    p.add_argument("--wasm", default=str(SIM_ROOT / "wasm" / "build" / "drone_control_whisk.wasm"))
    p.add_argument("--no-publish", action="store_true")
    p.add_argument("--scenario", choices=["falling_plane", "sky_crossings"], default="sky_crossings")
    # Sky-Crossings parameters
    p.add_argument("--drones", type=int, default=64, help="Active drone count for sky_crossings")
    p.add_argument("--layers", type=int, default=2, help="Altitude layers for sky_crossings")
    p.add_argument("--arena-radius", type=float, default=None, help="Arena radius (m) for sky_crossings (auto-scales with drone count)")
    p.add_argument("--cruise-speed", type=float, default=3.4, help="Cruise speed (m/s) for sky_crossings")
    p.add_argument("--auto-cycle", type=int, choices=[0, 1], default=1)
    # Falling-Plane parameters
    p.add_argument("--rows", type=int, default=3)
    p.add_argument("--cols", type=int, default=3)
    p.add_argument("--failing", type=int, default=None)
    p.add_argument("--spacing", type=float, default=1.45)
    p.add_argument("--plane-alt", type=float, default=4.0)
    p.add_argument("--failing-alt", type=float, default=10.0)
    p.add_argument("--reform", type=int, choices=[0, 1], default=1)
    p.add_argument("--avoidance", type=int, choices=[0, 1], default=1, help="1=WhiskDB avoidance ON, 0=OFF (prop-shatter crash demo)")
    p.add_argument("--fail-at", type=float, default=None, help="Auto-trigger failure at sim_t (s); set -1 for manual control only")
    p.add_argument("--auto-start", type=int, choices=[0, 1], default=None, help="1=start running immediately, 0=start paused waiting for Play")
    p.add_argument("--no-auto-start", action="store_true", help="Alias for --auto-start 0 (start paused)")
    p.add_argument("--auto-fail", type=int, choices=[0, 1], default=None, help="1=auto-drop top drone at --fail-at, 0=manual drop only")
    p.add_argument("--speed", type=float, default=None, help="Real-time speed multiplier (0.25, 0.5, 1.0, 2.0, or 0 for max)")
    p.add_argument("--duration", type=float, default=0.0, help="Simulated seconds (0 = 12s/6.5s headless, or until closed with --gui)")
    p.add_argument("--ctrl-hz", type=float, default=50.0)
    p.add_argument("--realtime", action="store_true")
    p.add_argument("--gui", action="store_true")
    p.add_argument("--forever", action="store_true", help="Keep running until closed or Ctrl-C")
    p.add_argument("--no-panel", action="store_true", help="(Handled by run.sh) Skip launching Desktop Control Panel")
    p.add_argument("--screenshots", default="")
    p.add_argument("--out-json", default="")
    ns = p.parse_args()
    if ns.no_auto_start:
        ns.auto_start = 0
    ns.fail_at_explicit = ns.fail_at is not None
    if ns.fail_at is None:
        ns.fail_at = 1.2
    if ns.failing is None:
        ns.failing = 0 if ns.scenario == "sky_crossings" else 1
    if ns.arena_radius is None:
        if ns.drones > 110:
            ns.arena_radius = 15.5
        elif ns.drones > 72:
            ns.arena_radius = 12.0
        elif ns.drones <= 36:
            ns.arena_radius = 8.5
        else:
            ns.arena_radius = 10.5
    if ns.duration <= 0 and not ns.gui and not ns.forever:
        ns.duration = 12.0 if ns.scenario == "sky_crossings" else 6.5
    return ns


if __name__ == "__main__":
    run_simulation(parse_args())
