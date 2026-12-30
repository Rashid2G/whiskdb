#!/usr/bin/env python3
"""Native Desktop GUI Control Panel (Tkinter) for WhiskDB 3D Drone Simulators.

Works identically alongside BOTH native 3D simulators:
  - Native MuJoCo Skydio X2 GUI (`./run.sh mujoco-native --gui`)
  - Native Gazebo Harmonic X3 UAV GUI (`./run.sh gazebo-gui`)

Supports switching live between BOTH scenarios:
  1. Sky-Crossings Mega-Swarm (3D multi-wave antipodal vortex, 4-way crossfire,
     double-helix vertical inversion — up to 150-200+ drones!)
  2. Falling-Plane Formation (tight grid dodging failing top drone(s))
"""

from __future__ import annotations

import argparse
import json
import os
import threading
import time
import tkinter as tk
from tkinter import ttk
import urllib.request
from typing import Any, Dict, Optional

BG = "#0b1220"
CARD = "#111a2e"
BORDER = "#1e293b"
FG = "#e2e8f0"
MUTED = "#94a3b8"
ACCENT = "#38bdf8"
RED = "#ef4444"
GREEN = "#10b981"
AMBER = "#f59e0b"
PURPLE = "#a855f7"
SLATE = "#334155"
SLATE_DARK = "#1e293b"


def http_json(url: str, method: str = "GET", payload: Optional[Dict[str, Any]] = None, timeout: float = 4.0) -> Dict[str, Any]:
    data = json.dumps(payload).encode("utf-8") if payload is not None else None
    headers = {"Content-Type": "application/json"} if data is not None else {}
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


class SwarmControlPanel:
    def __init__(self, root: tk.Tk, base_url: str) -> None:
        self.root = root
        self.base_url = base_url.rstrip("/")
        self.connected = False
        self._closing = False
        self._synced_initial = False
        self._dragging_slider = False
        self._tune_job: Optional[str] = None

        self.state_paused = False
        self.state_scenario = "sky_crossings"
        self.state_reform = True
        self.state_avoidance = True
        self.state_auto_cycle = True
        self.state_speed = 1.0
        self.state_total_drones = 64

        self.root.title("WhiskDB Native Swarm Control Panel")
        self.root.configure(bg=BG)
        self.root.geometry("405x860+24+40")
        self.root.minsize(380, 680)
        self.root.protocol("WM_DELETE_WINDOW", self.on_close)

        self._setup_styles()
        self._build_ui()
        self._bind_shortcuts()

        self._latest_state: Optional[Dict[str, Any]] = None
        self._state_lock = threading.Lock()
        threading.Thread(target=self._poll_loop, daemon=True).start()
        self.root.after(150, self._refresh_ui)

    def _setup_styles(self) -> None:
        style = ttk.Style()
        try:
            style.theme_use("clam")
        except Exception:
            pass
        style.configure("TFrame", background=BG)
        style.configure("Card.TFrame", background=CARD)
        style.configure("TLabel", background=CARD, foreground=FG, font=("TkDefaultFont", 9))
        style.configure("Muted.TLabel", background=CARD, foreground=MUTED, font=("TkDefaultFont", 8))
        style.configure(
            "Horizontal.TScale",
            background=CARD,
            troughcolor=SLATE_DARK,
            bordercolor=BORDER,
            lightcolor=ACCENT,
            darkcolor=ACCENT,
        )

    def _make_btn(
        self,
        parent: tk.Widget,
        text: str,
        cmd,
        bg: str = SLATE,
        fg: str = "#ffffff",
        font_size: int = 9,
        bold: bool = True,
        pady: int = 6,
    ) -> tk.Button:
        return tk.Button(
            parent,
            text=text,
            command=cmd,
            bg=bg,
            fg=fg,
            activebackground=bg,
            activeforeground=fg,
            relief=tk.FLAT,
            bd=0,
            highlightthickness=1,
            highlightbackground=BORDER,
            padx=8,
            pady=pady,
            cursor="hand2",
            font=("TkDefaultFont", font_size, "bold" if bold else "normal"),
        )

    def _make_card(self, parent: tk.Widget, title: str) -> tk.Frame:
        outer = tk.Frame(parent, bg=CARD, highlightbackground=BORDER, highlightthickness=1, padx=10, pady=8)
        outer.pack(fill=tk.X, padx=10, pady=(0, 8))
        tk.Label(outer, text=title, bg=CARD, fg=ACCENT, font=("TkDefaultFont", 9, "bold")).pack(anchor="w", pady=(0, 6))
        return outer

    def _build_ui(self) -> None:
        canvas = tk.Canvas(self.root, bg=BG, highlightthickness=0)
        vbar = ttk.Scrollbar(self.root, orient="vertical", command=canvas.yview)
        body = tk.Frame(canvas, bg=BG)
        body.bind("<Configure>", lambda _e: canvas.configure(scrollregion=canvas.bbox("all")))
        win_id = canvas.create_window((0, 0), window=body, anchor="nw")
        canvas.bind("<Configure>", lambda e: canvas.itemconfigure(win_id, width=e.width))
        canvas.configure(yscrollcommand=vbar.set)
        canvas.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)
        vbar.pack(side=tk.RIGHT, fill=tk.Y)

        def _on_wheel(ev: tk.Event) -> None:
            if ev.num == 4 or (getattr(ev, "delta", 0) > 0):
                canvas.yview_scroll(-2, "units")
            else:
                canvas.yview_scroll(2, "units")

        canvas.bind_all("<Button-4>", _on_wheel)
        canvas.bind_all("<Button-5>", _on_wheel)

        # ── Header ────────────────────────────────────────────────────────────
        hdr = tk.Frame(body, bg=BG, padx=10, pady=8)
        hdr.pack(fill=tk.X)
        top_row = tk.Frame(hdr, bg=BG)
        top_row.pack(fill=tk.X)
        tk.Label(top_row, text="WHISKDB NATIVE SWARM", bg=BG, fg=ACCENT, font=("TkDefaultFont", 11, "bold")).pack(side=tk.LEFT)
        self.lbl_run_badge = tk.Label(
            top_row, text="CONNECTING", bg=SLATE, fg="#ffffff",
            font=("TkDefaultFont", 8, "bold"), padx=7, pady=2,
        )
        self.lbl_run_badge.pack(side=tk.RIGHT)

        sub_row = tk.Frame(hdr, bg=BG)
        sub_row.pack(fill=tk.X, pady=(2, 0))
        self.lbl_mode = tk.Label(sub_row, text="Waiting for native simulator...", bg=BG, fg=MUTED, font=("TkDefaultFont", 8))
        self.lbl_mode.pack(side=tk.LEFT)
        self.lbl_time = tk.Label(sub_row, text="t = 0.00 s", bg=BG, fg=FG, font=("TkDefaultFont", 8, "bold"))
        self.lbl_time.pack(side=tk.RIGHT)

        # ── 1. Playback, Reset & Auto-Start ──────────────────────────────────
        c1 = self._make_card(body, "PLAYBACK & RESET")
        row_pb = tk.Frame(c1, bg=CARD)
        row_pb.pack(fill=tk.X, pady=(0, 6))
        row_pb.columnconfigure((0, 1, 2), weight=1, uniform="pb")

        self.btn_play_pause = self._make_btn(row_pb, "⏸ Pause", self.act_toggle_pause, bg=GREEN, fg="#042217")
        self.btn_play_pause.grid(row=0, column=0, sticky="ew", padx=(0, 4))

        self.btn_step = self._make_btn(row_pb, "⏭ Step", lambda: self._post("/api/sim/step", {"steps": 10}), bg=SLATE)
        self.btn_step.grid(row=0, column=1, sticky="ew", padx=2)

        self.btn_reset = self._make_btn(row_pb, "↺ Reset All", self.act_reset, bg="#0284c7", fg="#ffffff")
        self.btn_reset.grid(row=0, column=2, sticky="ew", padx=(4, 0))

        opt_row1 = tk.Frame(c1, bg=CARD)
        opt_row1.pack(fill=tk.X, pady=(2, 3))
        self.var_auto_start = tk.BooleanVar(value=True)
        tk.Checkbutton(
            opt_row1,
            text="Auto-Start Simulation (on launch & reset)",
            variable=self.var_auto_start,
            command=self.act_update_autostart,
            bg=CARD, fg=FG, selectcolor=SLATE_DARK,
            activebackground=CARD, activeforeground=FG,
            font=("TkDefaultFont", 9),
        ).pack(side=tk.LEFT)

        opt_row2 = tk.Frame(c1, bg=CARD)
        opt_row2.pack(fill=tk.X, pady=(0, 6))
        self.var_auto_fail = tk.BooleanVar(value=False)
        tk.Checkbutton(
            opt_row2,
            text="Auto-Fail Top Drone at",
            variable=self.var_auto_fail,
            command=self.act_update_autostart,
            bg=CARD, fg=FG, selectcolor=SLATE_DARK,
            activebackground=CARD, activeforeground=FG,
            font=("TkDefaultFont", 9),
        ).pack(side=tk.LEFT)
        self.var_fail_at = tk.DoubleVar(value=1.2)
        sp_fail = tk.Spinbox(
            opt_row2, from_=0.0, to=30.0, increment=0.2, width=5,
            textvariable=self.var_fail_at, command=self.act_update_autostart,
            bg=SLATE_DARK, fg=FG, buttonbackground=SLATE, insertbackground=FG, relief=tk.FLAT,
        )
        sp_fail.pack(side=tk.LEFT, padx=(4, 2))
        sp_fail.bind("<Return>", lambda _e: self.act_update_autostart())
        tk.Label(opt_row2, text="s", bg=CARD, fg=MUTED, font=("TkDefaultFont", 9)).pack(side=tk.LEFT)

        self.speed_frame = tk.Frame(c1, bg=CARD)
        self.speed_frame.pack(fill=tk.X)
        tk.Label(self.speed_frame, text="Speed:", bg=CARD, fg=MUTED, font=("TkDefaultFont", 8)).pack(side=tk.LEFT, padx=(0, 6))
        self.speed_btns: Dict[float, tk.Button] = {}
        for spd, lbl in ((0.25, "0.25×"), (0.5, "0.5×"), (1.0, "1×"), (2.0, "2×"), (0.0, "Max")):
            b = self._make_btn(
                self.speed_frame, lbl, lambda s=spd: self.act_set_speed(s),
                bg=SLATE_DARK, fg=FG, font_size=8, pady=3,
            )
            b.pack(side=tk.LEFT, expand=True, fill=tk.X, padx=1)
            self.speed_btns[spd] = b

        # ── 2. Mega-Swarm Sky-Crossings Scenario Controls ────────────────────
        c_sc = self._make_card(body, "SCENARIO: SKY-CROSSINGS MEGA-SWARM")
        self.lbl_wave = tk.Label(
            c_sc, text="Wave 0 — Antipodal Vortex Swap", bg=SLATE_DARK, fg=ACCENT,
            font=("TkDefaultFont", 9, "bold"), padx=8, pady=4, anchor="w",
        )
        self.lbl_wave.pack(fill=tk.X, pady=(0, 6))

        w_row = tk.Frame(c_sc, bg=CARD)
        w_row.pack(fill=tk.X, pady=(0, 6))
        w_row.columnconfigure((0, 1), weight=1, uniform="wv")
        self._make_btn(
            w_row, "⚡ Next Wave", lambda: self._post("/api/next_wave", {}, note="Advancing to next 3D crossing wave..."),
            bg=PURPLE, fg="#ffffff",
        ).grid(row=0, column=0, sticky="ew", padx=(0, 3))

        self.btn_auto_cycle = self._make_btn(w_row, "Auto-Cycle: ON", self.act_toggle_auto_cycle, bg=GREEN, fg="#042217")
        self.btn_auto_cycle.grid(row=0, column=1, sticky="ew", padx=(3, 0))

        # Mega-swarm one-click presets
        mp_row = tk.Frame(c_sc, bg=CARD)
        mp_row.pack(fill=tk.X, pady=(0, 6))
        for cnt, ly, rad, lbl in (
            (24, 2, 7.5, "24 (Gazebo)"),
            (32, 2, 8.5, "32"),
            (64, 2, 10.5, "64"),
            (100, 3, 12.0, "100"),
            (144, 4, 15.5, "144!"),
        ):
            self._make_btn(
                mp_row, lbl,
                lambda n=cnt, l=ly, r=rad: self._apply_crossing_preset(n, l, r),
                bg=SLATE_DARK, fg=FG, font_size=8, pady=3,
            ).pack(side=tk.LEFT, expand=True, fill=tk.X, padx=1)

        cg_row = tk.Frame(c_sc, bg=CARD)
        cg_row.pack(fill=tk.X, pady=(0, 6))
        self.var_swarm_n = tk.IntVar(value=64)
        self.var_layers = tk.IntVar(value=2)
        self.var_radius = tk.DoubleVar(value=10.5)
        self.var_cross_fail = tk.IntVar(value=0)
        for lbl, var, lo, hi, inc in [
            ("Drones", self.var_swarm_n, 8, 250, 4),
            ("Layers", self.var_layers, 1, 5, 1),
            ("Radius", self.var_radius, 6.0, 28.0, 0.5),
            ("Rogue", self.var_cross_fail, 0, 12, 1),
        ]:
            fbox = tk.Frame(cg_row, bg=CARD)
            fbox.pack(side=tk.LEFT, expand=True, fill=tk.X, padx=2)
            tk.Label(fbox, text=lbl, bg=CARD, fg=MUTED, font=("TkDefaultFont", 8)).pack(anchor="w")
            tk.Spinbox(
                fbox, from_=lo, to=hi, increment=inc, width=5, textvariable=var,
                bg=SLATE_DARK, fg=FG, buttonbackground=SLATE, insertbackground=FG, relief=tk.FLAT,
            ).pack(fill=tk.X)

        self._make_btn(
            c_sc, "Launch Sky-Crossings Mega-Swarm", self.act_apply_crossing,
            bg=ACCENT, fg="#04131c", font_size=9, pady=6,
        ).pack(fill=tk.X)

        # ── 3. Classic Falling-Plane Scenario Presets ────────────────────────
        c4 = self._make_card(body, "SCENARIO: FALLING-PLANE FORMATION")
        p_row = tk.Frame(c4, bg=CARD)
        p_row.pack(fill=tk.X, pady=(0, 6))
        for r, c, f in ((3, 3, 1), (5, 5, 2), (7, 7, 3), (10, 10, 5)):
            self._make_btn(
                p_row, f"{r}×{c}+{f}",
                lambda rr=r, cc=c, ff=f: self._apply_plane_preset(rr, cc, ff),
                bg=SLATE_DARK, fg=FG, font_size=8, pady=3,
            ).pack(side=tk.LEFT, expand=True, fill=tk.X, padx=1)

        g_row = tk.Frame(c4, bg=CARD)
        g_row.pack(fill=tk.X, pady=(0, 6))
        self.var_rows = tk.IntVar(value=3)
        self.var_cols = tk.IntVar(value=3)
        self.var_failing = tk.IntVar(value=1)
        self.var_spacing_cfg = tk.DoubleVar(value=1.45)
        for lbl, var, lo, hi, inc in [
            ("Rows", self.var_rows, 2, 20, 1),
            ("Cols", self.var_cols, 2, 20, 1),
            ("Fail", self.var_failing, 1, 15, 1),
            ("Space", self.var_spacing_cfg, 0.95, 3.5, 0.05),
        ]:
            fbox = tk.Frame(g_row, bg=CARD)
            fbox.pack(side=tk.LEFT, expand=True, fill=tk.X, padx=2)
            tk.Label(fbox, text=lbl, bg=CARD, fg=MUTED, font=("TkDefaultFont", 8)).pack(anchor="w")
            tk.Spinbox(
                fbox, from_=lo, to=hi, increment=inc, width=5, textvariable=var,
                bg=SLATE_DARK, fg=FG, buttonbackground=SLATE, insertbackground=FG, relief=tk.FLAT,
            ).pack(fill=tk.X)

        self._make_btn(
            c4, "Launch Falling-Plane Formation", self.act_apply_plane,
            bg=SLATE, fg="#ffffff", font_size=9, pady=5,
        ).pack(fill=tk.X)

        # ── 4. Live WhiskDB Safety & Fault Injection ─────────────────────────
        c2 = self._make_card(body, "WHISKDB SAFETY & FAULT INJECTION")
        row_tog = tk.Frame(c2, bg=CARD)
        row_tog.pack(fill=tk.X, pady=(0, 6))
        row_tog.columnconfigure((0, 1), weight=1, uniform="tg")

        self.btn_avoid = self._make_btn(row_tog, "Avoidance: ON", self.act_toggle_avoidance, bg=GREEN, fg="#042217")
        self.btn_avoid.grid(row=0, column=0, sticky="ew", padx=(0, 3))

        self.btn_reform = self._make_btn(row_tog, "Reform: ON", self.act_toggle_reform, bg=GREEN, fg="#042217")
        self.btn_reform.grid(row=0, column=1, sticky="ew", padx=(3, 0))

        row_fail = tk.Frame(c2, bg=CARD)
        row_fail.pack(fill=tk.X, pady=(0, 6))
        row_fail.columnconfigure((0, 1), weight=1, uniform="fl")

        self.btn_fail = self._make_btn(
            row_fail, "⚠ Drop Top/Rogue", lambda: self._post("/api/trigger_failure", {"enable": True}),
            bg=RED, fg="#ffffff",
        )
        self.btn_fail.grid(row=0, column=0, sticky="ew", padx=(0, 3))

        self.btn_recover = self._make_btn(
            row_fail, "✓ Recover Top", lambda: self._post("/api/trigger_failure", {"enable": False}),
            bg=SLATE, fg="#ffffff",
        )
        self.btn_recover.grid(row=0, column=1, sticky="ew", padx=(3, 0))

        row_single = tk.Frame(c2, bg=CARD)
        row_single.pack(fill=tk.X)
        tk.Label(row_single, text="Drone #:", bg=CARD, fg=MUTED, font=("TkDefaultFont", 8)).pack(side=tk.LEFT, padx=(0, 4))
        self.var_drone_id = tk.IntVar(value=5)
        self.sp_drone_id = tk.Spinbox(
            row_single, from_=1, to=2048, width=5, textvariable=self.var_drone_id,
            bg=SLATE_DARK, fg=FG, buttonbackground=SLATE, insertbackground=FG, relief=tk.FLAT,
        )
        self.sp_drone_id.pack(side=tk.LEFT, padx=(0, 6))
        self._make_btn(
            row_single, "Kill Drone", lambda: self._post("/api/fail_drone", {"drone_id": self.var_drone_id.get(), "enable": True}),
            bg="#b91c1c", fg="#ffffff", font_size=8, pady=4,
        ).pack(side=tk.LEFT, expand=True, fill=tk.X, padx=(0, 3))
        self._make_btn(
            row_single, "Restore", lambda: self._post("/api/fail_drone", {"drone_id": self.var_drone_id.get(), "enable": False}),
            bg=SLATE, fg="#ffffff", font_size=8, pady=4,
        ).pack(side=tk.LEFT, expand=True, fill=tk.X, padx=(3, 0))

        # ── 5. Live Flight Tuning Sliders (Zero Respawn) ─────────────────────
        c3 = self._make_card(body, "LIVE WHISKDB PARAMETERS (NO RESPAWN)")
        self.sliders: Dict[str, tuple[tk.DoubleVar, tk.Label]] = {}
        slider_specs = [
            ("cruise_speed", "Cruise Speed (m/s)", 1.2, 5.5, 3.4, "{:.1f} m/s"),
            ("avoidance_radius", "Peer Safety Bubble (m)", 0.9, 2.8, 1.65, "{:.2f} m"),
            ("threat_radius", "Falling Threat Radius (m)", 1.2, 6.0, 2.85, "{:.2f} m"),
            ("plane_altitude", "Plane Altitude (m)", 2.0, 12.0, 4.0, "{:.1f} m"),
        ]
        for key, label, lo, hi, default, fmt in slider_specs:
            r = tk.Frame(c3, bg=CARD)
            r.pack(fill=tk.X, pady=2)
            top = tk.Frame(r, bg=CARD)
            top.pack(fill=tk.X)
            tk.Label(top, text=label, bg=CARD, fg=FG, font=("TkDefaultFont", 8)).pack(side=tk.LEFT)
            val_lbl = tk.Label(top, text=fmt.format(default), bg=CARD, fg=ACCENT, font=("TkDefaultFont", 8, "bold"))
            val_lbl.pack(side=tk.RIGHT)
            var = tk.DoubleVar(value=default)
            sc = ttk.Scale(
                r, from_=lo, to=hi, variable=var, orient=tk.HORIZONTAL,
                command=lambda _v, k=key, f=fmt: self._on_slider_move(k, f),
            )
            sc.bind("<ButtonPress-1>", lambda _e: setattr(self, "_dragging_slider", True))
            sc.bind("<ButtonRelease-1>", lambda _e: self._on_slider_release())
            sc.pack(fill=tk.X)
            self.sliders[key] = (var, val_lbl)

        # ── 6. Live Telemetry ────────────────────────────────────────────────
        c5 = self._make_card(body, "LIVE WHISKDB TELEMETRY")
        self.telem_labels: Dict[str, tk.Label] = {}
        for key, label in [
            ("drones", "Drones (Active + Rogue)"),
            ("states", "Evading / In-Transit / Crashed"),
            ("collisions", "Collisions (Physics / DB)"),
            ("props", "Broken Propellers"),
            ("sep", "Min Separation"),
            ("perf", "WhiskDB Exec p50 / RPCs"),
        ]:
            row = tk.Frame(c5, bg=CARD)
            row.pack(fill=tk.X, pady=1)
            tk.Label(row, text=label, bg=CARD, fg=MUTED, font=("TkDefaultFont", 8)).pack(side=tk.LEFT)
            val = tk.Label(row, text="-", bg=CARD, fg=FG, font=("TkDefaultFont", 8, "bold"))
            val.pack(side=tk.RIGHT)
            self.telem_labels[key] = val

        self.lbl_status = tk.Label(
            body,
            text="Hotkeys: Space=Play/Pause  R=Reset  W=Next Wave  V=Avoid  F=Drop",
            bg=BG, fg=MUTED, font=("TkDefaultFont", 8), pady=4,
        )
        self.lbl_status.pack(fill=tk.X, padx=10)

    def _bind_shortcuts(self) -> None:
        self.root.bind("<space>", lambda _e: self.act_toggle_pause())
        self.root.bind("r", lambda _e: self.act_reset())
        self.root.bind("R", lambda _e: self.act_reset())
        self.root.bind("w", lambda _e: self._post("/api/next_wave", {}, note="Advancing to next wave..."))
        self.root.bind("W", lambda _e: self._post("/api/next_wave", {}, note="Advancing to next wave..."))
        self.root.bind("f", lambda _e: self._post("/api/trigger_failure", {"enable": True}))
        self.root.bind("g", lambda _e: self.act_toggle_reform())
        self.root.bind("v", lambda _e: self.act_toggle_avoidance())

    def _set_status(self, msg: str) -> None:
        self.lbl_status.configure(text=msg)

    def _post(self, path: str, payload: Optional[Dict[str, Any]] = None, note: str = "") -> None:
        if note:
            self._set_status(note)

        def _work() -> None:
            try:
                http_json(f"{self.base_url}{path}", method="POST", payload=payload or {}, timeout=8.0)
            except Exception as exc:
                self.root.after(0, lambda: self._set_status(f"Error: {exc}"))

        threading.Thread(target=_work, daemon=True).start()

    def act_toggle_pause(self) -> None:
        if self.state_paused:
            self._post("/api/sim/play", {}, note="Resuming simulation...")
        else:
            self._post("/api/sim/pause", {}, note="Pausing simulation...")

    def act_reset(self) -> None:
        self._post("/api/sim/reset", {}, note="Resetting scenario & repairing propellers...")

    def act_update_autostart(self) -> None:
        try:
            fail_at = float(self.var_fail_at.get())
        except Exception:
            fail_at = 1.2
        self._post(
            "/api/sim/auto_start",
            {
                "auto_start": bool(self.var_auto_start.get()),
                "auto_fail": bool(self.var_auto_fail.get()),
                "fail_at": fail_at,
            },
            note=f"Saved: Auto-Start={'ON' if self.var_auto_start.get() else 'OFF'}",
        )

    def act_set_speed(self, spd: float) -> None:
        self.state_speed = spd
        self._update_speed_buttons()
        self._post("/api/sim/speed", {"speed": spd}, note=f"Speed = {'MAX' if spd == 0 else f'{spd}x'}")

    def act_toggle_auto_cycle(self) -> None:
        self.state_auto_cycle = not self.state_auto_cycle
        self._post("/api/set_auto_cycle", {"enable": self.state_auto_cycle}, note=f"Auto-Cycle = {'ON' if self.state_auto_cycle else 'OFF'}")

    def act_toggle_reform(self) -> None:
        self.state_reform = not self.state_reform
        self._post("/api/set_reform", {"enable": self.state_reform}, note=f"Reform = {'ON' if self.state_reform else 'OFF'}")

    def act_toggle_avoidance(self) -> None:
        self.state_avoidance = not self.state_avoidance
        self._post(
            "/api/set_avoidance",
            {"enable": self.state_avoidance},
            note=f"Avoidance = {'ON' if self.state_avoidance else 'OFF (Mass Crash Demo!)'}",
        )

    def _on_slider_move(self, key: str, fmt: str) -> None:
        var, lbl = self.sliders[key]
        lbl.configure(text=fmt.format(var.get()))
        if self._tune_job is not None:
            self.root.after_cancel(self._tune_job)
        self._tune_job = self.root.after(80, self._push_tune)

    def _on_slider_release(self) -> None:
        self._dragging_slider = False
        self._push_tune()

    def _push_tune(self) -> None:
        self._tune_job = None
        payload = {k: round(var.get(), 3) for k, (var, _) in self.sliders.items()}
        self._post("/api/tune", payload)

    def _apply_crossing_preset(self, count: int, layers: int, radius: float) -> None:
        self.var_swarm_n.set(count)
        self.var_layers.set(layers)
        self.var_radius.set(radius)
        self.act_apply_crossing()

    def act_apply_crossing(self) -> None:
        try:
            payload = {
                "scenario": "sky_crossings",
                "drones": int(self.var_swarm_n.get()),
                "layers": int(self.var_layers.get()),
                "arena_radius": float(self.var_radius.get()),
                "cruise_speed": round(self.sliders["cruise_speed"][0].get(), 2),
                "failing": int(self.var_cross_fail.get()),
                "auto_cycle": self.state_auto_cycle,
                "avoidance": self.state_avoidance,
                "auto_start": bool(self.var_auto_start.get()),
                "auto_fail": bool(self.var_auto_fail.get()),
                "fail_at": float(self.var_fail_at.get()),
            }
        except Exception as exc:
            self._set_status(f"Invalid input: {exc}")
            return
        self._post("/api/configure", payload, note=f"Spawning {payload['drones']}-drone Sky-Crossings Mega-Swarm...")

    def _apply_plane_preset(self, rows: int, cols: int, failing: int) -> None:
        self.var_rows.set(rows)
        self.var_cols.set(cols)
        self.var_failing.set(failing)
        self.act_apply_plane()

    def act_apply_plane(self) -> None:
        try:
            payload = {
                "scenario": "falling_plane",
                "rows": int(self.var_rows.get()),
                "cols": int(self.var_cols.get()),
                "failing": int(self.var_failing.get()),
                "spacing": float(self.var_spacing_cfg.get()),
                "plane_alt": round(self.sliders["plane_altitude"][0].get(), 2),
                "failing_alt": 10.0,
                "reform": self.state_reform,
                "avoidance": self.state_avoidance,
                "auto_start": bool(self.var_auto_start.get()),
                "auto_fail": bool(self.var_auto_fail.get()),
                "fail_at": float(self.var_fail_at.get()),
            }
        except Exception as exc:
            self._set_status(f"Invalid input: {exc}")
            return
        self._post("/api/configure", payload, note=f"Spawning {payload['rows']}×{payload['cols']}+{payload['failing']} Falling-Plane...")

    def _update_speed_buttons(self) -> None:
        for spd, b in self.speed_btns.items():
            active = abs(spd - self.state_speed) < 1e-3
            b.configure(bg=ACCENT if active else SLATE_DARK, fg="#04131c" if active else FG)

    def _poll_loop(self) -> None:
        while not self._closing:
            try:
                st = http_json(f"{self.base_url}/api/state?drones=0", timeout=1.5)
                with self._state_lock:
                    self._latest_state = st
                    self.connected = True
            except Exception:
                with self._state_lock:
                    self.connected = False
            time.sleep(0.20)

    def _refresh_ui(self) -> None:
        if self._closing:
            return
        with self._state_lock:
            st = self._latest_state
            ok = self.connected

        if not ok or st is None:
            self.lbl_run_badge.configure(text="CONNECTING", bg=SLATE, fg="#ffffff")
            self.root.after(200, self._refresh_ui)
            return

        r = st.get("runner") or {}
        m = st.get("metrics") or {}
        c = st.get("config") or {}

        self.state_paused = bool(r.get("paused", False))
        self.state_scenario = str(c.get("scenario", "sky_crossings"))
        self.state_reform = bool(m.get("reform_enabled", True))
        self.state_avoidance = bool(m.get("avoidance_enabled", True))
        self.state_auto_cycle = bool(c.get("auto_cycle", True))
        self.state_total_drones = int(m.get("total_drones", 10))
        self.sp_drone_id.configure(to=max(1, self.state_total_drones))

        if not self._synced_initial and c:
            self._synced_initial = True
            self.var_auto_start.set(bool(r.get("auto_start", True)))
            self.var_auto_fail.set(bool(r.get("auto_fail", False)))
            self.var_fail_at.set(round(float(r.get("fail_at", 1.2)), 2))
            self.var_swarm_n.set(int(c.get("swarm_count", 64)))
            self.var_layers.set(int(c.get("layers", 2)))
            self.var_radius.set(round(float(c.get("arena_radius", 10.5)), 1))
            self.var_rows.set(int(c.get("rows", 3)))
            self.var_cols.set(int(c.get("cols", 3)))
            self.var_failing.set(max(1, int(c.get("failing", 1))))
            self.var_spacing_cfg.set(round(float(c.get("spacing", 1.45)), 2))
            self.state_speed = float(r.get("speed", 1.0))
            self._update_speed_buttons()

        if not self._dragging_slider and c:
            sync_map = [
                ("cruise_speed", c.get("cruise_speed"), "{:.1f} m/s"),
                ("avoidance_radius", c.get("avoidance_radius"), "{:.2f} m"),
                ("threat_radius", c.get("threat_radius"), "{:.2f} m"),
                ("plane_altitude", c.get("plane_alt"), "{:.1f} m"),
            ]
            for key, val, fmt in sync_map:
                if val is not None:
                    var, lbl = self.sliders[key]
                    if abs(var.get() - float(val)) > 0.02:
                        var.set(float(val))
                        lbl.configure(text=fmt.format(float(val)))

        mode_str = str(r.get("mode", "native"))
        self.lbl_mode.configure(text=f"Native Sim: {mode_str}  •  Scenario: {self.state_scenario}")
        sim_t = float(r.get("sim_t", 0.0))
        self.lbl_time.configure(text=f"t = {sim_t:5.2f} s")

        if self.state_scenario == "sky_crossings":
            w_idx = int(m.get("wave_index", 0))
            w_name = str(m.get("wave_name", "Antipodal Vortex Swap"))
            self.lbl_wave.configure(text=f"Wave {w_idx} — {w_name}", fg=ACCENT)
        else:
            self.lbl_wave.configure(text="Active Scenario: Falling-Plane Formation", fg=MUTED)

        if self.state_paused:
            self.lbl_run_badge.configure(text="PAUSED", bg=AMBER, fg="#1c1100")
            self.btn_play_pause.configure(text="▶ Play", bg=GREEN, fg="#042217")
        else:
            self.lbl_run_badge.configure(text="RUNNING", bg=GREEN, fg="#042217")
            self.btn_play_pause.configure(text="⏸ Pause", bg=AMBER, fg="#1c1100")

        if not r.get("supports_speed", True):
            for b in self.speed_btns.values():
                b.configure(state=tk.DISABLED)
        else:
            for b in self.speed_btns.values():
                b.configure(state=tk.NORMAL)
            self.state_speed = float(r.get("speed", 1.0))
            self._update_speed_buttons()

        self.btn_auto_cycle.configure(
            text="Auto-Cycle: ON" if self.state_auto_cycle else "Auto-Cycle: OFF",
            bg=GREEN if self.state_auto_cycle else SLATE,
            fg="#042217" if self.state_auto_cycle else FG,
        )
        self.btn_reform.configure(
            text="Reform: ON" if self.state_reform else "Reform: OFF",
            bg=GREEN if self.state_reform else SLATE,
            fg="#042217" if self.state_reform else FG,
        )
        self.btn_avoid.configure(
            text="Avoidance: ON" if self.state_avoidance else "Avoidance: OFF (Crash!)",
            bg=GREEN if self.state_avoidance else AMBER,
            fg="#042217" if self.state_avoidance else "#1c1100",
        )
        if m.get("failure_triggered"):
            self.btn_fail.configure(text="⚠ FAILURE ACTIVE", bg="#991b1b")
        else:
            self.btn_fail.configure(text="⚠ Drop Top/Rogue", bg=RED)

        self.telem_labels["drones"].configure(
            text=f"{m.get('total_drones', 0)} ({m.get('plane_count', 0)} + {m.get('failing_count', 0)})"
        )
        self.telem_labels["states"].configure(
            text=f"{m.get('evading_count', 0)} / {m.get('reforming_count', 0)} / {m.get('crashed_count', 0)}"
        )
        pcol = int(r.get("physics_contacts", 0))
        dcol = int(m.get("collision_count", 0))
        self.telem_labels["collisions"].configure(
            text=f"{pcol} / {dcol}",
            fg=GREEN if (pcol == 0 and dcol == 0) else RED,
        )
        bp = int(r.get("broken_props", 0))
        self.telem_labels["props"].configure(text=str(bp), fg=GREEN if bp == 0 else RED)
        msep = float(m.get("min_separation", 999.0))
        self.telem_labels["sep"].configure(text=f"{msep:.2f} m" if msep < 900 else "-")
        exec_p50 = r.get("exec_us_p50")
        perf_str = f"{exec_p50} µs / {m.get('total_steps', 0)}" if exec_p50 is not None else f"- / {m.get('total_steps', 0)}"
        self.telem_labels["perf"].configure(text=perf_str)

        self.root.after(180, self._refresh_ui)

    def on_close(self) -> None:
        self._closing = True
        self.root.destroy()


def main() -> None:
    p = argparse.ArgumentParser(description="Native Desktop Control Panel for WhiskDB Drone Swarm")
    p.add_argument("--url", default=f"http://127.0.0.1:{os.environ.get('CTRL_PORT', '8090')}")
    args = p.parse_args()

    for _ in range(40):
        try:
            http_json(f"{args.url.rstrip('/')}/api/state?drones=0", timeout=0.5)
            break
        except Exception:
            time.sleep(0.15)

    root = tk.Tk()
    SwarmControlPanel(root, args.url)
    root.mainloop()


if __name__ == "__main__":
    main()
