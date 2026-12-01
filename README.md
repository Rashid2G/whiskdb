# WhiskDB (`v0.1.0`)

> In-memory relational database with co-located WebAssembly execution and configurable WAL persistence.

WhiskDB is an in-memory relational database and WebAssembly application host written in **C++23** for Linux `x86_64`. It pairs an in-memory SQLite3 engine with sandboxed server-side WebAssembly functions (**Whisks**, powered by `libwasmtime`) in the same memory space.

---

## Key Features

- **In-Memory SQL Engine**: Embedded SQLite3 C-amalgamation core with prepared statement caching, SQLite authorizer & defensive sandbox lockdown, and step-budget runaway query protection.
- **Sandboxed WASM Functions (Whisks)**: Pre-compiled `libwasmtime` modules with pooling memory allocation, fuel metering, Guest SDK v2 (`NowMs`, `LastInsertRowId`, `LastError`, `QueryCursor`), and automatic per-call `SAVEPOINT` rollback on error or trap.
- **Binary TCP Protocol & External Clients**: Decoupled worker-pool **Asio** TCP server, `whisk` CLI/REPL (`publish`, `call`, `list`, `delete`, `stats`, `logs`, `snapshot`, `.tables`), plus zero-dependency Python & TypeScript clients in [`clients/`](clients/).
- **Configurable Durability**: Four modes (`strict`, `group_commit`, `relaxed`, `memory_only`) backed by CRC32-verified Write-Ahead Logging (`whiskdb.wal`) and binary snapshots (`snapshot.whisk`).

---

## Quickstart

### 1. Setup & Build

```bash
./scripts/setup-dev.sh            # Install toolchain (Clang, Ninja, Wasmtime) on Ubuntu 24.04+ / Debian 13
./scripts/macro.sh build-release  # Build whiskdb, whisk, and whisk_bench (or: cmake --workflow --preset build-release)
```

### 2. Run the End-to-End Demo

```bash
bash scripts/demo.sh              # Non-interactive walkthrough (pass --interactive to pause between steps)
```

### 3. Run Server & CLI Manually

```bash
# Start the server (configured via config.toml or CLI flags)
./build/release/whiskdb --host 127.0.0.1 --port 8080 --data-dir ./data --durability group_commit

# Query and manage modules with the whisk CLI
./build/release/whisk ping
./build/release/whisk sql "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT);"

# Scaffold, build, and test a local Whisk module
./build/release/whisk init my_service
./build/release/whisk build my_service
./build/release/whisk test my_service
```

See [`examples/`](examples/) for complete Whisk modules (`counter_whisk.cpp`, `inventory_whisk.cpp`, `ledger_whisk.cpp`).

---

## Measured Benchmarks

Measured on Linux `x86_64` using Release builds (`./build/release/whisk_bench`):

### Co-Location Advantage (`--colocation --iterations 200 --markdown`)
| Mode | Benchmark | Clients | Iterations | Ops/sec | p50 (us) | p95 (us) | p99 (us) | Notes |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| memory_only | colocation_sql | 1 | 200 | 2456.4 | 395.6 | 465.8 | 573.2 | 4x TCP SQL, rtt=0us |
| memory_only | colocation_whisk | 1 | 200 | 3097.9 | 283.1 | 426.9 | 595.4 | 1.26x faster (rtt=0us) |
| memory_only | colocation_whisk (500us RTT) | 1 | 100 | 1074.0 | 911.4 | 1023.3 | 1093.6 | 3.01x faster vs TCP SQL (`356.9 ops/s`) |
| group_commit | colocation_whisk (8 clients) | 8 | 200 | 677.5 | 11783.1 | 12021.1 | 12100.4 | 2.95x faster vs TCP SQL (`229.6 ops/s`) |

### Hot-Path & In-Memory Throughput (`--hotpath` & `--quick --mode memory_only`)
| Workload | Ops | Ops/sec | p50 (us) | p95 (us) | p99 (us) | Notes |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| `hotpath_inproc` | 200 | 7151.2 | 135.9 | 148.6 | 161.3 | `sql_cache_hit=100.00% (cached=5)` |
| `insert_seq` | 2000 | 173370.3 | 5.3 | 5.4 | 10.1 | |
| `insert_concur` | 2000 | 108930.2 | 9.4 | 46.2 | 672.5 | 4 threads |
| `point_read` | 2000 | 466855.8 | 2.0 | 2.0 | 2.1 | |
| `update_point` | 2000 | 173329.5 | 5.5 | 6.8 | 11.7 | |
| `range_scan` | 500 | 106910.3 | 9.0 | 9.2 | 9.6 | window=50 |

---

## Documentation

Documentation lives in [`docs/`](docs/) and can be served locally with MkDocs:

- [User Guide](docs/user-guide.md) — Server configuration, durability modes, `whisk` CLI, REPL, Guest SDK v2, and Python/TypeScript clients.
- [Wire Protocol](docs/wire-protocol.md) — Binary TCP framing, opcodes (`0x01`–`0x09`), endianness rules, and error codes.
- [Development](docs/development.md) — Architecture, building from source, testing, and repository layout.
- [Developer Guide](docs/developer-guide.md) — C++23 coding standards, error handling, and contributing.
- [Engineering Audit](docs/engineering-audit.md) — Pre-demo engineering hardening report with Before vs. After benchmarks.

Licensed under the [MIT License](LICENSE).

```bash
pip install mkdocs
mkdocs serve
```

---

## Authors

- **Abdullah Al Tamsha**
- **Ibrahim Jamil Karaja**
- **Rashid Alkatheri**
