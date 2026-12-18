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
- `WHISK_COL(Row, field)` — Standard non-nullable column (`TypedTable` models non-nullable row structs directly; SQL and raw WBIN support `NULL` bitmaps for nullable columns).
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
| `update(row)` / `upsert(row)` / `update_by(idx, row)` / `update_batch(rows, n)` | Updates row(s) by PK or unique index; `upsert(row)` updates by PK or inserts if missing (`1` updated, `0` inserted). |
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
- `WHISK_EXPORT_META(...)` — Exports typed function signatures (`whisk_func_meta`) so `whisk call` can encode JSON arguments into WBIN and decode typed return values automatically:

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

### Unit Tests (`WHISK_TEST` & `whisk::test`)

Use `whisk::test::call(fn, args...)` and `whisk::test::result<T>()` / `whisk::test::result_str()` to invoke exported `WHISK_FUNC` and lifecycle hooks directly from unit tests:

```cpp
WHISK_TEST(insert_and_call) {
    WHISK_ASSERT(drones.ensure_exists() >= 0);
    WHISK_ASSERT_EQ(whisk::test::call(add_drone, 3.0f, 4.0f, "alpha"), 0);
    const uint64_t id = whisk::test::result<uint64_t>();
    auto found = drones.find(id);
    WHISK_ASSERT(found.has_value());
    WHISK_ASSERT(found->callsign == "alpha");
    return whisk::ok();
}
```

### Utilities

- **Logging & Formatting**: `whisk::LogTrace`, `whisk::LogDebug`, `whisk::LogInfo`, `whisk::LogWarn`, `whisk::LogError` (accepting `const char*` or `whisk::Str`, captured in the module's 1,000-entry log ring buffer and inspectable via `whisk logs <module>`), plus freestanding `whisk::FmtBuf<N>` (`.str()`, `.ch()`, `.u64()`, `.i64()`, `.f64()`, `.view()`).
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
# 1. Scaffold a new project (templates: counter, drones, physics, chat)
whisk init my_service --template drones
cd my_service

# 2. Compile to .wasm and verify exports
whisk build

# 3. Run every WHISK_TEST in its own isolated ephemeral engine
whisk test

# 4. Build & publish (or watch and live-reload with `whisk dev`)
whisk deploy
# or: whisk dev

# 5. Invoke with typed JSON arguments
whisk call my_service add_drone '{"x":10.5,"y":20.0,"callsign":"alpha"}'
```

---

## Host ABI Reference (`"whisk"` WASM Imports)

Any `wasm32` language (Rust, Zig, C, AssemblyScript) can target WhiskDB by importing these 25 functions from module `"whisk"` alongside exporting `whisk_abi_layout` (or `whisk_alloc` / `whisk_result_ptr` / `whisk_result_len`):

| Import Name | Signature | Description |
|---|---|---|
| `table_id` | `(i32 name_ptr, i32 name_len) -> i32` | Look up table ID by name (`< 0` on error). |
| `index_id` | `(i32 tid, i32 name_ptr, i32 name_len) -> i32` | Look up index ID on a table. |
| `create_table` | `(i32 schema_ptr, i32 schema_len) -> i32` | Idempotently create a table from WBIN schema descriptor; returns `table_id`. |
| `create_index` | `(i32 tid, i32 name_ptr, i32 name_len, i32 col_id, i32 kind) -> i32` | Idempotently create an index; returns `index_id`. |
| `table_count` | `(i32 tid) -> i64` | Return number of rows in table. |
| `row_get_pk` | `(i32 tid, i64 pk_u64, i32 dst_ptr, i32 dst_cap) -> i32` | Point-lookup row by `U64` PK directly into `dst_ptr`; returns bytes written or `0` if missing. |
| `table_scan_into` | `(i32 tid, i32 dst_ptr, i32 dst_cap) -> i32` | Bulk-copy packed rows into `dst_ptr` in one host call (`< 0` if larger than `dst_cap`). |
| `table_scan` | `(i32 tid) -> i32` | Open a full-table scan iterator (`iter_id`). |
| `index_scan_point` | `(i32 tid, i32 iid, i32 key_ptr, i32 key_len) -> i32` | Open an index point-lookup iterator. |
| `index_scan_range` | `(i32 tid, i32 iid, i32 lo_ptr, i32 lo_len, i32 hi_ptr, i32 hi_len, i32 flags) -> i32` | Open an index range-scan iterator (`flags`: `1=HasLo`, `2=LoInc`, `4=HasHi`, `8=HiInc`). |
| `iter_advance` | `(i32 iter_id, i32 dst_ptr, i32 dst_cap) -> i32` | Copy next batch of rows into `dst_ptr` (bit `0x40000000` signals EOF). |
| `iter_close` | `(i32 iter_id) -> ()` | Close an iterator early. |
| `row_insert` | `(i32 tid, i32 row_ptr, i32 row_len) -> i32` | Insert WBIN row (writes `auto_inc` ID back into guest memory if applicable). |
| `rows_insert_batch` | `(i32 tid, i32 buf_ptr, i32 buf_len) -> i32` | Insert concatenated WBIN rows; returns count. |
| `row_update_by_index` | `(i32 tid, i32 iid, i32 row_ptr, i32 row_len) -> i32` | Update row matching unique index (`1` updated, `0` not found). |
| `rows_update_batch` | `(i32 tid, i32 iid, i32 buf_ptr, i32 buf_len) -> i32` | Batch-update concatenated WBIN rows; returns updated count. |
| `row_delete_by_index` | `(i32 tid, i32 iid, i32 key_ptr, i32 key_len) -> i32` | Delete rows matching index key; returns deleted count. |
| `row_delete_range` | `(i32 tid, i32 iid, i32 lo_ptr, i32 lo_len, i32 hi_ptr, i32 hi_len, i32 flags) -> i32` | Delete rows in index range; returns deleted count. |
| `table_clear` | `(i32 tid) -> i32` | Truncate all rows from a table. |
| `log` | `(i32 level, i32 msg_ptr, i32 msg_len) -> ()` | Append entry to module log ring buffer (`0=TRACE..4=ERROR`). |
| `now_ms` | `() -> i64` | Current Unix epoch timestamp in milliseconds. |
| `last_error` | `(i32 dst_ptr, i32 dst_cap) -> i32` | Copy last host error string into guest memory. |
| `set_error` | `(i32 msg_ptr, i32 msg_len) -> ()` | Set guest error message returned on non-zero function exit. |
| `caller_id` | `() -> i64` | Return caller `session_id` (`0` for embedded/tick calls). |
| `schedule_tick` | `(i64 interval_ms) -> i32` | Register/update module `__tick__` timer (`0` cancels). |

---

## Sandbox Guarantees

- **Memory Isolation**: Each module executes in its own Wasmtime linear memory bounded by `wasm_max_memory_mb` (default `64` MiB). Host pointers/slices are bounds-checked; out-of-bounds access returns `WasmMemoryOutOfBounds`.
- **Execution Timeouts & Fuel**: Epoch interruption (`wasm_max_exec_ms`, default `5000` ms) bounds wall-clock execution with ~1% overhead. Deterministic instruction metering can be enabled via `wasm_enable_fuel = true` and `wasm_max_fuel`.
- **Atomic Rollback**: If a Whisk returns a non-zero error code or traps (`WasmTrap`, `WasmFuelExhausted`), uncommitted table mutations in the transaction are discarded cleanly.
- **Zero OS Surface**: Modules have no filesystem, network, or WASI syscall access — only the explicit `whisk` host ABI imports.
