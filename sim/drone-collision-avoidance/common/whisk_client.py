"""WhiskDB v2 Binary TCP Protocol Client & Per-Drone Async Client Pool.

Implements the exact WhiskDB v2 wire specification (docs/wire-protocol-v2.md):
  - Raw Binary TCP framing: [u32 BE body_len][body]
  - Request:  [u32 BE req_id][u8 opcode][WBIN payload]
  - Reply:    [u32 BE req_id][u16 BE status][u32 BE exec_us][u8 flags][WBIN payload]
  - Push:     [u32 BE 0][u8 event_type][u64 LE lsn][u32 LE table_id][u8 flags][payload]

Strict drone separation:
  Each drone runs as an independent TCP client (`AsyncDroneClient`) with its own
  dedicated socket / WhiskDB session. It ONLY transmits its raw live 3D pose
  (x, y, z, qw, qx, qy, qz, sim_t) and receives the 4 rotor thrust commands
  (m0, m1, m2, m3) computed 100% inside WhiskDB's co-located WASM engine.
"""

from __future__ import annotations

import asyncio
import dataclasses
import socket
import struct
import time
from typing import Any, List, Optional, Tuple

# Wire opcodes (docs/wire-protocol-v2.md)
OP_PING = 0x01
OP_STATS = 0x02
OP_LIST_SCHEMA = 0x03
OP_TABLE_SCAN = 0x10
OP_WHISK_PUBLISH = 0x20
OP_WHISK_CALL = 0x21
OP_WHISK_LIST = 0x22
OP_WHISK_LOGS = 0x25
OP_SUBSCRIBE = 0x30
OP_UNSUBSCRIBE = 0x31

# Struct formats matching #pragma pack(push, 1) in drone_control_whisk.cpp
MOTOR_CMD_STRUCT = struct.Struct("<ffffIfff")   # 32 bytes
assert MOTOR_CMD_STRUCT.size == 32

DRONE_ROW_STRUCT = struct.Struct("<QIIIfffffffffffffffffffffffffQ")  # 128 bytes (u64 + 3*u32 + 25*f32 + u64)
assert DRONE_ROW_STRUCT.size == 128

SIM_METRICS_STRUCT = struct.Struct("<IIIIIIIIIIQQQf")  # 68 bytes
assert SIM_METRICS_STRUCT.size == 68

SIM_CONFIG_STRUCT = struct.Struct("<QIIIIIIIIffffffIIIIfffQQQf")  # 120 bytes
assert SIM_CONFIG_STRUCT.size == 120

REPORT_POSE_ARGS_STRUCT = struct.Struct("<Qffffffff")       # 40 bytes
REPORT_POS_ARGS_STRUCT = struct.Struct("<Qffff")            # 24 bytes
CONFIGURE_SWARM_ARGS_STRUCT = struct.Struct("<IIIfffI")     # 28 bytes
CONFIGURE_CROSSING_ARGS_STRUCT = struct.Struct("<IffIII")   # 24 bytes

STATUS_NAMES = {
    0: "HOVERING",
    1: "EVADING",
    2: "REFORMING",
    3: "FAILING",
    4: "CRASHED",
}

SCENARIO_NAMES = {
    0: "falling_plane",
    1: "sky_crossings",
}

WAVE_NAMES = {
    0: "Antipodal Vortex Swap",
    1: "4-Squadron Highway Crossfire",
    2: "3D Double-Helix Inversion",
    3: "Return Implosion Swap",
}


class WhiskError(RuntimeError):
    def __init__(self, status: int, message: str) -> None:
        super().__init__(f"WhiskDB error status={status}: {message}")
        self.status = status
        self.message = message


def encode_wbin_str(s: str) -> bytes:
    raw = s.encode("utf-8")
    return struct.pack("<I", len(raw)) + raw


def encode_wbin_bytes(b: bytes) -> bytes:
    return struct.pack("<I", len(b)) + b


def decode_wbin_str(buf: bytes, offset: int = 0) -> Tuple[str, int]:
    if offset + 4 > len(buf):
        return "", offset
    (n,) = struct.unpack_from("<I", buf, offset)
    offset += 4
    s = buf[offset : offset + n].decode("utf-8", errors="replace")
    return s, offset + n


@dataclasses.dataclass(slots=True)
class MotorCommand:
    m0: float
    m1: float
    m2: float
    m3: float
    status: int
    nearest_dist: float
    cmd_x: float
    cmd_y: float
    exec_us: int = 0
    rtt_us: float = 0.0


@dataclasses.dataclass(slots=True)
class DroneRow:
    id: int
    role: int
    group_id: int
    status: int
    home_x: float
    home_y: float
    home_z: float
    x: float
    y: float
    z: float
    qw: float
    qx: float
    qy: float
    qz: float
    vx: float
    vy: float
    vz: float
    wx: float
    wy: float
    wz: float
    cmd_x: float
    cmd_y: float
    cmd_z: float
    m0: float
    m1: float
    m2: float
    m3: float
    last_sim_t: float
    nearest_dist: float
    update_count: int

    def to_dict(self) -> dict[str, Any]:
        return {
            "id": self.id,
            "role": self.role,
            "group_id": self.group_id,
            "status": self.status,
            "home": [round(self.home_x, 3), round(self.home_y, 3), round(self.home_z, 3)],
            "pos": [round(self.x, 4), round(self.y, 4), round(self.z, 4)],
            "quat": [round(self.qw, 4), round(self.qx, 4), round(self.qy, 4), round(self.qz, 4)],
            "vel": [round(self.vx, 3), round(self.vy, 3), round(self.vz, 3)],
            "cmd": [round(self.cmd_x, 3), round(self.cmd_y, 3), round(self.cmd_z, 3)],
            "motors": [round(self.m0, 3), round(self.m1, 3), round(self.m2, 3), round(self.m3, 3)],
            "nearest_dist": round(self.nearest_dist, 3),
        }


@dataclasses.dataclass(slots=True)
class SimMetrics:
    total_drones: int
    plane_count: int
    failing_count: int
    evading_count: int
    reforming_count: int
    crashed_count: int
    reform_enabled: int
    failure_triggered: int
    scenario_mode: int
    wave_index: int
    total_steps: int
    collision_count: int
    evasion_events: int
    min_separation: float


@dataclasses.dataclass(slots=True)
class SimConfigRow:
    id: int
    scenario_mode: int
    plane_rows: int
    plane_cols: int
    failing_count: int
    swarm_count: int
    swarm_layers: int
    wave_index: int
    auto_cycle: int
    plane_spacing: float
    plane_altitude: float
    failing_altitude: float
    arena_radius: float
    cruise_speed: float
    wave_start_t: float
    reform_enabled: int
    failure_triggered: int
    avoidance_enabled: int
    vehicle_profile: int
    failure_trigger_t: float
    avoidance_radius: float
    threat_radius: float
    total_steps: int
    collision_count: int
    evasion_events: int
    min_separation: float

    def to_dict(self) -> dict[str, Any]:
        return {
            "scenario": SCENARIO_NAMES.get(self.scenario_mode, "falling_plane"),
            "scenario_mode": self.scenario_mode,
            "rows": self.plane_rows,
            "cols": self.plane_cols,
            "failing": self.failing_count,
            "swarm_count": self.swarm_count,
            "layers": self.swarm_layers,
            "wave_index": self.wave_index,
            "wave_name": WAVE_NAMES.get(self.wave_index % 4, "Wave"),
            "auto_cycle": bool(self.auto_cycle),
            "spacing": round(self.plane_spacing, 3),
            "plane_alt": round(self.plane_altitude, 3),
            "failing_alt": round(self.failing_altitude, 3),
            "arena_radius": round(self.arena_radius, 3),
            "cruise_speed": round(self.cruise_speed, 3),
            "reform": bool(self.reform_enabled),
            "failure_triggered": bool(self.failure_triggered),
            "avoidance": bool(self.avoidance_enabled),
            "vehicle_profile": self.vehicle_profile,
            "avoidance_radius": round(self.avoidance_radius, 3),
            "threat_radius": round(self.threat_radius, 3),
        }


def decode_drone_rows(buf: bytes) -> List[DroneRow]:
    if len(buf) < 4:
        return []
    (count,) = struct.unpack_from("<I", buf, 0)
    off = 4
    rows: List[DroneRow] = []
    step = DRONE_ROW_STRUCT.size
    for _ in range(count):
        if off + step > len(buf):
            break
        rows.append(DroneRow(*DRONE_ROW_STRUCT.unpack_from(buf, off)))
        off += step
    return rows


class WhiskTcpClient:
    """Synchronous WhiskDB v2 binary TCP client for setup, admin, and metrics."""

    def __init__(self, host: str = "127.0.0.1", port: int = 8080, timeout: float = 10.0) -> None:
        self.host = host
        self.port = port
        self.timeout = timeout
        self._sock: Optional[socket.socket] = None
        self._req_id = 0
        self.last_exec_us = 0

    def connect(self) -> None:
        s = socket.create_connection((self.host, self.port), timeout=self.timeout)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        s.settimeout(self.timeout)
        self._sock = s

    def close(self) -> None:
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None

    def __enter__(self) -> "WhiskTcpClient":
        self.connect()
        return self

    def __exit__(self, *_: Any) -> None:
        self.close()

    def _recv_exact(self, n: int) -> bytes:
        assert self._sock is not None
        chunks = bytearray()
        while len(chunks) < n:
            part = self._sock.recv(n - len(chunks))
            if not part:
                raise ConnectionError("WhiskDB closed connection")
            chunks.extend(part)
        return bytes(chunks)

    def request(self, opcode: int, payload: bytes = b"") -> Tuple[bytes, int]:
        assert self._sock is not None
        self._req_id += 1
        req_id = self._req_id
        body = struct.pack(">IB", req_id, opcode) + payload
        self._sock.sendall(struct.pack(">I", len(body)) + body)

        while True:
            (resp_len,) = struct.unpack(">I", self._recv_exact(4))
            resp_body = self._recv_exact(resp_len)
            (r_id,) = struct.unpack_from(">I", resp_body, 0)
            if r_id == 0:
                continue
            r_id, status, exec_us, _flags = struct.unpack_from(">IHIB", resp_body, 0)
            data = resp_body[11:]
            self.last_exec_us = exec_us
            if status != 0:
                msg, _ = decode_wbin_str(data, 0)
                raise WhiskError(status, msg)
            return data, exec_us

    def ping(self) -> bool:
        data, _ = self.request(OP_PING)
        return data == b"PONG"

    def stats(self) -> dict[str, int]:
        data, _ = self.request(OP_STATS)
        vals = struct.unpack_from("<QQIIIBQQQQQQ", data, 0)
        return {
            "current_lsn": vals[0],
            "durable_lsn": vals[1],
            "tables": vals[2],
            "modules": vals[3],
            "active_subs": vals[4],
            "durability": vals[5],
            "wal_records_since_checkpoint": vals[6],
            "allocated_pages": vals[7],
            "page_bytes": vals[8],
            "blob_bytes": vals[9],
            "wasm_memory_bytes": vals[10],
            "wasm_code_bytes": vals[11],
        }

    def list_tables(self) -> dict[str, int]:
        data, _ = self.request(OP_LIST_SCHEMA)
        (count,) = struct.unpack_from("<I", data, 0)
        off = 4
        out: dict[str, int] = {}
        for _ in range(count):
            (tid,) = struct.unpack_from("<I", data, off)
            off += 4
            tname, off = decode_wbin_str(data, off)
            (ncols,) = struct.unpack_from("<H", data, off)
            off += 2
            for _ in range(ncols):
                _, off = decode_wbin_str(data, off)
                off += 2
            (nidx,) = struct.unpack_from("<H", data, off)
            off += 2
            for _ in range(nidx):
                off += 4
                _, off = decode_wbin_str(data, off)
                off += 3
            out[tname] = tid
        return out

    def publish_module(self, name: str, wasm_bytes: bytes) -> Tuple[int, str]:
        payload = encode_wbin_str(name) + encode_wbin_bytes(wasm_bytes)
        data, _ = self.request(OP_WHISK_PUBLISH, payload)
        _, off = decode_wbin_str(data, 0)
        (version,) = struct.unpack_from("<q", data, off)
        off += 8
        sha, _ = decode_wbin_str(data, off)
        return version, sha

    def call_whisk(self, module: str, func: str, args: bytes = b"") -> Tuple[bytes, int]:
        payload = encode_wbin_str(module) + encode_wbin_str(func) + encode_wbin_bytes(args)
        return self.request(OP_WHISK_CALL, payload)

    def configure_swarm(
        self,
        plane_rows: int = 3,
        plane_cols: int = 3,
        failing_count: int = 1,
        plane_spacing: float = 1.45,
        plane_altitude: float = 4.0,
        failing_altitude: float = 10.0,
        reform_enabled: bool = True,
        module: str = "drone_sim",
    ) -> Tuple[int, int]:
        args = CONFIGURE_SWARM_ARGS_STRUCT.pack(
            plane_rows,
            plane_cols,
            failing_count,
            plane_spacing,
            plane_altitude,
            failing_altitude,
            1 if reform_enabled else 0,
        )
        res, exec_us = self.call_whisk(module, "configure_swarm", args)
        (total,) = struct.unpack("<I", res)
        return total, exec_us

    def configure_crossing(
        self,
        swarm_count: int = 64,
        arena_radius: float = 10.0,
        cruise_speed: float = 3.4,
        layers: int = 2,
        failing_count: int = 0,
        auto_cycle: bool = True,
        module: str = "drone_sim",
    ) -> Tuple[int, int]:
        args = CONFIGURE_CROSSING_ARGS_STRUCT.pack(
            swarm_count,
            arena_radius,
            cruise_speed,
            layers,
            failing_count,
            1 if auto_cycle else 0,
        )
        res, exec_us = self.call_whisk(module, "configure_crossing", args)
        (total,) = struct.unpack("<I", res)
        return total, exec_us

    def next_wave(self, module: str = "drone_sim") -> int:
        res, _ = self.call_whisk(module, "next_wave", b"")
        (wave,) = struct.unpack("<I", res)
        return wave

    def set_cruise_speed(self, speed: float, module: str = "drone_sim") -> float:
        res, _ = self.call_whisk(module, "set_cruise_speed", struct.pack("<f", speed))
        (val,) = struct.unpack("<f", res)
        return val

    def set_auto_cycle(self, enable: bool, module: str = "drone_sim") -> int:
        res, _ = self.call_whisk(module, "set_auto_cycle", struct.pack("<I", 1 if enable else 0))
        (val,) = struct.unpack("<I", res)
        return val

    def trigger_failure(self, enable: bool = True, module: str = "drone_sim") -> int:
        res, _ = self.call_whisk(module, "trigger_failure", struct.pack("<I", 1 if enable else 0))
        (val,) = struct.unpack("<I", res)
        return val

    def set_reform(self, enable: bool, module: str = "drone_sim") -> int:
        res, _ = self.call_whisk(module, "set_reform", struct.pack("<I", 1 if enable else 0))
        (val,) = struct.unpack("<I", res)
        return val

    def set_avoidance(self, enable: bool, module: str = "drone_sim") -> int:
        res, _ = self.call_whisk(module, "set_avoidance", struct.pack("<I", 1 if enable else 0))
        (val,) = struct.unpack("<I", res)
        return val

    def set_vehicle_profile(self, profile: int, module: str = "drone_sim") -> int:
        res, _ = self.call_whisk(module, "set_vehicle_profile", struct.pack("<I", profile))
        (val,) = struct.unpack("<I", res)
        return val

    def tune_params(
        self,
        threat_radius: float,
        avoidance_radius: float,
        plane_altitude: float,
        module: str = "drone_sim",
    ) -> int:
        args = struct.pack("<fff", threat_radius, avoidance_radius, plane_altitude)
        res, _ = self.call_whisk(module, "tune_params", args)
        (val,) = struct.unpack("<I", res)
        return val

    def tune_formation(
        self,
        threat_radius: float,
        avoidance_radius: float,
        plane_altitude: float,
        failing_altitude: float,
        plane_spacing: float,
        module: str = "drone_sim",
    ) -> int:
        args = struct.pack("<fffff", threat_radius, avoidance_radius, plane_altitude, failing_altitude, plane_spacing)
        res, _ = self.call_whisk(module, "tune_formation", args)
        (val,) = struct.unpack("<I", res)
        return val

    def reset_scenario(self, module: str = "drone_sim") -> int:
        res, _ = self.call_whisk(module, "reset_scenario", b"")
        (val,) = struct.unpack("<I", res)
        return val

    def fail_drone(self, drone_id: int, enable: bool = True, module: str = "drone_sim") -> int:
        args = struct.pack("<QI", drone_id, 1 if enable else 0)
        res, _ = self.call_whisk(module, "fail_drone", args)
        (val,) = struct.unpack("<I", res)
        return val

    def get_config(self, module: str = "drone_sim") -> SimConfigRow:
        res, _ = self.call_whisk(module, "get_config", b"")
        return SimConfigRow(*SIM_CONFIG_STRUCT.unpack_from(res, 0))

    def get_metrics(self, module: str = "drone_sim") -> SimMetrics:
        res, _ = self.call_whisk(module, "get_metrics", b"")
        return SimMetrics(*SIM_METRICS_STRUCT.unpack_from(res, 0))

    def scan_drones(self, table_id: int) -> List[DroneRow]:
        data, _ = self.request(OP_TABLE_SCAN, struct.pack("<I", table_id))
        return decode_drone_rows(data)


class AsyncDroneClient:
    """Dedicated per-drone TCP client speaking directly to WhiskDB."""

    def __init__(self, drone_id: int, host: str, port: int, module: str = "drone_sim") -> None:
        self.drone_id = drone_id
        self.host = host
        self.port = port
        self.module = module
        self._reader: Optional[asyncio.StreamReader] = None
        self._writer: Optional[asyncio.StreamWriter] = None
        self._req_id = 0
        self._pose_call_prefix = (
            encode_wbin_str(module)
            + encode_wbin_str("report_pose")
            + struct.pack("<I", REPORT_POSE_ARGS_STRUCT.size)
        )
        self._pos_call_prefix = (
            encode_wbin_str(module)
            + encode_wbin_str("report_position")
            + struct.pack("<I", REPORT_POS_ARGS_STRUCT.size)
        )

    async def connect(self) -> None:
        reader, writer = await asyncio.open_connection(self.host, self.port)
        sock = writer.get_extra_info("socket")
        if sock is not None:
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self._reader = reader
        self._writer = writer

    async def close(self) -> None:
        if self._writer is not None:
            self._writer.close()
            try:
                await self._writer.wait_closed()
            except Exception:
                pass
            self._writer = None
            self._reader = None

    async def report_pose(
        self,
        x: float,
        y: float,
        z: float,
        qw: float,
        qx: float,
        qy: float,
        qz: float,
        sim_t: float,
    ) -> MotorCommand:
        assert self._reader is not None and self._writer is not None
        self._req_id += 1
        req_id = self._req_id
        args = REPORT_POSE_ARGS_STRUCT.pack(self.drone_id, x, y, z, qw, qx, qy, qz, sim_t)
        body = struct.pack(">IB", req_id, OP_WHISK_CALL) + self._pose_call_prefix + args
        frame = struct.pack(">I", len(body)) + body

        t0 = time.perf_counter()
        self._writer.write(frame)
        await self._writer.drain()

        while True:
            hdr = await self._reader.readexactly(4)
            (resp_len,) = struct.unpack(">I", hdr)
            resp_body = await self._reader.readexactly(resp_len)
            (r_id,) = struct.unpack_from(">I", resp_body, 0)
            if r_id == 0:
                continue
            r_id, status, exec_us, _flags = struct.unpack_from(">IHIB", resp_body, 0)
            rtt_us = (time.perf_counter() - t0) * 1e6
            data = resp_body[11:]
            if status != 0:
                msg, _ = decode_wbin_str(data, 0)
                raise WhiskError(status, msg)
            vals = MOTOR_CMD_STRUCT.unpack_from(data, 0)
            return MotorCommand(*vals, exec_us=exec_us, rtt_us=rtt_us)


class SwarmClientPool:
    """Manages N completely independent per-drone TCP clients to WhiskDB."""

    def __init__(self, drone_ids: List[int], host: str = "127.0.0.1", port: int = 8080, module: str = "drone_sim") -> None:
        self.clients: dict[int, AsyncDroneClient] = {
            did: AsyncDroneClient(did, host, port, module) for did in drone_ids
        }
        self._loop = asyncio.new_event_loop()

    def connect_all(self) -> None:
        async def _go() -> None:
            items = list(self.clients.values())
            for i in range(0, len(items), 64):
                await asyncio.gather(*(c.connect() for c in items[i : i + 64]))

        self._loop.run_until_complete(_go())

    def close_all(self) -> None:
        async def _go() -> None:
            await asyncio.gather(*(c.close() for c in self.clients.values()), return_exceptions=True)

        self._loop.run_until_complete(_go())
        self._loop.close()

    def step_all_drones(
        self,
        poses: dict[int, Tuple[float, float, float, float, float, float, float]],
        sim_t: float,
    ) -> dict[int, MotorCommand]:
        """Fire all N independent per-drone TCP RPCs concurrently to WhiskDB."""

        async def _go() -> dict[int, MotorCommand]:
            ids = list(poses.keys())
            coros = []
            for did in ids:
                x, y, z, qw, qx, qy, qz = poses[did]
                coros.append(self.clients[did].report_pose(x, y, z, qw, qx, qy, qz, sim_t))
            results = await asyncio.gather(*coros)
            return dict(zip(ids, results))

        return self._loop.run_until_complete(_go())
