"""Zero-dependency pure-Python TCP client for WhiskDB (wire protocol v0.1.0)."""

from __future__ import annotations

from dataclasses import dataclass
from enum import IntEnum
import json
from pathlib import Path
import socket
import struct
from typing import Any


MAX_PAYLOAD_SIZE = 16 * 1024 * 1024


class Opcode(IntEnum):
    PING = 0x01
    SQL_QUERY = 0x02
    WHISK_PUBLISH = 0x03
    WHISK_CALL = 0x04
    WHISK_LIST = 0x05
    LOGS = 0x06
    SNAPSHOT = 0x07
    WHISK_DELETE = 0x08
    STATS = 0x09


class ErrorCode(IntEnum):
    OK = 0
    UNKNOWN = 1
    INTERNAL = 2
    INVALID_ARGUMENT = 3
    NOT_IMPLEMENTED = 4
    TIMEOUT = 5
    NOT_FOUND = 6
    KEY_NOT_FOUND = 7
    TABLE_DOES_NOT_EXIST = 8
    ALREADY_EXISTS = 9
    CORRUPTED_DATA = 10
    CHECKSUM_MISMATCH = 11
    IO_ERROR = 12
    OUT_OF_MEMORY = 13
    CONNECTION_CLOSED = 14
    CONNECTION_RESET = 15
    PAYLOAD_TOO_LARGE = 16
    PROTOCOL_ERROR = 17
    UNKNOWN_OPCODE = 18
    ACCESS_DENIED = 19
    WASM_ERROR = 20
    WASM_TRAP = 21
    WASM_FUEL_EXHAUSTED = 22
    WASM_MEMORY_OUT_OF_BOUNDS = 23


class WhiskError(RuntimeError):
    """Error raised when the WhiskDB server returns a non-zero status code or invalid frame."""

    def __init__(self, code: ErrorCode, message: str) -> None:
        self.code = code
        self.message = message
        super().__init__(f"{code.name} ({int(code)}): {message}")


@dataclass(slots=True)
class QueryResult:
    columns: list[str]
    rows: list[list[Any]]
    rows_affected: int
    last_insert_rowid: int
    exec_us: int
    is_mutation: bool


@dataclass(slots=True)
class ModuleSummary:
    name: str
    version: int
    sha256: str
    exported_funcs: list[str]
    updated_at: int


@dataclass(slots=True)
class PublishResult:
    module_name: str
    version: int
    sha256: str
    exported_funcs: list[str]
    exec_us: int


@dataclass(slots=True)
class CallResult:
    result_json: str
    fuel_used: int
    exec_us: int

    def json(self) -> Any:
        return json.loads(self.result_json) if self.result_json else None


@dataclass(slots=True)
class DeleteResult:
    module_name: str
    deleted: bool
    exec_us: int


class _Reader:
    """Cursor helper for decoding sequential binary fields."""

    __slots__ = ("_buf", "_off")

    def __init__(self, data: bytes) -> None:
        self._buf = memoryview(data)
        self._off = 0

    def remaining(self) -> int:
        return len(self._buf) - self._off

    def read_exact(self, n: int) -> bytes:
        if self.remaining() < n:
            raise WhiskError(ErrorCode.PROTOCOL_ERROR, f"Truncated payload: need {n} bytes, have {self.remaining()}")
        out = bytes(self._buf[self._off : self._off + n])
        self._off += n
        return out

    def unpack(self, fmt: str) -> tuple[Any, ...]:
        sz = struct.calcsize(fmt)
        return struct.unpack(fmt, self.read_exact(sz))

    def read_str_be(self) -> str:
        (n,) = self.unpack(">I")
        return self.read_exact(n).decode("utf-8")

    def read_str_le(self) -> str:
        (n,) = self.unpack("<I")
        return self.read_exact(n).decode("utf-8")


def _encode_str_be(s: str) -> bytes:
    raw = s.encode("utf-8")
    return struct.pack(">I", len(raw)) + raw


def _encode_value_le(val: Any) -> bytes:
    if val is None:
        return b"\x00"
    if isinstance(val, bool):
        return struct.pack("<Bq", 1, 1 if val else 0)
    if isinstance(val, int):
        return struct.pack("<Bq", 1, val)
    if isinstance(val, float):
        return struct.pack("<Bd", 2, val)
    if isinstance(val, str):
        raw = val.encode("utf-8")
        return struct.pack("<BI", 3, len(raw)) + raw
    if isinstance(val, (bytes, bytearray, memoryview)):
        raw = bytes(val)
        return struct.pack("<BI", 4, len(raw)) + raw
    raise TypeError(f"Unsupported WhiskDB SQL parameter type: {type(val).__name__}")


def _decode_value_le(r: _Reader) -> Any:
    (tag,) = r.unpack("<B")
    if tag == 0:
        return None
    if tag == 1:
        (v,) = r.unpack("<q")
        return v
    if tag == 2:
        (v,) = r.unpack("<d")
        return v
    if tag == 3:
        return r.read_str_le()
    if tag == 4:
        (n,) = r.unpack("<I")
        return r.read_exact(n)
    raise WhiskError(ErrorCode.PROTOCOL_ERROR, f"Unknown ValueType tag: {tag}")


class WhiskClient:
    """Synchronous TCP client for WhiskDB."""

    def __init__(self, host: str = "127.0.0.1", port: int = 8080, timeout: float = 10.0) -> None:
        self._host = host
        self._port = port
        self._timeout = timeout
        self._sock: socket.socket | None = None

    def connect(self) -> None:
        if self._sock is not None:
            return
        self._sock = socket.create_connection((self._host, self._port), timeout=self._timeout)
        self._sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def close(self) -> None:
        if self._sock is not None:
            try:
                self._sock.close()
            finally:
                self._sock = None

    def __enter__(self) -> WhiskClient:
        self.connect()
        return self

    def __exit__(self, *_: object) -> None:
        self.close()

    def _recv_exact(self, n: int) -> bytes:
        assert self._sock is not None
        chunks: list[bytes] = []
        remaining = n
        while remaining > 0:
            chunk = self._sock.recv(remaining)
            if not chunk:
                raise WhiskError(ErrorCode.CONNECTION_CLOSED, "Connection closed by WhiskDB server")
            chunks.append(chunk)
            remaining -= len(chunk)
        return b"".join(chunks)

    def _request(self, opcode: Opcode, payload: bytes = b"") -> tuple[int, bytes]:
        if self._sock is None:
            self.connect()
        assert self._sock is not None

        body = bytes([int(opcode)]) + payload
        if len(body) > MAX_PAYLOAD_SIZE:
            raise WhiskError(ErrorCode.PAYLOAD_TOO_LARGE, "Request frame exceeds 16 MiB limit")

        frame = struct.pack(">I", len(body)) + body
        self._sock.sendall(frame)

        hdr = self._recv_exact(4)
        (resp_len,) = struct.unpack(">I", hdr)
        if resp_len > MAX_PAYLOAD_SIZE or resp_len < 10:
            raise WhiskError(ErrorCode.PROTOCOL_ERROR, f"Invalid response frame length: {resp_len}")

        resp_body = self._recv_exact(resp_len)
        status_raw, exec_us = struct.unpack(">HQ", resp_body[:10])
        resp_payload = resp_body[10:]

        if status_raw != 0:
            try:
                code = ErrorCode(status_raw)
            except ValueError:
                code = ErrorCode.UNKNOWN
            raise WhiskError(code, resp_payload.decode("utf-8", errors="replace"))

        return exec_us, resp_payload

    def ping(self) -> int:
        exec_us, payload = self._request(Opcode.PING)
        if payload != b"PONG":
            raise WhiskError(ErrorCode.PROTOCOL_ERROR, f"Unexpected PING payload: {payload!r}")
        return exec_us

    def query(self, sql: str, params: list[Any] | tuple[Any, ...] = ()) -> QueryResult:
        sql_bytes = sql.encode("utf-8")
        parts = [struct.pack("<I", len(sql_bytes)), sql_bytes, struct.pack("<I", len(params))]
        for p in params:
            parts.append(_encode_value_le(p))

        _, payload = self._request(Opcode.SQL_QUERY, b"".join(parts))
        r = _Reader(payload)

        (ncols,) = r.unpack("<I")
        columns = [r.read_str_le() for _ in range(ncols)]
        (nrows,) = r.unpack("<I")
        rows = [[_decode_value_le(r) for _ in range(ncols)] for _ in range(nrows)]
        rows_affected, last_insert_rowid, exec_us, is_mut = r.unpack("<QqQB")

        if r.remaining() != 0:
            raise WhiskError(ErrorCode.PROTOCOL_ERROR, "Trailing bytes in QueryResult payload")

        return QueryResult(
            columns=columns,
            rows=rows,
            rows_affected=rows_affected,
            last_insert_rowid=last_insert_rowid,
            exec_us=exec_us,
            is_mutation=is_mut != 0,
        )

    def publish(self, module_name: str, wasm_bytes: bytes | Path) -> PublishResult:
        raw_wasm = Path(wasm_bytes).read_bytes() if isinstance(wasm_bytes, Path) else bytes(wasm_bytes)
        req = _encode_str_be(module_name) + struct.pack(">I", len(raw_wasm)) + raw_wasm
        exec_us, payload = self._request(Opcode.WHISK_PUBLISH, req)

        r = _Reader(payload)
        name = r.read_str_be()
        (version,) = r.unpack(">q")
        sha256 = r.read_str_be()
        (fn_count,) = r.unpack(">I")
        funcs = [r.read_str_be() for _ in range(fn_count)]
        if r.remaining() != 0:
            raise WhiskError(ErrorCode.PROTOCOL_ERROR, "Trailing bytes in WhiskPublishResponse")

        return PublishResult(
            module_name=name,
            version=version,
            sha256=sha256,
            exported_funcs=funcs,
            exec_us=exec_us,
        )

    def call(self, module_name: str, func_name: str, args: dict[str, Any] | str = "{}") -> CallResult:
        args_json = args if isinstance(args, str) else json.dumps(args)
        req = _encode_str_be(module_name) + _encode_str_be(func_name) + _encode_str_be(args_json)
        exec_us, payload = self._request(Opcode.WHISK_CALL, req)

        r = _Reader(payload)
        result_json = r.read_str_be()
        (fuel_used,) = r.unpack(">Q")
        if r.remaining() != 0:
            raise WhiskError(ErrorCode.PROTOCOL_ERROR, "Trailing bytes in WhiskCallResponse")

        return CallResult(result_json=result_json, fuel_used=fuel_used, exec_us=exec_us)

    def list_modules(self) -> list[ModuleSummary]:
        _, payload = self._request(Opcode.WHISK_LIST)
        r = _Reader(payload)
        (count,) = r.unpack(">I")
        modules: list[ModuleSummary] = []
        for _ in range(count):
            name = r.read_str_be()
            (version,) = r.unpack(">q")
            sha256 = r.read_str_be()
            (fn_count,) = r.unpack(">I")
            funcs = [r.read_str_be() for _ in range(fn_count)]
            (updated_at,) = r.unpack(">q")
            modules.append(ModuleSummary(name=name, version=version, sha256=sha256, exported_funcs=funcs, updated_at=updated_at))
        if r.remaining() != 0:
            raise WhiskError(ErrorCode.PROTOCOL_ERROR, "Trailing bytes in WhiskListResponse")
        return modules

    def delete_module(self, module_name: str) -> DeleteResult:
        exec_us, payload = self._request(Opcode.WHISK_DELETE, _encode_str_be(module_name))
        r = _Reader(payload)
        name = r.read_str_be()
        (deleted,) = r.unpack(">B")
        if r.remaining() != 0:
            raise WhiskError(ErrorCode.PROTOCOL_ERROR, "Trailing bytes in WhiskDeleteResponse")
        return DeleteResult(module_name=name, deleted=deleted != 0, exec_us=exec_us)

    def logs(self, limit: int = 200) -> list[str]:
        clamped = max(1, min(2000, limit))
        _, payload = self._request(Opcode.LOGS, struct.pack(">I", clamped))
        text = payload.decode("utf-8", errors="replace")
        return [line for line in text.splitlines() if line]

    def snapshot(self) -> str:
        _, payload = self._request(Opcode.SNAPSHOT)
        return payload.decode("utf-8")

    def stats(self) -> dict[str, Any]:
        _, payload = self._request(Opcode.STATS)
        return json.loads(payload.decode("utf-8"))
