# WhiskDB v2 Wire Protocol Specification

WhiskDB v2 uses a single compact binary protocol over **one port** supporting two transports automatically:

- **Raw Binary TCP** (native C++ / CLI / SDKs): each frame is prefixed by a 4-byte Big-Endian length:
  `[u32 BE body_len][body]` (`1 <= body_len <= 16 MiB`, i.e. `16,777,216` bytes).
- **Binary WebSocket (`ws://host:port`)**: the server inspects the first 4 bytes of every accepted connection; if they begin with `"GET "` and include a `Sec-WebSocket-Key` header, it performs an RFC 6455 HTTP/1.1 `101 Switching Protocols` WebSocket handshake and exchanges the **exact same `body` bytes** inside Binary WebSocket frames (opcode `0x02`) without the redundant 4-byte TCP length prefix. Plain HTTP `GET /health` (or `GET /`) without `Sec-WebSocket-Key` returns `200 OK` JSON health metadata and closes cleanly.

### RFC 6455 WebSocket Transport Details

- **Client → Server framing**: Masked Binary frames (`opcode = 0x02`), including **RFC 6455 fragmented messages** (`FIN = 0` initial binary frame `opcode = 0x02` followed by one or more continuation frames `opcode = 0x00` terminated by `FIN = 1`). The server transparently reassembles fragmented binary messages up to the **16 MiB** (`16,777,216` bytes) message limit before protocol dispatch.
- **Control frames**: Interleaved RFC 6455 control frames are supported per §5.4:
  - `0x08` (Close): closes the session cleanly.
  - `0x09` (Ping): replied to automatically with `0x0A` (Pong) echoing the ping payload.
  - `0x0A` (Pong): ignored.
- **Server → Client framing**: Unmasked single-frame Binary messages (`FIN = 1`, `opcode = 0x02`) carrying one complete `body` (either a Reply or a Push Event).

---

## 1. Frame Layouts (`body`)

### Client → Server Request (`req_id != 0`) — 5-byte header

```text
[u32 BE req_id][u8 opcode][payload (WBIN)]
```

- `req_id` MUST be non-zero (`1..0xFFFFFFFF`). `0` is reserved exclusively for server-initiated Push Events.
- Multiple requests may be pipelined in flight on the same connection; replies correlate by `req_id`.

### Server → Client Reply (`req_id != 0`) — 11-byte header

```text
[u32 BE req_id][u16 BE status][u32 BE exec_us][u8 flags][payload (WBIN)]
```

- `req_id`: echoes the matching client request's `req_id`.
- `status`: Big-Endian `uint16_t` [`ErrorCode`](#5-error-codes-status-u16-be).
  - `status == 0` (`Ok`): `payload` contains the opcode-specific WBIN reply.
  - `status != 0`: `payload` contains a WBIN UTF-8 error string (`[u32 LE len][utf8]`).
- `exec_us`: server-side execution time in microseconds (`u32 BE`).
- `flags`: `0x00` = uncompressed raw WBIN (bit 0 reserved for future compression).

### Server → Client Push Event (`req_id == 0`) — 18-byte header

```text
[u32 BE 0][u8 event_type][u64 LE lsn][u32 LE table_id][u8 flags][payload (WBIN)]
```

| `event_type` | Name | Payload Layout (WBIN) |
| :---: | :--- | :--- |
| `0x01` | `TableDelta` | `[u8 truncated][u32 LE inserted_count][bytes inserted_rows][u32 LE deleted_count][bytes deleted_rows]` |
| `0x02` | `TableSnapshot` | `[u32 LE row_count][concatenated packed WBIN rows...]` |

#### Strict Ordering Guarantee (`Subscribe` Reply-Before-Snapshot)

When a client sends `Subscribe (0x30)` with `flags & 0x01` (requesting an initial snapshot), the server **always** transmits frames to that session in strict order:

1. **`Subscribe` Reply** (`req_id != 0`, `status == 0`): `[u32 LE table_id][u64 LE snapshot_lsn]`
2. **`TableSnapshot` PushFrame** (`req_id == 0`, `event_type = 0x02`, `lsn = snapshot_lsn`, `table_id`)
3. **Subsequent `TableDelta` PushFrames** (`req_id == 0`, `event_type = 0x01`, `lsn > snapshot_lsn`, `table_id`)

Because the Reply always precedes `TableSnapshot` (and `TableSnapshot` always precedes every `TableDelta` with `lsn > snapshot_lsn`), clients subscribing by either `table_id` or `table_name` can attach their event handler cleanly with zero missed snapshots and gapless state reconstruction.

---

## 2. WBIN Primitives, Packed Rows & Shared Structs (All Little-Endian)

Notation used throughout this spec:
- `u8`, `u16`, `i32`, `u32`, `i64`, `u64`, `f32`, `f64`: standard Little-Endian integers / IEEE-754 floats.
- `bool`: `u8` (`0` = false, `1` = true).
- `bytes`: `[u32 LE len][len raw bytes]`.
- `str`: `[u32 LE len][len UTF-8 bytes]`.

### `ColumnType` Tags & Primitive Wire Layouts

| `ColumnType` | Tag (`u8`) | Wire Layout (LE) |
| :--- | :---: | :--- |
| `Bool` | `1` | `1 B` (`0` or `1`) |
| `I32` | `2` | `4 B` signed int LE |
| `I64` | `3` | `8 B` signed int LE |
| `U32` | `4` | `4 B` unsigned int LE |
| `U64` | `5` | `8 B` unsigned int LE |
| `F32` | `6` | `4 B` IEEE-754 float32 LE |
| `F64` | `7` | `8 B` IEEE-754 float64 LE |
| `String` | `8` | `[u32 LE len][len UTF-8 bytes]` |
| `Bytes` | `9` | `[u32 LE len][len raw bytes]` |

### Packed WBIN Row Layout

- **Null Bitmap**: If **any** column in the table has `nullable = true`, every packed row begins with `ceil(num_columns / 8)` null-bitmap bytes, where bit `(i & 7)` of byte `(i >> 3)` is `1` when column `i` is `NULL` (and `0` otherwise). Tables with no nullable columns have **0 bitmap bytes**.
- **Column Values & NULL Placeholders**: Following the optional null bitmap, columns `0 .. num_columns - 1` are serialized in schema order. When a nullable column's null bit is `1`, a zero placeholder **is still written** so fixed-width tables keep constant `StaticLayout` byte offsets:
  - Fixed-width column (`Bool` / `I32` / `I64` / `U32` / `U64` / `F32` / `F64`): `FixedTypeSize` zero bytes (`1`, `4`, or `8` bytes).
  - Variable-length column (`String` / `Bytes`): `u32 LE 0` (4 zero bytes; decoders read `len` and skip `len` bytes).
- **Auto-Increment (`auto_inc`)**: Passing `0` for an `auto_inc` integer column in `RowInsert` causes the engine to assign the next sequence value and return the populated WBIN row in the reply.

### Shared Flags & Enums

- **`ColumnDef` flags (`u8`)**:
  - `bit 0` (`0x01`): `nullable`
  - `bit 1` (`0x02`): `primary_key`
  - `bit 2` (`0x04`): `auto_inc`
- **`IndexKind` (`u8`)**:
  - `0` = `UniqueDirect` (dense integer PK 2-level array)
  - `1` = `UniqueHash`
  - `2` = `Hash`
  - `3` = `UniqueBTree`
  - `4` = `BTree`
- **`DurabilityMode` (`u8`)**:
  - `0` = `Strict` (physical WAL + `fdatasync`, replies wait for `durable_lsn`)
  - `1` = `Relaxed` (physical WAL buffered write, replies return immediately)
  - `2` = `Ephemeral` (pure in-memory, zero disk I/O)
- **`TableSchema` compound layout**:
  ```text
  [u32 LE table_id]
  [str table_name]
  [u16 LE col_count]
    ([str col_name][u8 col_type][u8 col_flags]) * col_count
  [u16 LE idx_count]
    ([u32 LE idx_id][str idx_name][u16 LE col_id][u8 idx_kind]) * idx_count
  ```

---

## 3. Opcodes (`0x01..0x31`)

### Summary Table (All 30 Opcodes)

#### Control, Schema & SQL (`0x01..0x0B`)

| Opcode | Code | Request Payload (WBIN) | Reply Payload (WBIN) |
| :--- | :---: | :--- | :--- |
| `Ping` | `0x01` | *(empty)* | `"PONG"` (4 raw ASCII bytes) |
| `Stats` | `0x02` | *(empty)* | `[u64 current_lsn][u64 durable_lsn][u32 tables][u32 modules][u32 active_subs][u8 durability][u64 wal_records_since_checkpoint][u64 allocated_pages][u64 page_bytes][u64 blob_bytes][u64 wasm_memory_bytes][u64 wasm_code_bytes]` |
| `ListSchema` | `0x03` | *(empty)* or `[u8 flags]` *(bit 0 = include system tables like `_whisk_modules`)* | `[u32 count][TableSchema * count]` |
| `CreateTable` | `0x04` | `[str name][u16 ncols]([str cname][u8 type][u8 flags])*[u16 nidx]([str iname][u16 col_id][u8 kind])*` | `[u32 table_id][TableSchema]` |
| `DropTable` | `0x05` | `[u32 table_id]` | *(empty)* *(requires admin auth when `admin_token` is set)* |
| `CreateIndex` | `0x06` | `[u32 table_id][str name][u16 col_id][u8 kind]` | `[u32 index_id]` |
| `Snapshot` | `0x07` | *(empty)* | `[u64 snapshot_lsn]` *(requires admin auth when `admin_token` is set)* |
| `SqlQuery` | `0x08` | `[str sql]` | `[SqlResult]` *(see §4.1; `DROP TABLE`, `TRUNCATE`, `ALTER TABLE`, and `DROP INDEX` require admin auth when `admin_token` is set)* |
| `DropIndex` | `0x09` | `[u32 table_id][u32 index_id]` | *(empty)* *(requires admin auth when `admin_token` is set; see §4.2)* |
| `AlterTable` | `0x0A` | `[u32 table_id][u8 alter_op][op_payload...]` | `[TableSchema]` *(requires admin auth when `admin_token` is set; see §4.3)* |
| `Auth` | `0x0B` | `[str token]` | *(empty)* *(see §4.4)* |

#### Direct Zero-SQL Table CRUD (`0x10..0x17`)

| Opcode | Code | Request Payload (WBIN) | Reply Payload (WBIN) |
| :--- | :---: | :--- | :--- |
| `TableScan` | `0x10` | `[u32 table_id]` | `[u32 row_count][concatenated packed WBIN rows...]` |
| `RowGet` | `0x11` | `[u32 table_id][u64 pk_u64]` | `[u8 found][raw packed WBIN row if found != 0]` |
| `RowInsert` | `0x12` | `[u32 table_id][bytes row_wbin]` | `[bytes row_wbin (with auto_inc populated)]` |
| `RowUpdate` | `0x13` | `[u32 table_id][u32 index_id][bytes row_wbin]` | `[u8 updated (bool)]` |
| `RowDelete` | `0x14` | `[u32 table_id][u32 index_id][bytes key_wbin]` | `[u32 deleted_count]` |
| `RowsInsertBatch` | `0x15` | `[u32 table_id][bytes packed_rows]` | `[u32 inserted_count]` |
| `RowsUpdateBatch` | `0x16` | `[u32 table_id][u32 index_id][bytes packed_rows]` | `[u32 updated_count]` |
| `TableClear` | `0x17` | `[u32 table_id]` | *(empty)* *(requires admin auth when `admin_token` is set)* |

#### WASM Modules (`0x20..0x28`)

| Opcode | Code | Request Payload (WBIN) | Reply Payload (WBIN) |
| :--- | :---: | :--- | :--- |
| `WhiskPublish` | `0x20` | `[str name][bytes wasm_bytes]` | `[str name][i64 version][str sha256][u32 nfuncs][str func_name * nfuncs]` *(requires admin auth when `admin_token` is set)* |
| `WhiskCall` | `0x21` | `[str mod_name][str func_name][bytes args]` | raw guest result bytes *(not length-prefixed)* |
| `WhiskList` | `0x22` | *(empty)* | `[u32 nmods]([str name][i64 version][str sha256][i64 updated_at_us][u32 nfuncs][str func_name * nfuncs])*` |
| `WhiskDelete` | `0x23` | `[str name]` | *(empty)* *(requires admin auth when `admin_token` is set)* |
| `WhiskMeta` | `0x24` | `[str module_name]` | `[u32 func_count][FuncMeta * func_count]` *(see §4.5)* |
| `WhiskLogs` | `0x25` | `[str module_name][u32 limit (optional, 0 = all)]` | `[u32 count]([i64 timestamp_ms][u8 level][str message])*` *(see §4.6)* |
| `WhiskGet` | `0x26` | `[str module_name][u8 flags (optional, default 0x01 = include wasm_bytes)]` | `[ModuleDetails]` *(see §4.7)* |
| `WhiskPut` | `0x27` | `[str module_name][bytes wasm_bytes][u8 flags (optional)][i64 expected_version (if flags & 0x04)]` | `[ModuleDetails]` *(requires admin auth when `admin_token` is set; see §4.8)* |
| `WhiskRunLogs` | `0x28` | `[str module_name (empty = all)][u32 limit (optional, 0 = all)]` | `[u8 enabled][u64 total_recorded][u64 dropped_count][u32 count][RunLogEntry * count]` *(see §4.9)* |

#### Real-Time Subscriptions (`0x30..0x31`)

| Opcode | Code | Request Payload (WBIN) | Reply Payload (WBIN) |
| :--- | :---: | :--- | :--- |
| `Subscribe` | `0x30` | `[u8 flags (bit0=snapshot)][u8 by_name][u32 table_id \| str table_name]` | `[u32 table_id][u64 snapshot_lsn]` *(followed by `TableSnapshot` push if bit0 set; see §4.11)* |
| `Unsubscribe` | `0x31` | `[u32 table_id]` | *(empty)* |

---

## 4. Detailed Opcode Layouts

### 4.1 `SqlQuery (0x08)` & `SqlResult`

**Request:**
```text
[str sql]
```

**Reply (`SqlResult`):**
```text
[u8  kind]               // 0 = Rows, 1 = Affected, 2 = Message
[u64 LE affected_rows]
[str message]
[u16 LE col_count]
  ([str col_name][u8 col_type]) * col_count
[u32 LE row_count]
  for each row in 0 .. row_count - 1:
    for each col in 0 .. col_count - 1:
      [u8 is_null]       // 0 = non-null, 1 = NULL
      if is_null == 0:
        [WBIN primitive matching columns[col].type]
```

> **Note:** Unlike packed WBIN table rows (which use a row-level null bitmap and fixed placeholders), `SqlResult` encodes each cell with an explicit `[u8 is_null]` tag and **omits** value bytes whenever `is_null != 0`.

### 4.2 `DropIndex (0x09)`

**Request:**
```text
[u32 LE table_id][u32 LE index_id]
```

**Reply:** *(empty)*

### 4.3 `AlterTable (0x0A)`

**Request:**
```text
[u32 LE table_id][u8 alter_op][op_payload...]
```

| `alter_op` | Operation | `op_payload` (WBIN) |
| :---: | :--- | :--- |
| `1` | `AddColumn` | `[str name][u8 col_type][u8 flags (bit0=nullable)][u8 has_default][if has_default != 0: WBIN primitive matching col_type]` |
| `2` | `DropColumn` | `[u16 LE col_id]` |
| `3` | `RenameTable` | `[str new_name]` |
| `4` | `RenameColumn` | `[u16 LE col_id][str new_name]` |

**Reply:**
```text
[TableSchema]   // Updated schema (no extra leading table_id prefix)
```

### 4.4 `Auth (0x0B)`

Authenticates the current session against the server's configured `admin_token`. When `admin_token` is unset/empty, `Auth` succeeds immediately as a no-op; when set, `DropTable`, `TableClear`, `DropIndex`, `AlterTable`, `Snapshot`, `WhiskPublish`, `WhiskPut`, `WhiskDelete`, writes to `_whisk_modules`, and SQL `DROP TABLE` / `TRUNCATE` / `ALTER TABLE` / `DROP INDEX` return `ErrorCode::AccessDenied (19)` until the session authenticates with a matching token.

**Request:**
```text
[str token]
```

**Reply:** *(empty on `Ok`, or `AccessDenied` if the token does not match)*

### 4.5 `WhiskMeta (0x24)`

Returns typed function signature metadata exported by a published WASM module (if exported via `whisk_func_meta`).

**Request:**
```text
[str module_name]
```

**Reply:**
```text
[u32 LE func_count]
  for each func in 0 .. func_count - 1:
    [str fname]
    [u8  nargs]
      ([str aname][u8 col_type]) * nargs
    [u8  has_ret]        // 0 = void / raw bytes, 1 = typed ColumnType return
    if has_ret != 0:
      [u8 ret_col_type]
```

### 4.6 `WhiskLogs (0x25)`

Fetches recent in-memory log entries captured from `whisk::Log*` / `whisk_log` calls in the target module (ring buffer capped at the most recent `1,000` entries per module).

**Request:**
```text
[str module_name]
[u32 LE limit]           // optional; 0 returns all buffered entries (oldest to newest)
```

**Reply:**
```text
[u32 LE count]
  for each entry in 0 .. count - 1:
    [i64 LE timestamp_ms] // Unix epoch milliseconds
    [u8  level]           // 0=TRACE, 1=DEBUG, 2=INFO, 3=WARN, 4=ERROR
    [str message]
```

### 4.7 `WhiskGet (0x26)` & `ModuleDetails`

Fetches complete metadata, runtime stats, exported/test function lists, typed `FuncMeta` signatures, and (optionally) the compiled `.wasm` binary for a published module.

**Request:**
```text
[str module_name]
[u8  flags]              // optional (default 0x01); bit 0 (0x01) = include compiled wasm_bytes
```

**Reply (`ModuleDetails`):**
```text
[str name]
[i64 LE version]
[str sha256]
[i64 LE updated_at_us]
[u64 LE wasm_size]
[u64 LE linear_memory_bytes]
[u64 LE tick_interval_ms]
[u8  hook_flags]         // bit0=__init__, bit1=__update__, bit2=__on_connect__, bit3=__on_disconnect__, bit4=__tick__, bit5=direct_abi
[u32 LE exported_func_count]
  ([str func_name]) * exported_func_count
[u32 LE test_func_count]
  ([str test_func_name]) * test_func_count
[u32 LE func_meta_count]
  for each func in 0 .. func_meta_count - 1:
    [str fname]
    [u8  nargs]
      ([str aname][u8 col_type]) * nargs
    [u8  has_ret]
    if has_ret != 0:
      [u8 ret_col_type]
[bytes wasm_bytes]       // full .wasm binary if (flags & 0x01) != 0, else empty (len = 0)
```

### 4.8 `WhiskPut (0x27)`

Direct write/upsert of a compiled WASM module with optional preconditions (`create_only`, `update_only`, or optimistic concurrency `expected_version`), returning full `ModuleDetails`. Offloaded to the server compile pool just like `WhiskPublish`. Requires admin auth when `admin_token` is configured.

**Request:**
```text
[str   module_name]
[bytes wasm_bytes]
[u8    flags]            // optional (default 0x00):
                         //   bit 0 (0x01): create_only  (fail with AlreadyExists if module exists)
                         //   bit 1 (0x02): update_only  (fail with NotFound if module does not exist)
                         //   bit 2 (0x04): check_version (verify expected_version matches current version)
                         //   bit 3 (0x08): return_wasm  (include wasm_bytes in ModuleDetails reply)
[i64 LE expected_version] // present ONLY when (flags & 0x04) != 0
```

**Reply:** `[ModuleDetails]` (same layout as §4.7).

### 4.9 `WhiskRunLogs (0x28)`

Fetches recent module/function execution metrics captured by the opt-in lock-free `RunLogService` (disabled by default via `run_log_enabled = false`). When run logging is disabled, the reply succeeds with `enabled = 0`, `total_recorded = 0`, `dropped_count = 0`, and `count = 0`.

**Request:**
```text
[str module_name]        // empty string returns runs across all modules
[u32 LE limit]           // optional; 0 returns all buffered matching entries (chronological order)
```

**Reply:**
```text
[u8  enabled]            // 0 = disabled, 1 = enabled
[u64 LE total_recorded]  // total run records drained since server start
[u64 LE dropped_count]   // records dropped if the lock-free SPSC ring overflowed
[u32 LE count]
  for each entry in 0 .. count - 1:
    [i64 LE timestamp_us]   // Unix epoch microseconds
    [str module_name]
    [str func_name]
    [u8  trigger]           // 0=call, 1=init, 2=update, 3=on_connect, 4=on_disconnect, 5=tick, 6=test
    [u64 LE exec_us]        // execution duration in microseconds
    [u8  outcome]           // 0=Success, 1=Failed, 2=Terminated
    [u16 LE error_code]     // ErrorCode numeric value (0 = Ok)
    [u64 LE session_id]     // caller SessionId (0 for internal/tick/embedded runs)
    [u64 LE committed_lsn]  // committed LSN (0 if no state mutation committed)
```

- `outcome = Terminated (2)` classifies execution terminations (`WasmTrap`, `Timeout`, `WasmFuelExhausted`, `WasmMemoryOutOfBounds`); `outcome = Failed (1)` classifies all other non-`Ok` errors.

### 4.10 Synced System Table: `_whisk_modules`

For Studio GUIs and SQL clients, WhiskDB exposes a live, engine-managed system table named `_whisk_modules` (reserved `table_id = 0xFFFF0000`, primary key index `index_id = 0xFFFF0001` on `name`). It is automatically synchronized on every module publish, put, update, delete, WAL/snapshot recovery, and tick-schedule update.

- **Discovery**: Pass `[u8 0x01]` (`include_system`) to `ListSchema (0x03)` or run SQL `SHOW SYSTEM TABLES`. Omitting flags on `ListSchema` (and SQL `SHOW TABLES`) returns only user tables for full backwards compatibility.
- **Schema** (12 non-nullable columns, 0 null-bitmap bytes):
  `name (String PK)`, `version (I64)`, `sha256 (String)`, `updated_at_us (I64)`, `wasm_size (U64)`, `linear_memory_bytes (U64)`, `tick_interval_ms (U64)`, `hook_flags (U32)`, `exported_funcs (String JSON)`, `test_funcs (String JSON)`, `func_metas (String JSON)`, `wasm_bytes (Bytes)`.
- **Direct Reads & Subscriptions**: Supports `TableScan`, `Subscribe` / `SubscribeByName("_whisk_modules", true)` (receiving an initial `TableSnapshot` and live `TableDelta` pushes on every module publish, put, update, delete, or tick-schedule change), and SQL `SELECT` / `DESCRIBE` / `SHOW INDEXES` / `SHOW CREATE TABLE` / `EXPLAIN`.
- **Direct Writes** *(require admin auth when `admin_token` is configured)*:
  - Wire CRUD: `RowInsert` (create-only), `RowUpdate` (update-only via `pk__whisk_modules`), `RowDelete` (delete by `name`), `RowsInsertBatch`, and `RowsUpdateBatch` compile/install or remove the underlying module and persist to WAL.
  - SQL: `INSERT INTO _whisk_modules (name, wasm_bytes) VALUES ('mod', X'...')`, `UPDATE _whisk_modules SET wasm_bytes = X'...' WHERE name = 'mod'`, and `DELETE FROM _whisk_modules WHERE name = 'mod'`.
  - Schema DDL (`DROP TABLE`, `ALTER TABLE`, `TRUNCATE`, `CREATE/DROP INDEX`) on `_whisk_modules` is rejected with `AccessDenied`.

### 4.11 `Subscribe (0x30)` & `Unsubscribe (0x31)`

**`Subscribe (0x30)` Request:**
```text
[u8 flags]               // bit 0 (0x01) = send initial TableSnapshot at snapshot_lsn
[u8 by_name]             // 0 = target by table_id, 1 = target by table_name
if by_name == 0:
  [u32 LE table_id]
else:
  [str table_name]
```

**`Subscribe (0x30)` Wire Sequence (when `flags & 0x01`):**
```text
Client ── Req(req_id=N, op=0x30 Subscribe) ──────────────────────────────► Server
Client ◄─ Reply(req_id=N, status=0, [u32 table_id][u64 snapshot_lsn]) ─── Server
Client ◄─ Push(req_id=0, ev=0x02 TableSnapshot, lsn=snapshot_lsn, ...) ── Server
Client ◄─ Push(req_id=0, ev=0x01 TableDelta,    lsn>snapshot_lsn, ...) ── Server
```

**`Unsubscribe (0x31)` Request:**
```text
[u32 LE table_id]
```

**`Unsubscribe (0x31)` Reply:** *(empty)*

---

## 5. Error Codes (`status`, `u16 BE`)

Exact values from `include/errors.hpp`:

| Code | Name | Category | Meaning |
| :---: | :--- | :--- | :--- |
| `0` | `Ok` | Success | Operation succeeded |
| `1` | `Unknown` | General | Unclassified error |
| `2` | `Internal` | General | Unexpected internal server error |
| `3` | `InvalidArgument` | General | Invalid parameter, type mismatch, or malformed WBIN row/key |
| `4` | `NotImplemented` | General | Requested feature or SQL construct not implemented |
| `5` | `Timeout` | General | Operation timed out |
| `6` | `NotFound` | Storage & Data | Resource (index, WASM module, or function) not found |
| `7` | `KeyNotFound` | Storage & Data | Key lookup did not match an entry |
| `8` | `TableDoesNotExist` | Storage & Data | Target `table_id` or `table_name` does not exist |
| `9` | `AlreadyExists` | Storage & Data | Duplicate table, column, index, or unique-key violation |
| `10` | `CorruptedData` | Storage & Data | Corrupted binary data or storage record |
| `11` | `ChecksumMismatch` | Storage & Data | CRC32 / digest verification failed |
| `12` | `IoError` | Storage & Data | Filesystem or WAL I/O failure |
| `13` | `OutOfMemory` | Storage & Data | Memory allocation failed |
| `14` | `ConnectionClosed` | Network & Wire | Transport connection closed |
| `15` | `ConnectionReset` | Network & Wire | Peer reset the connection |
| `16` | `PayloadTooLarge` | Network & Wire | Frame or reassembled WebSocket message exceeds 16 MiB |
| `17` | `ProtocolError` | Network & Wire | Truncated or malformed wire frame / request payload |
| `18` | `UnknownOpcode` | Network & Wire | Unrecognized request opcode byte |
| `19` | `AccessDenied` | Network & Wire | Operation forbidden by policy |
| `20` | `WasmError` | WASM Runtime | WASM compile, link, or host ABI error |
| `21` | `WasmTrap` | WASM Runtime | Guest module trapped during execution |
| `22` | `WasmFuelExhausted` | WASM Runtime | Guest exceeded configured WASM fuel budget |
| `23` | `WasmMemoryOutOfBounds` | WASM Runtime | Guest pointer/slice exceeded linear memory bounds |

---

## 6. C++ Client (`WhiskClient`) & HTTP `/health` Endpoint

Include [`include/client/whisk_client.hpp`](https://github.com/Rashid2G/whiskdb/blob/dev/include/client/whisk_client.hpp) and link `whiskdb_core` to connect from C++ over Binary TCP, perform direct zero-SQL WBIN CRUD, execute SQL, invoke WASM functions, and consume live `TableSnapshot` / `TableDelta` streams:

```cpp
#include "client/whisk_client.hpp"
#include "store/wbin.hpp"

database::WhiskClient db;
if (!db.Connect("127.0.0.1", 8080)) return 1;
// Optional if --admin-token is configured:
// if (!db.Authenticate("dev-secret")) return 1;

auto schema = db.CreateTable("drones", {
    {"id", database::ColumnType::U64, false, true, true},
    {"x",  database::ColumnType::F32, false, false, false},
    {"y",  database::ColumnType::F32, false, false, false},
});

auto sub = db.SubscribeByName("drones", true);

std::vector<uint8_t> row;
database::WbinWriter w(row);
w.WriteU64(0);
w.WriteF32(12.5f);
w.WriteF32(4.0f);
(void)db.RowInsert(schema->id, row);

auto snap = db.ReadPush();  // TableSnapshot at sub->snapshot_lsn
auto delta = db.ReadPush(); // TableDelta from RowInsert

(void)db.Unsubscribe(sub->table_id);
db.Close();
```

For container readiness and orchestration checks without speaking WBIN, send an HTTP `GET /health` request to the same listening port:

```http
GET /health HTTP/1.1
Host: 127.0.0.1:8080

HTTP/1.1 200 OK
Content-Type: application/json
Connection: close
Content-Length: 108

{"status":"ok","version":"0.2.0","durability":"relaxed","tables":1,"modules":0,"active_subscriptions":0,"current_lsn":1}
```
