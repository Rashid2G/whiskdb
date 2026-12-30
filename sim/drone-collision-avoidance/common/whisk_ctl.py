#!/usr/bin/env python3
"""WhiskDB Live Swarm CLI Controller (works identically for Native Gazebo AND Native MuJoCo).

Controls BOTH the running native simulator (Play/Pause/Step/Reset/Auto-Start/Speed/Scenario)
via the local control bridge AND WhiskDB live flight parameters directly!
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import urllib.request
from pathlib import Path
from typing import Any, Dict, Optional

SIM_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(SIM_ROOT))

from common.sim_settings import load_settings, save_settings  # noqa: E402
from common.whisk_client import SCENARIO_NAMES, STATUS_NAMES, WAVE_NAMES, WhiskTcpClient  # noqa: E402


def _api(url: str, path: str, method: str = "POST", payload: Optional[Dict[str, Any]] = None) -> Optional[Dict[str, Any]]:
    data = json.dumps(payload).encode("utf-8") if payload is not None else None
    headers = {"Content-Type": "application/json"} if data is not None else {}
    req = urllib.request.Request(f"{url.rstrip('/')}{path}", data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=6.0) as resp:
            return json.loads(resp.read().decode("utf-8"))
    except Exception:
        return None


def main() -> None:
    p = argparse.ArgumentParser(description="Live WhiskDB Drone Swarm Controller CLI (Native MuJoCo & Gazebo)")
    p.add_argument("--host", default=os.environ.get("WHISKDB_HOST", "127.0.0.1"))
    p.add_argument("--port", type=int, default=int(os.environ.get("WHISKDB_PORT", "8080")))
    p.add_argument("--api-url", default=f"http://127.0.0.1:{os.environ.get('CTRL_PORT', '8090')}")
    p.add_argument("--module", default="drone_sim")

    sub = p.add_subparsers(dest="cmd", required=True)

    # Playback & scenario lifecycle commands
    sub.add_parser("play", help="Resume paused MuJoCo or Gazebo simulation")
    sub.add_parser("pause", help="Pause running MuJoCo or Gazebo simulation")

    p_step = sub.add_parser("step", help="Single-step physics while paused")
    p_step.add_argument("steps", type=int, nargs="?", default=10)

    p_reset = sub.add_parser("reset", help="Reset scenario (drones, props, sim time, and WhiskDB)")
    p_reset.add_argument("--auto-start", type=int, choices=[0, 1], default=None)

    p_as = sub.add_parser("auto-start", help="Enable or disable Auto-Start on launch & reset")
    p_as.add_argument("state", choices=["on", "off", "1", "0"])

    p_af = sub.add_parser("auto-fail", help="Enable or disable automatic top-drone failure timer")
    p_af.add_argument("state", choices=["on", "off", "1", "0"])
    p_af.add_argument("--delay", type=float, default=None)

    p_spd = sub.add_parser("speed", help="Set MuJoCo simulation speed multiplier (0.25, 0.5, 1.0, 2.0, max)")
    p_spd.add_argument("value")

    # Sky-Crossings mega-swarm controls
    sub.add_parser("next-wave", help="Advance Sky-Crossings mega-swarm to the next 3D crossing wave")

    p_cross = sub.add_parser("crossings", help="Respawn Sky-Crossings mega-swarm with custom drone count")
    p_cross.add_argument("--drones", type=int, default=64)
    p_cross.add_argument("--layers", type=int, default=2)
    p_cross.add_argument("--radius", type=float, default=10.5)
    p_cross.add_argument("--cruise-speed", type=float, default=3.4)
    p_cross.add_argument("--failing", type=int, default=0)

    p_cs = sub.add_parser("cruise-speed", help="Live-adjust Sky-Crossings cruise speed (m/s)")
    p_cs.add_argument("speed", type=float)

    # WhiskDB swarm state commands
    sub.add_parser("fail", help="Trigger intentional motor failure on top/rogue drone(s)")
    sub.add_parser("recover", help="Clear failure flag on top/rogue drone(s)")

    p_fd = sub.add_parser("fail-drone", help="Fail or restore any specific drone by ID")
    p_fd.add_argument("drone_id", type=int)
    p_fd.add_argument("state", choices=["on", "off", "1", "0"], nargs="?", default="on")

    p_ref = sub.add_parser("reform", help="Toggle plane reform after threat passes")
    p_ref.add_argument("state", choices=["on", "off", "1", "0"])

    p_av = sub.add_parser("avoidance", help="Toggle WhiskDB collision avoidance (off = prop-shatter crash demo)")
    p_av.add_argument("state", choices=["on", "off", "1", "0"])

    p_tune = sub.add_parser("tune", help="Live-tune flight parameters in WhiskDB (zero respawn!)")
    p_tune.add_argument("--threat", type=float, default=None)
    p_tune.add_argument("--avoid", type=float, default=None)
    p_tune.add_argument("--alt", type=float, default=None)
    p_tune.add_argument("--top-alt", type=float, default=None)
    p_tune.add_argument("--spacing", type=float, default=None)

    p_scale = sub.add_parser("scale", help="Respawn Falling-Plane swarm with new dimensions")
    p_scale.add_argument("--rows", type=int, required=True)
    p_scale.add_argument("--cols", type=int, required=True)
    p_scale.add_argument("--failing", type=int, default=1)
    p_scale.add_argument("--spacing", type=float, default=1.45)
    p_scale.add_argument("--alt", type=float, default=4.0)
    p_scale.add_argument("--top-alt", type=float, default=10.0)

    sub.add_parser("status", help="Show live simulator state, WhiskDB config, metrics, and drone poses")

    args = p.parse_args()

    if args.cmd == "play":
        print(json.dumps(_api(args.api_url, "/api/sim/play", "POST", {}) or {"ok": False}, indent=2))
        return
    if args.cmd == "pause":
        print(json.dumps(_api(args.api_url, "/api/sim/pause", "POST", {}) or {"ok": False}, indent=2))
        return
    if args.cmd == "step":
        print(json.dumps(_api(args.api_url, "/api/sim/step", "POST", {"steps": args.steps}) or {"ok": False}, indent=2))
        return
    if args.cmd == "reset":
        payload = {} if args.auto_start is None else {"auto_start": bool(args.auto_start)}
        res = _api(args.api_url, "/api/sim/reset", "POST", payload)
        if res is not None:
            print(json.dumps(res, indent=2))
            return
        with WhiskTcpClient(args.host, args.port) as c:
            n = c.reset_scenario(args.module)
            print(f"[whiskdb] Scenario reset in DB ({n} drones).")
        return
    if args.cmd == "auto-start":
        en = args.state in ("on", "1")
        res = _api(args.api_url, "/api/sim/auto_start", "POST", {"auto_start": en})
        print(json.dumps(res or save_settings({"auto_start": en}), indent=2))
        return
    if args.cmd == "auto-fail":
        en = args.state in ("on", "1")
        payload: Dict[str, Any] = {"auto_fail": en}
        if args.delay is not None:
            payload["fail_at"] = max(0.0, args.delay)
        res = _api(args.api_url, "/api/sim/auto_start", "POST", payload)
        print(json.dumps(res or save_settings(payload), indent=2))
        return
    if args.cmd == "speed":
        spd = 0.0 if args.value.lower() == "max" else max(0.0, float(args.value))
        res = _api(args.api_url, "/api/sim/speed", "POST", {"speed": spd})
        print(json.dumps(res or save_settings({"speed": spd}), indent=2))
        return
    if args.cmd == "crossings":
        payload = {
            "scenario": "sky_crossings",
            "drones": args.drones,
            "layers": args.layers,
            "arena_radius": args.radius,
            "cruise_speed": args.cruise_speed,
            "failing": args.failing,
        }
        res = _api(args.api_url, "/api/configure", "POST", payload)
        if res is not None:
            print(json.dumps(res, indent=2))
            return
        with WhiskTcpClient(args.host, args.port) as c:
            n, _ = c.configure_crossing(args.drones, args.radius, args.cruise_speed, args.layers, args.failing, True, args.module)
            print(f"[whiskdb] Configured {n}-drone Sky-Crossings scenario.")
        return
    if args.cmd == "scale":
        payload = {
            "scenario": "falling_plane",
            "rows": args.rows,
            "cols": args.cols,
            "failing": args.failing,
            "spacing": args.spacing,
            "plane_alt": args.alt,
            "failing_alt": args.top_alt,
        }
        res = _api(args.api_url, "/api/configure", "POST", payload)
        if res is not None:
            print(json.dumps(res, indent=2))
            return
        with WhiskTcpClient(args.host, args.port) as c:
            n, _ = c.configure_swarm(args.rows, args.cols, args.failing, args.spacing, args.alt, args.top_alt, True, args.module)
            print(f"[whiskdb] Configured {n}-drone Falling-Plane scenario.")
        return

    with WhiskTcpClient(args.host, args.port) as c:
        if args.cmd == "next-wave":
            w = c.next_wave(args.module)
            print(f"[whiskdb] Advanced to wave {w} ({WAVE_NAMES.get(w % 4, 'Wave')})")
        elif args.cmd == "cruise-speed":
            v = c.set_cruise_speed(args.speed, args.module)
            print(f"[whiskdb] cruise_speed = {v:.2f} m/s")
        elif args.cmd == "fail":
            print(f"[whiskdb] failure_triggered = {c.trigger_failure(True, args.module)}")
        elif args.cmd == "recover":
            print(f"[whiskdb] failure_triggered = {c.trigger_failure(False, args.module)}")
        elif args.cmd == "fail-drone":
            en = args.state in ("on", "1")
            st = c.fail_drone(args.drone_id, en, args.module)
            print(f"[whiskdb] drone_{args.drone_id} status = {STATUS_NAMES.get(st, str(st))}")
        elif args.cmd == "reform":
            en = args.state in ("on", "1")
            print(f"[whiskdb] reform_enabled = {c.set_reform(en, args.module)}")
        elif args.cmd == "avoidance":
            en = args.state in ("on", "1")
            print(f"[whiskdb] avoidance_enabled = {c.set_avoidance(en, args.module)}")
        elif args.cmd == "tune":
            cur = c.get_config(args.module)
            threat = cur.threat_radius if args.threat is None else args.threat
            avoid = cur.avoidance_radius if args.avoid is None else args.avoid
            alt = cur.plane_altitude if args.alt is None else args.alt
            top_alt = cur.failing_altitude if args.top_alt is None else args.top_alt
            spacing = cur.plane_spacing if args.spacing is None else args.spacing
            c.tune_formation(threat, avoid, alt, top_alt, spacing, args.module)
            print(f"[whiskdb] tuned live: alt={alt:.2f}m threat_r={threat:.2f}m avoid_r={avoid:.2f}m")
        elif args.cmd == "status":
            api_st = _api(args.api_url, "/api/state?drones=0", "GET")
            m = c.get_metrics(args.module)
            cfg = c.get_config(args.module)
            st = c.stats()
            tables = c.list_tables()
            rows = c.scan_drones(tables["drones"]) if "drones" in tables else []
            out = {
                "runner": (api_st or {}).get("runner", load_settings()),
                "config": cfg.to_dict(),
                "metrics": {
                    "scenario": SCENARIO_NAMES.get(m.scenario_mode, "falling_plane"),
                    "wave": f"{m.wave_index} ({WAVE_NAMES.get(m.wave_index % 4, 'Wave')})",
                    "total_drones": m.total_drones,
                    "active_count": m.plane_count,
                    "failing_count": m.failing_count,
                    "evading": m.evading_count,
                    "in_transit": m.reforming_count,
                    "crashed": m.crashed_count,
                    "total_rpcs": m.total_steps,
                    "whiskdb_collisions": m.collision_count,
                    "min_separation_m": round(m.min_separation, 3),
                    "whiskdb_lsn": st["current_lsn"],
                },
                "sample_drones": [
                    {
                        "id": r.id,
                        "group": r.group_id,
                        "role": "failing" if r.role == 1 else "active",
                        "status": STATUS_NAMES.get(r.status, str(r.status)),
                        "pos": [round(r.x, 2), round(r.y, 2), round(r.z, 2)],
                    }
                    for r in sorted(rows, key=lambda d: d.id)[:12]
                ],
            }
            print(json.dumps(out, indent=2))


if __name__ == "__main__":
    main()
