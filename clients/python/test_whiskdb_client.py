"""End-to-end integration test for the Python WhiskDB client against a live whiskdb process."""

from __future__ import annotations

import argparse
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from whiskdb_client import ErrorCode, WhiskClient, WhiskError  # noqa: E402


def find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def locate_wasm_clang() -> str:
    home_clang = Path.home() / ".whisk-tools" / "bin" / "clang++"
    if home_clang.exists():
        return str(home_clang)
    found = shutil.which("clang++")
    if found is None:
        raise RuntimeError("Could not locate clang++ for compiling test WASM module")
    return found


def compile_test_module(repo_root: Path, out_wasm: Path) -> bytes:
    src_path = repo_root / "examples" / "counter_whisk.cpp"
    sdk_dir = repo_root / "include" / "sdk"
    clang = locate_wasm_clang()
    subprocess.run(
        [
            clang,
            "--target=wasm32",
            "-std=c++23",
            "-O3",
            "-nostdlib",
            "-fno-exceptions",
            "-fno-rtti",
            "-Wl,--no-entry",
            "-Wl,--export-dynamic",
            f"-I{sdk_dir}",
            str(src_path),
            "-o",
            str(out_wasm),
        ],
        check=True,
    )
    return out_wasm.read_bytes()


def run_suite(whiskdb_bin: Path, repo_root: Path) -> None:
    port = find_free_port()
    with tempfile.TemporaryDirectory(prefix="whiskdb_py_e2e_") as tmp_dir:
        tmp_path = Path(tmp_dir)
        data_dir = tmp_path / "data"
        wasm_bytes = compile_test_module(repo_root, tmp_path / "counter.wasm")

        proc = subprocess.Popen(
            [
                str(whiskdb_bin),
                "--durability",
                "memory_only",
                "--data-dir",
                str(data_dir),
                "--host",
                "127.0.0.1",
                "--port",
                str(port),
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            deadline = time.monotonic() + 10.0
            last_err: Exception | None = None
            while time.monotonic() < deadline:
                if proc.poll() is not None:
                    out, err = proc.communicate(timeout=2)
                    raise RuntimeError(f"whiskdb exited prematurely ({proc.returncode}): {out}\n{err}")
                try:
                    with WhiskClient("127.0.0.1", port, timeout=5.0) as client:
                        client.ping()
                        break
                except Exception as exc:
                    last_err = exc
                    time.sleep(0.05)
            else:
                raise RuntimeError(f"Timed out waiting for whiskdb on port {port}: {last_err}")

            with WhiskClient("127.0.0.1", port, timeout=10.0) as client:
                # 1. Ping
                assert client.ping() >= 0

                # 2. All 5 SQL Value types + parameterized round-trip
                client.query(
                    "CREATE TABLE py_items (id INTEGER PRIMARY KEY, count INTEGER, "
                    "price REAL, label TEXT, raw BLOB, note TEXT);"
                )
                ins = client.query(
                    "INSERT INTO py_items (id, count, price, label, raw, note) VALUES (?1, ?2, ?3, ?4, ?5, ?6);",
                    [1, 42, 19.75, "alpha", b"\x00\xab\xff", None],
                )
                assert ins.is_mutation
                assert ins.rows_affected == 1
                assert ins.last_insert_rowid == 1

                sel = client.query(
                    "SELECT id, count, price, label, raw, note FROM py_items WHERE id = ?1;",
                    [1],
                )
                assert sel.columns == ["id", "count", "price", "label", "raw", "note"]
                assert len(sel.rows) == 1
                row = sel.rows[0]
                assert row[0] == 1 and isinstance(row[0], int)
                assert row[1] == 42
                assert abs(row[2] - 19.75) < 1e-9
                assert row[3] == "alpha"
                assert row[4] == b"\x00\xab\xff"
                assert row[5] is None

                # 3. Publish / List / Call / Delete Whisk module
                pub = client.publish("py_counter", wasm_bytes)
                assert pub.module_name == "py_counter"
                assert pub.version >= 1
                assert "increment" in pub.exported_funcs

                mods = client.list_modules()
                assert any(m.name == "py_counter" for m in mods)

                call_res = client.call("py_counter", "increment", {"name": "py_hits", "delta": 3})
                assert call_res.json()["val"] == 3

                del_res = client.delete_module("py_counter")
                assert del_res.module_name == "py_counter"
                assert del_res.deleted is True
                assert not any(m.name == "py_counter" for m in client.list_modules())

                # 4. Sandbox & Error handling
                for bad_sql in ("ATTACH DATABASE '/tmp/pwn.db' AS pwn;", "PRAGMA journal_mode = WAL;"):
                    try:
                        client.query(bad_sql)
                        raise AssertionError(f"Expected WhiskError for {bad_sql}")
                    except WhiskError as err:
                        assert err.code in (ErrorCode.ACCESS_DENIED, ErrorCode.INVALID_ARGUMENT)

                # 5. Logs & Stats
                logs = client.logs(limit=50)
                assert isinstance(logs, list)

                stats = client.stats()
                assert stats["version"] == "0.1.0"
                assert stats["durability"] == "memory_only"
                assert "sql_cache" in stats
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)


def main() -> int:
    parser = argparse.ArgumentParser(description="WhiskDB Python E2E client test")
    parser.add_argument("--whiskdb-bin", default="./build/release/whiskdb", help="Path to whiskdb executable")
    args = parser.parse_args()

    repo_root = Path(__file__).resolve().parents[2]
    whiskdb_bin = Path(args.whiskdb_bin)
    if not whiskdb_bin.is_absolute():
        whiskdb_bin = repo_root / whiskdb_bin
    if not whiskdb_bin.exists():
        raise FileNotFoundError(f"whiskdb binary not found at {whiskdb_bin}")

    run_suite(whiskdb_bin, repo_root)
    print("test_whiskdb_client.py: ALL PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
