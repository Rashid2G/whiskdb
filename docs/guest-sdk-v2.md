# Guest SDK v2 (`whisk_guest.hpp`)

WhiskDB v2 modules (**Whisks**) are freestanding C++23 programs compiled to `wasm32` using the single-header SDK `include/sdk/whisk_guest.hpp`. Modules run co-located inside the Engine Actor and access tables and indexes directly over linear memory without SQL parsing overhead.

---

## Architecture & Zero-Overhead ABI v2.1

- **Freestanding C++23**: Compiled with `-std=c++23 -O3 -mbulk-memory -msimd128 -nostdlib -fno-exceptions -fno-rtti`. Native `memcpy` / `memmove` / `memset` lower directly to WASM `memory.copy` and `memory.fill` instructions.
- **28-byte Direct ABI Descriptor (`whisk_abi_layout`)**: Eliminates 4 setup/teardown trampolines per RPC and keeps `g_whisk_schema_epoch` synchronized with the host so cached table/index IDs invalidate automatically on DDL changes.
- **Static Arenas**: Pre-allocated 16 KiB argument buffer, 64 KiB result buffer, 64 KiB call-scoped guest heap (`whisk_reset_heap()`), and 32 KiB scan buffer.

---

## Supported Column & Value Types

| C++ Type | `whisk::ColumnType` | Notes |
|---|---|---|
| `bool` | `Bool` | 1-byte boolean |
| `int32_t` | `I32` | Signed 32-bit integer |
| `int64_t` | `I64` | Signed 64-bit integer |
| `uint32_t` | `U32` | Unsigned 32-bit integer |
| `uint64_t` | `U64` | Unsigned 64-bit integer |
| `float` | `F32` | 32-bit IEEE-754 float |
| `double` | `F64` | 64-bit IEEE-754 float |
| `whisk::Str` | `String` | Non-owning UTF-8 string view (`data`, `len`) |
| `whisk::Bytes` | `Bytes` | Non-owning byte slice view (`data`, `len`) |

`whisk::Optional<T>` is provided for optional return values (such as `find()`).

---

## Declarative Tables (`WHISK_TABLE` & `whisk::TypedTable`)

Define a C++ struct for your row and bind it to a WhiskDB table with `WHISK_TABLE`:

```cpp
#include "whisk_guest.hpp"

struct Drone {
    uint64_t id;
    float x;
    float y;
    whisk::Str callsign;
};

WHISK_TABLE(
    drones, "drones", Drone,
    WHISK_PK_AUTO(Drone, id),
    WHISK_COL(Drone, x),
    WHISK_COL(Drone, y),
    WHISK_COL(Drone, callsign)
);
```

### Column & Index Macros

- `WHISK_PK(Row, field)` — Primary key column (`kColFlagPk`).
- `WHISK_PK_AUTO(Row, field)` — Auto-incrementing primary key (`kColFlagPk | kColFlagAutoInc`).
- `WHISK_COL(Row, field)` — Standard column (or use `whisk::col("name", &Row::field, flags)` for custom flags such as `whisk::kColFlagNullable`).
- `WHISK_INDEX("idx_name", "col_name", whisk::IndexKind::BTree)` — Index specification passed to `ensure_exists(...)`.
  - Available `IndexKind` values: `UniqueDirect`, `UniqueHash`, `Hash`, `UniqueBTree`, `BTree`.

### Fixed-Size vs. Variable-Length Structs

`whisk::TypedTable` automatically inspects your `Row` layout at compile time:

- **Identity-packed fixed structs** (`sizeof(Row) == fixed_wbin_size` with no padding or varlen fields): `find()`, `insert()`, `update()`, `for_each()`, and `load_all<N>()` read and write directly between guest structs and the host with zero WBIN serialization overhead.
- **Padded fixed structs**: Automatically packed/unpacked into WBIN via `g_whisk_scan_buf` in a single host call.
- **Variable-length structs (`whisk::Str` / `whisk::Bytes`)**: Encoded/decoded automatically using the call-scoped guest heap (`g_whisk_heap`) so `Str` and `Bytes` views remain valid for the duration of the call.

### Schema Initialization & Operations

```cpp
// Idempotently create the table (and optional secondary indexes)
drones.ensure_exists(
    WHISK_INDEX("idx_drones_x", "x", whisk::IndexKind::BTree)
);

// Or add an index separately
drones.ensure_index("idx_drones_callsign", "callsign", whisk::IndexKind::Hash);
```

Common `TypedTable` methods:

| Method | Description |
|---|---|
| `ensure_exists(...)` | Idempotently creates the table (and optional `WHISK_INDEX(...)` definitions). |
| `ensure_index(idx, col, kind)` | Idempotently creates a secondary index. |
| `count()` / `clear()` | Returns row count or truncates all rows. |
| `insert(row)` / `insert_batch(rows, n)` | Inserts one row (populating `auto_inc` IDs back into `row`) or a batch. |
| `find(pk)` / `find_by(idx, key)` | Returns `whisk::Optional<Row>` via direct PK or secondary index lookup. |
| `update(row)` / `update_by(idx, row)` / `update_batch(rows, n)` | Updates row(s) by PK or unique index. |
| `erase(pk)` / `erase_by(idx, key)` / `erase_range(idx, lo, hi)` | Deletes matching row(s). |
| `for_each(fn)` | Streams all rows (`void` or `bool` callback; return `false` to stop early). |
| `scan_index(idx, key, fn)` / `scan_range(idx, lo, hi, fn)` | Streams index point or range matches. |
| `load_all<N>()` | Loads up to `N` rows into a `whisk::Batch<Row, N>` in 1 host call; call `.commit()` to persist all modifications in 1 `rows_update_batch` call. |

Example `load_all<N>().commit()` batch update:

```cpp
WHISK_FUNC(tick) {
    auto batch = drones.load_all<256>();
    for (auto& d : batch) {
        d.x += 1.0f;
    }
    if (batch.commit() < 0) {
        return whisk::err("failed to commit drone tick");
    }
    return whisk::ok(static_cast<uint64_t>(batch.size()));
}
```

---

## Lifecycle, Functions, Metadata & Tests

### Lifecycle & Function Macros

- `WHISK_INIT()` (`__init__`) — Runs atomically when the module is first published.
- `WHISK_UPDATE()` (`__update__`) — Runs atomically when an existing module is hot-reloaded via `publish` / `deploy`.
- `WHISK_ON_CONNECT()` (`__on_connect__`) — Runs atomically when a TCP/WebSocket client session opens; `whisk::CallerId()` returns the new `session_id`.
- `WHISK_ON_DISCONNECT()` (`__on_disconnect__`) — Runs atomically when a client session closes; `whisk::CallerId()` returns the disconnected `session_id`.
- `WHISK_TICK()` (`__tick__`) — Runs atomically on the Engine Actor whenever scheduled by `whisk::ScheduleTick(interval_ms)`. Arguments carry `[u64 dt_ms]` (elapsed ms since previous tick).
- `WHISK_FUNC(name)` — Exports a callable function. Return `whisk::ok(...)` (void, `Str`, `const char*`, `Bytes`, or any trivially copyable POD) or `whisk::err(msg, code)`.
- `WHISK_EXPORT_META(...)` — Exports typed function signatures (`whisk_func_meta`) so `whisk call`, `whisk generate ts`, and clients can encode JSON/typed arguments into WBIN and decode typed return values automatically:

```cpp
WHISK_FUNC(add_drone) {
    whisk::Reader rd(_args_ptr, _args_len);
    float x = 0.0f, y = 0.0f;
    whisk::Str callsign;
    if (!rd.ReadAll(x, y, callsign)) {
        return whisk::err("invalid arguments");
    }
    Drone d{0, x, y, callsign};
    if (drones.insert(d) < 0) {
        return whisk::err("insert failed");
    }
    return whisk::ok(d.id);
}

WHISK_EXPORT_META(
    whisk::fn_meta("tick"),
    whisk::fn_meta<uint64_t>("add_drone", whisk::args(
        whisk::arg<float>("x"),
        whisk::arg<float>("y"),
        whisk::arg<whisk::Str>("callsign")
    ))
);
```

### Unit Tests (`WHISK_TEST`)

```cpp
WHISK_TEST(insert_and_find) {
    WHISK_ASSERT(drones.ensure_exists() >= 0);
    Drone d{0, 3.0f, 4.0f, "alpha"};
    WHISK_ASSERT_EQ(drones.insert(d), 0);
    auto found = drones.find(d.id);
    WHISK_ASSERT(found.has_value());
    WHISK_ASSERT(found->callsign == "alpha");
    return whisk::ok();
}
```

### Utilities

- **Logging**: `whisk::LogTrace`, `whisk::LogDebug`, `whisk::LogInfo`, `whisk::LogWarn`, `whisk::LogError` (captured in the module's 1,000-entry log ring buffer and inspectable via `whisk logs <module>`)
- **Caller Identity**: `whisk::CallerId()` (returns `uint64_t` session ID of the invoking TCP/WebSocket connection, or `0` for embedded/tick calls)
- **Autonomous Ticks**: `whisk::ScheduleTick(interval_ms)` (registers or updates the module's server-side timer interval in milliseconds; pass `0` to cancel; requires `WHISK_TICK()`)
- **Time**: `whisk::NowMs()` (epoch milliseconds)
- **Raw WBIN**: `whisk::Reader` (`Read`, `ReadAll`, `ReadBytes`, `Skip`) and `whisk::Writer` (`Write`, `WriteAll`, `WriteString`, `WriteBytes`)

---

## Project Manifest (`whisk.toml`)

`whisk init` creates a `whisk.toml` manifest at the root of each Whisk module project. `whisk build`, `whisk test`, and `whisk deploy` locate `whisk.toml` in the target directory (or you may pass a standalone `.cpp` file directly to `whisk build`).

```toml
[module]
name = "my_service"
entry = "src/module.cpp"
output = "build/my_service.wasm"
```

| Key | Type | Required | Description |
|---|---|---|---|
| `[module].name` | `string` | Yes | Default module name used when deploying via `whisk deploy` and reporting test results. |
| `[module].entry` | `string` | Yes | Path (relative to `whisk.toml`) to the C++23 guest entrypoint source file. |
| `[module].output` | `string` | Yes | Output `.wasm` binary path (relative to `whisk.toml`) produced by `whisk build`. |

---

## CLI Workflow (`init` / `build` / `test` / `deploy`)

```bash
# 1. Scaffold a new project (templates: counter, drones, physics)
whisk init my_service --template drones
cd my_service

# 2. Compile to .wasm and verify exports
whisk build

# 3. Run every WHISK_TEST in its own isolated ephemeral engine
whisk test

# 4. Build & publish to a running whiskdb server
whisk deploy

# 5. Invoke with typed JSON arguments
whisk call my_service add_drone '{"x":10.5,"y":20.0,"callsign":"alpha"}'
```

---

## Sandbox Guarantees

- **Memory Isolation**: Each module executes in its own Wasmtime linear memory bounded by `wasm_max_memory_mb` (default `64` MiB). Host pointers/slices are bounds-checked; out-of-bounds access returns `WasmMemoryOutOfBounds`.
- **Execution Timeouts & Fuel**: Epoch interruption (`wasm_max_exec_ms`, default `5000` ms) bounds wall-clock execution with ~1% overhead. Deterministic instruction metering can be enabled via `wasm_enable_fuel = true` and `wasm_max_fuel`.
- **Atomic Rollback**: If a Whisk returns a non-zero error code or traps (`WasmTrap`, `WasmFuelExhausted`), uncommitted table mutations in the transaction are discarded cleanly.
- **Zero OS Surface**: Modules have no filesystem, network, or WASI syscall access — only the explicit `whisk` host ABI imports.
