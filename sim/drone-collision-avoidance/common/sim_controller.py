#!/usr/bin/env python3
"""Local Native Control Bridge for WhiskDB 3D Drone Simulators (MuJoCo & Gazebo).

Pure localhost JSON RPC bridge (zero web UI, zero HTML, zero WebSockets) used
exclusively by the Native Desktop Control Panel (`common/control_panel.py`) and
CLI (`common/whisk_ctl.py`) to control:
  - --mode proxy  : Native MuJoCo Skydio X2 GUI (`--sim-url`)
  - --mode gazebo : Native Gazebo Harmonic X3 UAV GUI (`--gazebo-gui`)
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import threading
import time
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any, Dict, Optional
from urllib.parse import urlparse

SIM_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(SIM_ROOT))

from common.sim_settings import load_settings, save_settings  # noqa: E402
from common.whisk_client import WAVE_NAMES, WhiskTcpClient  # noqa: E402


def _http_json(url: str, method: str = "GET", payload: Optional[Dict[str, Any]] = None, timeout: float = 3.0) -> Dict[str, Any]:
    data = json.dumps(payload).encode("utf-8") if payload is not None else None
    headers = {"Content-Type": "application/json"} if data is not None else {}
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


class NativeGazeboRunner:
    """Manages a live Native Gazebo Harmonic X3 UAV GUI process with full Play/Pause/Step,
    in-place WorldReset (+ prop repair), Auto-Start, Auto-Fail, and Scenario/Scale Respawn!
    """

    def __init__(
        self,
        host: str,
        port: int,
        module: str,
        ctrl_port: int,
        gui: bool,
        auto_start: bool,
        auto_fail: bool,
        fail_at: float,
    ) -> None:
        self.host = host
        self.port = port
        self.module = module
        self.gui = gui
        self.container_name = f"whiskdb-gz-sim-{ctrl_port}"
        self._lock = threading.Lock()
        self._proc: Optional[subprocess.Popen] = None
        self._monitor_stop = threading.Event()
        self._monitor_thread: Optional[threading.Thread] = None

        self.auto_start = auto_start
        self.auto_fail = auto_fail
        self.fail_at = fail_at
        self.paused = not auto_start
        self._failure_sent = False

        self.config: Dict[str, Any] = {
            "scenario": "sky_crossings",
            "drones": 32,
            "layers": 2,
            "arena_radius": 8.5,
            "cruise_speed": 3.2,
            "auto_cycle": True,
            "rows": 3,
            "cols": 3,
            "failing": 0,
            "spacing": 1.45,
            "plane_alt": 4.0,
            "failing_alt": 10.0,
            "reform": True,
            "avoidance": True,
        }
        self.live_stats: Dict[str, Any] = {
            "mode": "gazebo-x3-gui" if gui else "gazebo-x3-headless",
            "sim_t": 0.0,
            "paused": self.paused,
            "auto_start": self.auto_start,
            "auto_fail": self.auto_fail,
            "fail_at": self.fail_at,
            "speed": 1.0,
            "active_clients": 0,
            "broken_props": 0,
            "physics_contacts": 0,
            "supports_speed": False,
            "supports_step": True,
        }

    def _gz_world_control(self, req_proto: str, timeout: float = 4.0) -> bool:
        if self._proc is None or self._proc.poll() is not None:
            return False
        cmd = [
            "docker", "exec", self.container_name,
            "gz", "service",
            "-s", "/world/whiskdb_x3_drone_swarm/control",
            "--reqtype", "gz.msgs.WorldControl",
            "--reptype", "gz.msgs.Boolean",
            "--timeout", "2500",
            "--req", req_proto,
        ]
        try:
            res = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
            return res.returncode == 0
        except Exception as exc:
            print(f"[gazebo-ctrl] gz service control failed: {exc}", flush=True)
            return False

    def _gz_publish_reset_topic(self) -> None:
        if self._proc is None or self._proc.poll() is not None:
            return
        try:
            subprocess.run(
                ["docker", "exec", self.container_name, "gz", "topic", "-t", "/whisk/reset", "-m", "gz.msgs.Empty", "-p", ""],
                capture_output=True,
                timeout=2.5,
            )
        except Exception:
            pass

    def play(self) -> Dict[str, Any]:
        ok = self._gz_world_control("pause: false")
        if ok:
            self.paused = False
            self.live_stats["paused"] = False
        return {"ok": ok, "paused": self.paused}

    def pause(self) -> Dict[str, Any]:
        ok = self._gz_world_control("pause: true")
        if ok:
            self.paused = True
            self.live_stats["paused"] = True
        return {"ok": ok, "paused": self.paused}

    def toggle_pause(self) -> Dict[str, Any]:
        return self.play() if self.paused else self.pause()

    def step(self, steps: int = 10) -> Dict[str, Any]:
        steps = max(1, min(200, int(steps)))
        ok = self._gz_world_control(f"pause: true multi_step: {steps}")
        if ok:
            self.paused = True
            self.live_stats["paused"] = True
        return {"ok": ok, "steps": steps, "paused": self.paused}

    def reset(self, auto_start_override: Optional[bool] = None) -> Dict[str, Any]:
        pause_after = not (self.auto_start if auto_start_override is None else bool(auto_start_override))

        ok = self._gz_world_control("reset: {all: true} pause: true", timeout=5.0)
        if not ok:
            print("[gazebo-ctrl] In-place reset unavailable; respawning Gazebo cleanly...", flush=True)
            self.start(auto_start=(not pause_after))
            return {"ok": True, "reset": True, "respawned": True, "paused": pause_after}

        self._gz_publish_reset_topic()
        c = WhiskTcpClient(self.host, self.port)
        c.connect()
        try:
            c.reset_scenario(module=self.module)
        finally:
            c.close()

        self._failure_sent = False
        self.paused = pause_after
        self.live_stats.update({
            "sim_t": 0.0,
            "paused": pause_after,
            "broken_props": 0,
            "physics_contacts": 0,
        })

        if not pause_after:
            self._gz_world_control("pause: false", timeout=4.0)

        print(
            f"[gazebo-ctrl] Scenario RESET in-place (props repaired, WhiskDB reset, "
            f"{'PAUSED' if pause_after else 'RUNNING'})",
            flush=True,
        )
        return {"ok": True, "reset": True, "respawned": False, "paused": pause_after}

    def set_speed(self, speed: float) -> Dict[str, Any]:
        return {"ok": True, "speed": 1.0, "note": "Gazebo Harmonic runs at fixed 1.0x real-time factor"}

    def set_auto_start(
        self,
        auto_start: Optional[bool] = None,
        auto_fail: Optional[bool] = None,
        fail_at: Optional[float] = None,
    ) -> Dict[str, Any]:
        updates: Dict[str, Any] = {}
        with self._lock:
            if auto_start is not None:
                self.auto_start = bool(auto_start)
                self.live_stats["auto_start"] = self.auto_start
                updates["auto_start"] = self.auto_start
            if auto_fail is not None:
                self.auto_fail = bool(auto_fail)
                self.live_stats["auto_fail"] = self.auto_fail
                updates["auto_fail"] = self.auto_fail
            if fail_at is not None:
                self.fail_at = max(0.0, float(fail_at))
                self.live_stats["fail_at"] = self.fail_at
                updates["fail_at"] = self.fail_at
        save_settings(updates)
        return {"ok": True, "auto_start": self.auto_start, "auto_fail": self.auto_fail, "fail_at": self.fail_at}

    def _start_monitor(self) -> None:
        self._monitor_stop.clear()

        def _loop() -> None:
            c = WhiskTcpClient(self.host, self.port)
            try:
                c.connect()
                tables = c.list_tables()
                tid = tables.get("drones")
                while not self._monitor_stop.is_set():
                    if tid is None:
                        tables = c.list_tables()
                        tid = tables.get("drones")
                        time.sleep(0.2)
                        continue
                    rows = c.scan_drones(tid)
                    if rows:
                        sim_t = max(r.last_sim_t for r in rows)
                        self.live_stats["sim_t"] = round(sim_t, 2)
                        if self.auto_fail and not self._failure_sent and sim_t >= self.fail_at:
                            c.trigger_failure(True, module=self.module)
                            self._failure_sent = True
                            print(f"[gazebo-ctrl t={sim_t:.2f}s] >>> AUTO-TRIGGERED FAILURE <<<", flush=True)
                    time.sleep(0.1)
            except Exception:
                pass
            finally:
                c.close()

        self._monitor_thread = threading.Thread(target=_loop, daemon=True)
        self._monitor_thread.start()

    def start(self, **overrides: Any) -> None:
        self.stop()
        with self._lock:
            for k in (
                "scenario", "drones", "layers", "arena_radius", "cruise_speed", "auto_cycle",
                "rows", "cols", "failing", "spacing", "plane_alt", "failing_alt", "reform", "avoidance",
            ):
                if k in overrides and overrides[k] is not None:
                    self.config[k] = overrides[k]
            if "auto_start" in overrides and overrides["auto_start"] is not None:
                self.auto_start = bool(overrides["auto_start"])
            if "auto_fail" in overrides and overrides["auto_fail"] is not None:
                self.auto_fail = bool(overrides["auto_fail"])
            if "fail_at" in overrides and overrides["fail_at"] is not None:
                self.fail_at = max(0.0, float(overrides["fail_at"]))
            cfg = dict(self.config)

        subprocess.run(["docker", "rm", "-f", self.container_name], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        disp = os.environ.get("DISPLAY", ":0")
        cmd = [
            "docker", "run", "--rm", "--name", self.container_name, "--network", "host",
            "-e", f"DISPLAY={disp}",
            "-e", "QT_X11_NO_MITSHM=1",
        ]
        if self.gui:
            if Path("/tmp/.X11-unix").exists():
                cmd += ["-v", "/tmp/.X11-unix:/tmp/.X11-unix:rw"]
            if Path("/dev/dri").exists():
                cmd += ["--device", "/dev/dri:/dev/dri"]

        scenario = str(cfg["scenario"])
        cmd += [
            "whiskdb-gazebo-sim:local",
            "--host", self.host,
            "--port", str(self.port),
            "--module", self.module,
            "--scenario", scenario,
            "--drones", str(int(cfg["drones"])),
            "--layers", str(int(cfg["layers"])),
            "--arena-radius", str(float(cfg["arena_radius"])),
            "--cruise-speed", str(float(cfg["cruise_speed"])),
            "--auto-cycle", "1" if cfg["auto_cycle"] else "0",
            "--rows", str(int(cfg["rows"])),
            "--cols", str(int(cfg["cols"])),
            "--failing", str(int(cfg["failing"])),
            "--spacing", str(float(cfg["spacing"])),
            "--plane-alt", str(float(cfg["plane_alt"])),
            "--failing-alt", str(float(cfg["failing_alt"])),
            "--reform", "1" if cfg["reform"] else "0",
            "--avoidance", "1" if cfg["avoidance"] else "0",
            "--auto-start", "1" if self.auto_start else "0",
            "--fail-at", "-1",
            "--realtime",
            "--forever",
        ]
        if self.gui:
            cmd.append("--gui")

        active_total = (
            int(cfg["drones"]) + int(cfg["failing"])
            if scenario == "sky_crossings"
            else int(cfg["rows"]) * int(cfg["cols"]) + int(cfg["failing"])
        )
        print(
            f"[gazebo-ctrl] Spawning Native Gazebo X3 UAV (scenario={scenario}, total={active_total}, "
            f"auto_start={self.auto_start})",
            flush=True,
        )
        self._failure_sent = False
        self.paused = not self.auto_start
        self.live_stats.update({
            "active_clients": active_total,
            "broken_props": 0,
            "physics_contacts": 0,
            "sim_t": 0.0,
            "paused": self.paused,
            "auto_start": self.auto_start,
            "auto_fail": self.auto_fail,
            "fail_at": self.fail_at,
        })
        self._proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

        def _watch(p: subprocess.Popen) -> None:
            assert p.stdout is not None
            for line in p.stdout:
                s = line.rstrip()
                if "[GAZEBO PROP SHATTER" in s:
                    self.live_stats["broken_props"] = int(self.live_stats["broken_props"]) + 1
                    print(s, flush=True)
                elif "[GAZEBO COLLISION" in s:
                    self.live_stats["physics_contacts"] = int(self.live_stats["physics_contacts"]) + 1
                    print(s, flush=True)
                elif "[whiskdb]" in s or "[gazebo" in s:
                    print(s, flush=True)

        threading.Thread(target=_watch, args=(self._proc,), daemon=True).start()
        self._start_monitor()

    def stop(self) -> None:
        self._monitor_stop.set()
        if self._monitor_thread is not None and self._monitor_thread.is_alive():
            self._monitor_thread.join(timeout=1.5)
        self._monitor_thread = None
        if self._proc is not None and self._proc.poll() is None:
            self._proc.terminate()
            try:
                self._proc.wait(timeout=3)
            except Exception:
                self._proc.kill()
        subprocess.run(["docker", "rm", "-f", self.container_name], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self._proc = None


class ProxySimRunner:
    """Proxies simulation lifecycle commands to an external Native MuJoCo GUI process."""

    def __init__(self, sim_url: str) -> None:
        self.sim_url = sim_url.rstrip("/")
        self.config: Dict[str, Any] = {}
        self._cached_stats: Dict[str, Any] = {
            "mode": "mujoco-skydio-x2-gui",
            "paused": False,
            "auto_start": True,
            "auto_fail": False,
            "fail_at": 1.2,
            "speed": 1.0,
            "sim_t": 0.0,
            "supports_speed": True,
            "supports_step": True,
        }

    @property
    def live_stats(self) -> Dict[str, Any]:
        try:
            snap = _http_json(f"{self.sim_url}/api/sim/status", timeout=0.6)
            if "runner" in snap:
                self._cached_stats = snap["runner"]
            if "config" in snap:
                self.config = snap["config"]
        except Exception:
            pass
        return self._cached_stats

    def _post(self, path: str, payload: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
        try:
            return _http_json(f"{self.sim_url}{path}", method="POST", payload=payload or {}, timeout=4.0)
        except Exception as exc:
            return {"ok": False, "error": str(exc)}

    def start(self, **overrides: Any) -> None:
        self._post("/api/sim/configure", overrides)

    def stop(self) -> None:
        return

    def play(self) -> Dict[str, Any]:
        return self._post("/api/sim/play")

    def pause(self) -> Dict[str, Any]:
        return self._post("/api/sim/pause")

    def toggle_pause(self) -> Dict[str, Any]:
        return self._post("/api/sim/toggle_pause")

    def step(self, steps: int = 10) -> Dict[str, Any]:
        return self._post("/api/sim/step", {"steps": steps})

    def reset(self, auto_start_override: Optional[bool] = None) -> Dict[str, Any]:
        payload = {} if auto_start_override is None else {"auto_start": bool(auto_start_override)}
        return self._post("/api/sim/reset", payload)

    def set_speed(self, speed: float) -> Dict[str, Any]:
        return self._post("/api/sim/speed", {"speed": speed})

    def set_auto_start(
        self,
        auto_start: Optional[bool] = None,
        auto_fail: Optional[bool] = None,
        fail_at: Optional[float] = None,
    ) -> Dict[str, Any]:
        payload: Dict[str, Any] = {}
        if auto_start is not None:
            payload["auto_start"] = bool(auto_start)
        if auto_fail is not None:
            payload["auto_fail"] = bool(auto_fail)
        if fail_at is not None:
            payload["fail_at"] = max(0.0, float(fail_at))
        return self._post("/api/sim/auto_start", payload)


def run_controller_server(args: argparse.Namespace) -> None:
    wasm_path = Path(args.wasm)
    saved = load_settings()

    auto_start = saved["auto_start"] if args.auto_start is None else bool(args.auto_start)
    auto_fail = saved["auto_fail"] if args.auto_fail is None else bool(args.auto_fail)
    fail_at = saved["fail_at"] if args.fail_at is None else max(0.0, float(args.fail_at))

    admin = WhiskTcpClient(args.host, args.port)
    for _ in range(30):
        try:
            admin.connect()
            if admin.ping():
                break
        except Exception:
            time.sleep(0.2)
    if wasm_path.exists() and args.mode != "proxy":
        admin.publish_module(args.module, wasm_path.read_bytes())
    admin.close()

    runner: Any = None
    if args.mode == "gazebo":
        runner = NativeGazeboRunner(
            args.host,
            args.port,
            args.module,
            args.ctrl_port,
            gui=bool(args.gazebo_gui),
            auto_start=auto_start,
            auto_fail=auto_fail,
            fail_at=fail_at,
        )
        runner.start(
            scenario=args.scenario,
            drones=args.drones,
            layers=args.layers,
            arena_radius=args.arena_radius,
            cruise_speed=args.cruise_speed,
            auto_cycle=bool(args.auto_cycle),
            rows=args.rows,
            cols=args.cols,
            failing=args.failing,
            spacing=args.spacing,
            plane_alt=args.plane_alt,
            failing_alt=args.failing_alt,
            reform=bool(args.reform),
            avoidance=bool(args.avoidance),
        )
    elif args.mode == "proxy":
        runner = ProxySimRunner(args.sim_url)

    def build_state_payload(include_drones: bool = False) -> Dict[str, Any]:
        c = WhiskTcpClient(args.host, args.port)
        c.connect()
        try:
            tables = c.list_tables()
            drones_tid = tables.get("drones")
            drows = c.scan_drones(drones_tid) if (include_drones and drones_tid is not None) else []
            metrics = c.get_metrics(args.module)
            cfg_row = c.get_config(args.module)
            stats = c.stats()
        finally:
            c.close()

        rstats = runner.live_stats if runner is not None else {
            "mode": "native-observer",
            "paused": False,
            "auto_start": saved["auto_start"],
            "auto_fail": saved["auto_fail"],
            "fail_at": saved["fail_at"],
            "speed": 1.0,
        }
        payload: Dict[str, Any] = {
            "config": cfg_row.to_dict(),
            "metrics": {
                "total_drones": metrics.total_drones,
                "plane_count": metrics.plane_count,
                "failing_count": metrics.failing_count,
                "evading_count": metrics.evading_count,
                "reforming_count": metrics.reforming_count,
                "crashed_count": metrics.crashed_count,
                "reform_enabled": bool(metrics.reform_enabled),
                "failure_triggered": bool(metrics.failure_triggered),
                "avoidance_enabled": bool(cfg_row.avoidance_enabled),
                "scenario": cfg_row.to_dict()["scenario"],
                "wave_index": metrics.wave_index,
                "wave_name": WAVE_NAMES.get(metrics.wave_index % 4, "Wave"),
                "auto_cycle": bool(cfg_row.auto_cycle),
                "cruise_speed": round(cfg_row.cruise_speed, 2),
                "total_steps": metrics.total_steps,
                "collision_count": metrics.collision_count,
                "evasion_events": metrics.evasion_events,
                "min_separation": round(metrics.min_separation, 3),
                "lsn": stats["current_lsn"],
                "wasm_mem_kb": round(stats["wasm_memory_bytes"] / 1024.0, 1),
            },
            "runner": rstats,
        }
        if include_drones:
            payload["drones"] = [r.to_dict() for r in drows]
        return payload

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, format: str, *a: Any) -> None:  # noqa: A002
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
                v = json.loads(raw.decode("utf-8"))
                return v if isinstance(v, dict) else {}
            except Exception:
                return {}

        def do_GET(self) -> None:  # noqa: N802
            parsed = urlparse(self.path)
            if parsed.path in ("/api/state", "/health"):
                try:
                    inc = "drones=1" in parsed.query
                    self._send_json(200, build_state_payload(include_drones=inc))
                except Exception as exc:
                    self._send_json(500, {"ok": False, "error": str(exc)})
            else:
                self._send_json(404, {"ok": False, "error": "not found"})

        def do_POST(self) -> None:  # noqa: N802
            path = urlparse(self.path).path
            body = self._read_json()
            try:
                if path == "/api/configure":
                    kwargs = {
                        k: body[k]
                        for k in (
                            "scenario", "drones", "layers", "arena_radius", "cruise_speed", "auto_cycle",
                            "rows", "cols", "failing", "spacing", "plane_alt", "failing_alt",
                            "reform", "avoidance", "auto_start", "auto_fail", "fail_at",
                        )
                        if k in body
                    }
                    if runner is not None:
                        runner.start(**kwargs)
                        self._send_json(200, {"ok": True, "mode": args.mode})
                        return
                    self._send_json(400, {"ok": False, "error": "no live simulator attached"})
                elif path == "/api/sim/play":
                    self._send_json(200, runner.play() if runner else {"ok": False})
                elif path == "/api/sim/pause":
                    self._send_json(200, runner.pause() if runner else {"ok": False})
                elif path == "/api/sim/toggle_pause":
                    self._send_json(200, runner.toggle_pause() if runner else {"ok": False})
                elif path == "/api/sim/step":
                    self._send_json(200, runner.step(int(body.get("steps", 10))) if runner else {"ok": False})
                elif path == "/api/sim/reset":
                    ao = body.get("auto_start", None)
                    self._send_json(200, runner.reset(ao) if runner else {"ok": False})
                elif path == "/api/sim/speed":
                    spd = float(body.get("speed", 1.0))
                    self._send_json(200, runner.set_speed(spd) if runner else {"ok": True, "speed": spd})
                elif path == "/api/sim/auto_start":
                    res = runner.set_auto_start(
                        body.get("auto_start"), body.get("auto_fail"), body.get("fail_at")
                    ) if runner else save_settings(body)
                    self._send_json(200, {"ok": True, **res})
                elif path == "/api/next_wave":
                    with WhiskTcpClient(args.host, args.port) as c:
                        w = c.next_wave(args.module)
                    self._send_json(200, {"ok": True, "wave_index": w, "wave_name": WAVE_NAMES.get(w % 4, "Wave")})
                elif path == "/api/set_cruise_speed":
                    spd = float(body.get("speed", 3.4))
                    with WhiskTcpClient(args.host, args.port) as c:
                        val = c.set_cruise_speed(spd, args.module)
                    self._send_json(200, {"ok": True, "cruise_speed": round(val, 2)})
                elif path == "/api/set_auto_cycle":
                    en = bool(body.get("enable", True))
                    with WhiskTcpClient(args.host, args.port) as c:
                        val = c.set_auto_cycle(en, args.module)
                    self._send_json(200, {"ok": True, "auto_cycle": bool(val)})
                elif path == "/api/trigger_failure":
                    en = bool(body.get("enable", True))
                    with WhiskTcpClient(args.host, args.port) as c:
                        val = c.trigger_failure(en, args.module)
                    self._send_json(200, {"ok": True, "failure_triggered": val})
                elif path == "/api/fail_drone":
                    did = int(body.get("drone_id", 1))
                    en = bool(body.get("enable", True))
                    with WhiskTcpClient(args.host, args.port) as c:
                        st = c.fail_drone(did, en, args.module)
                    self._send_json(200, {"ok": True, "drone_id": did, "status": st})
                elif path == "/api/set_reform":
                    en = bool(body.get("enable", True))
                    with WhiskTcpClient(args.host, args.port) as c:
                        val = c.set_reform(en, args.module)
                    if runner is not None and hasattr(runner, "config"):
                        runner.config["reform"] = en
                    self._send_json(200, {"ok": True, "reform_enabled": val})
                elif path == "/api/set_avoidance":
                    en = bool(body.get("enable", True))
                    with WhiskTcpClient(args.host, args.port) as c:
                        val = c.set_avoidance(en, args.module)
                    if runner is not None and hasattr(runner, "config"):
                        runner.config["avoidance"] = en
                    self._send_json(200, {"ok": True, "avoidance_enabled": val})
                elif path == "/api/tune":
                    with WhiskTcpClient(args.host, args.port) as c:
                        cur = c.get_config(args.module)
                        threat = float(body.get("threat_radius", cur.threat_radius))
                        avoid = float(body.get("avoidance_radius", cur.avoidance_radius))
                        alt = float(body.get("plane_altitude", cur.plane_altitude))
                        fail_alt = float(body.get("failing_altitude", cur.failing_altitude))
                        spacing = float(body.get("plane_spacing", cur.plane_spacing))
                        c.tune_formation(threat, avoid, alt, fail_alt, spacing, args.module)
                        if "cruise_speed" in body:
                            c.set_cruise_speed(float(body["cruise_speed"]), args.module)
                    self._send_json(200, {"ok": True})
                else:
                    self._send_json(404, {"ok": False, "error": "not found"})
            except Exception as exc:
                self._send_json(500, {"ok": False, "error": str(exc)})

    ThreadingHTTPServer.allow_reuse_address = True
    httpd = ThreadingHTTPServer(("127.0.0.1", args.ctrl_port), Handler)
    print(
        f"[sim-ctrl] Native Control Bridge ready on http://127.0.0.1:{args.ctrl_port} "
        f"(mode={args.mode}, whiskdb={args.host}:{args.port})",
        flush=True,
    )
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        httpd.server_close()
        if runner is not None:
            runner.stop()


def main() -> None:
    p = argparse.ArgumentParser(description="Native Local Control Bridge for WhiskDB 3D Drone Simulators")
    p.add_argument("--host", default=os.environ.get("WHISKDB_HOST", "127.0.0.1"))
    p.add_argument("--port", type=int, default=int(os.environ.get("WHISKDB_PORT", "8080")))
    p.add_argument("--ctrl-port", type=int, default=int(os.environ.get("CTRL_PORT", "8090")))
    p.add_argument("--module", default="drone_sim")
    p.add_argument("--wasm", default=str(SIM_ROOT / "wasm" / "build" / "drone_control_whisk.wasm"))
    p.add_argument("--mode", choices=["gazebo", "proxy"], default="proxy")
    p.add_argument("--sim-url", default="http://127.0.0.1:8091")
    p.add_argument("--gazebo-gui", action="store_true")
    p.add_argument("--scenario", choices=["falling_plane", "sky_crossings"], default="sky_crossings")
    p.add_argument("--drones", type=int, default=32)
    p.add_argument("--layers", type=int, default=2)
    p.add_argument("--arena-radius", type=float, default=8.5)
    p.add_argument("--cruise-speed", type=float, default=3.2)
    p.add_argument("--auto-cycle", type=int, choices=[0, 1], default=1)
    p.add_argument("--rows", type=int, default=3)
    p.add_argument("--cols", type=int, default=3)
    p.add_argument("--failing", type=int, default=None)
    p.add_argument("--spacing", type=float, default=1.45)
    p.add_argument("--plane-alt", type=float, default=4.0)
    p.add_argument("--failing-alt", type=float, default=10.0)
    p.add_argument("--reform", type=int, choices=[0, 1], default=1)
    p.add_argument("--avoidance", type=int, choices=[0, 1], default=1)
    p.add_argument("--auto-start", type=int, choices=[0, 1], default=None)
    p.add_argument("--no-auto-start", action="store_true")
    p.add_argument("--auto-fail", type=int, choices=[0, 1], default=None)
    p.add_argument("--fail-at", type=float, default=None)
    args = p.parse_args()
    if args.no_auto_start:
        args.auto_start = 0
    if args.failing is None:
        args.failing = 0 if args.scenario == "sky_crossings" else 1
    run_controller_server(args)


if __name__ == "__main__":
    main()
