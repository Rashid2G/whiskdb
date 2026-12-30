"""Persistent simulation preferences (Auto-Start, Auto-Fail, Speed) shared across
MuJoCo Native GUI, Gazebo Native GUI, Desktop Control Panel, Web UI, and CLI.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any, Dict

SIM_ROOT = Path(__file__).resolve().parent.parent
SETTINGS_PATH = SIM_ROOT / ".sim_settings.json"

DEFAULT_SETTINGS: Dict[str, Any] = {
    "auto_start": True,
    "auto_fail": False,
    "fail_at": 1.2,
    "speed": 1.0,
}


def load_settings() -> Dict[str, Any]:
    out = dict(DEFAULT_SETTINGS)
    try:
        if SETTINGS_PATH.exists():
            data = json.loads(SETTINGS_PATH.read_text())
            if isinstance(data, dict):
                if "auto_start" in data:
                    out["auto_start"] = bool(data["auto_start"])
                if "auto_fail" in data:
                    out["auto_fail"] = bool(data["auto_fail"])
                if "fail_at" in data:
                    out["fail_at"] = max(0.0, float(data["fail_at"]))
                if "speed" in data:
                    out["speed"] = max(0.0, float(data["speed"]))
    except Exception:
        pass
    return out


def save_settings(updates: Dict[str, Any]) -> Dict[str, Any]:
    cur = load_settings()
    for key in ("auto_start", "auto_fail", "fail_at", "speed"):
        if key in updates and updates[key] is not None:
            if key in ("auto_start", "auto_fail"):
                cur[key] = bool(updates[key])
            else:
                cur[key] = max(0.0, float(updates[key]))
    try:
        SETTINGS_PATH.write_text(json.dumps(cur, indent=2) + "\n")
    except Exception:
        pass
    return cur
