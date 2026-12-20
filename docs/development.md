# Development

This page covers WhiskDB v0.2.0's actor architecture, external dependencies, build/test/sanitizer/benchmark commands, and repository layout.

---

## Architecture Overview (v0.2.0)

WhiskDB v2 runs a lean, lock-free single-writer actor model with zero SQLite dependency:

```text
  Clients (whisk CLI, C++ WhiskClient, WebSocket / WBIN)
        │
        │  Single Port (8080): Raw Binary TCP  OR  Binary WebSocket (ws://)
        ▼
+-----------------------------------------------------------------------+
|  1. Asio I/O Thread (io_context{1}, epoll)                            |
|     • Auto-detects TCP vs RFC 6455 WebSocket ("GET " prefix)          |
|     • Reassembles frames (up to 16 MiB) & dispatches push events      |
+-------------------+-----------------------------------+---------------+
                    │ MPSC Actor Queue                  │ Off-actor
                    ▼                                   ▼
+-----------------------------------------------+  +--------------------+
|  2. Engine Actor Thread (Single-Writer,       |  | 4. Compile Worker  |
|     Zero Internal Locks)                      |  | (asio::thread_pool)|
|                                               |  | • SHA-256          |
|  • Datastore (64 KiB dual-growing Pages,      |  | • Cranelift JIT /  |
|    64 B varlen granules, BlobStore,           |  |   .cwasm cache     |
|    UniqueDirect / Hash / BTree TypedIndexes)  |  +---------+----------+
|  • WasmRuntime (direct zero-SQL ABI v2.1,     |            │ Install
|    persistent warm instances, epoch ticker)   |◄───────────┘
|  • Isolated SqlFrontend (src/sql/, optional)  |
|  • SubscriptionHub (TableSnapshot/TableDelta) |
+-------------------+---------------------------+
                    │ TxDiff (physical WBIN deltas)
                    ▼
+-----------------------------------------------+
|  3. Durability / WAL Writer (WalManager +     |
|     SnapshotManager)                          |
|     • strict (non-blocking actor hold until   |
|       durable_lsn >= wait_lsn via fdatasync)  |
|     • relaxed (buffered OS write, default)    |
|     • ephemeral (zero disk I/O)               |
+-----------------------------------------------+
```

### Key Subsystems

- **Paged State Engine (`include/store/`, `src/store/`)**: 64 KiB dual-growing `Page`s (fixed slots grow up, 64-byte varlen granules grow down), content-addressed `BlobStore`, `TypedIndex` (`UniqueDirect`, `UniqueHash`, `Hash`, `UniqueBTree`, `BTree`), and `TxDiff` physical deltas.
- **Direct WASM Runtime (`include/wasm/`, `src/wasm/`, `include/sdk/`)**: `libwasmtime` Cranelift JIT (`OptLevel::Speed` + SIMD + bulk-memory) with `.cwasm` caching, persistent warm instances, epoch interruption, optional fuel metering, direct zero-SQL host ABI imports (`whisk` module), live-synced `_whisk_modules` system table, and an opt-in lock-free SPSC `RunLogService` (`Engine::GetRunLogs`, `GetRunLogStats`, `RunLogDroppedCount`, `FlushRunLogs`).
- **Isolated SQL Frontend (`include/sql/`, `src/sql/`)**: Zero-dependency lexer, Pratt parser, index-aware planner, and executor on top of `Datastore` (zero SQLite3; omit at compile time with `-DWHISKDB_DISABLE_SQL`).
- **Durability (`include/storage/`, `src/storage/`)**: CRC32-verified physical WAL segments and incremental 64 KiB page snapshots.
- **Single-Port Server (`include/network/`, `src/network/`)**: Standalone Asio server auto-detecting raw Binary TCP and RFC 6455 Binary WebSockets on one port, with non-blocking `Strict` durability hold queue.
- **CLI & Benchmarks (`app/`, `src/cli/`)**: `whiskdb` server, `whisk` CLI/REPL (`init/build/test/dev/deploy`), `WhiskClient`, and `whisk_bench` harness.

---

## Building & Testing

### Prerequisites (Ubuntu 24.04+ / Debian 13 `x86_64`)

```bash
./scripts/setup-dev.sh
```

### Build, Test & Benchmark Commands

Use `./scripts/macro.sh` (or standard CMake presets from `CMakePresets.json`):

| Command | Equivalent CMake Preset / Command | Description |
|---|---|---|
| `./scripts/macro.sh build-debug` | `cmake --workflow --preset build-debug` | Configure and build Debug targets in `build/debug/`. |
| `./scripts/macro.sh build-release` | `cmake --workflow --preset build-release` | Configure and build Release targets in `build/release/`. |
| `./scripts/macro.sh run-tests` | `cmake --workflow --preset run-tests` | Build Debug and run all CTest suites. |
| `./scripts/macro.sh run-tests <regex>` | `ctest --test-dir build/debug -R <regex>` | Run test suites matching `<regex>` (e.g. `wal`, `sql`, `wasm`). |
| `./scripts/macro.sh bench` | — | Build Release and run `whisk_bench`. |
| `./scripts/macro.sh bench-compare [branch]` | — | Compare benchmark performance against a target branch. |
| `./scripts/macro.sh clean` | — | Remove `build/debug/` and `build/release/`. |

### Sanitizers (ASAN + UBSAN)

```bash
cmake -S . -B build/debug -G Ninja -DCMAKE_BUILD_TYPE=Debug -DWHISKDB_SANITIZE=ON
cmake --build build/debug
ASAN_OPTIONS=handle_segv=0:allow_user_segv_handler=1:detect_leaks=1 ctest --test-dir build/debug --output-on-failure
```

### Embedded SQL Opt-Out

To build `whiskdb_core` without the SQL frontend:

```bash
cmake -S . -B build/nosql -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS="-DWHISKDB_DISABLE_SQL"
cmake --build build/nosql --target whiskdb_core
```

---

## External Libraries

CMake uses system-installed libraries when available and falls back to `FetchContent`:

| Library | Role |
|---|---|
| **[Asio](https://think-async.com/Asio/)** | Standalone asynchronous networking (`ASIO_STANDALONE`). |
| **[Wasmtime](https://wasmtime.dev/)** (`libwasmtime` v50.0.1) | Sandboxed WebAssembly runtime with Cranelift JIT, SIMD, bulk-memory, and `.cwasm` caching. |
| **[toml++](https://marzer.github.io/tomlplusplus/)** | Header-only TOML parser for `config.toml` and `whisk.toml`. |

---

## Repository Layout

```text
app/          Executables (whiskdb server, whisk CLI/REPL, whisk_bench)
include/      Public headers (cli, client, common, network, sdk, sql, storage, store, wasm)
src/          Core library implementation
tests/        Unit, sandbox, SQL, store, and end-to-end test suites (CTest)
examples/     Sample C++23 Whisk modules
scripts/      Setup, build/test runner, demo, and benchmark scripts
docs/         MkDocs documentation source
config.toml   Default server configuration
```

For coding conventions and PR guidelines, see the [Developer Guide](developer-guide.md).
