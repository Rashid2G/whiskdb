# WhiskDB v2 Wire Protocol Specification

WhiskDB v2 uses a single compact binary protocol over **one port** supporting two transports automatically:

- **Raw Binary TCP** (native C++ / CLI / SDKs): each frame is prefixed by a 4-byte Big-Endian length:
  `[u32 BE body_len][body]` (`1 <= body_len <= 16 MiB`, i.e. `16,777,216` bytes).
- **Binary WebSocket (`ws://host:port`)** (Whisk Studio, browsers, Node 22+, Bun, Deno): the server inspects the first 4 bytes of every accepted connection; if they begin with `"GET "`, it performs an RFC 6455 HTTP/1.1 `101 Switching Protocols` WebSocket handshake and exchanges the **exact same `body` bytes** inside Binary WebSocket frames (opcode `0x02`) without the redundant 4-byte TCP length prefix.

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

### Summary Table (All 27 Opcodes)

#### Control, Schema & SQL (`0x01..0x0B`)

| Opcode | Code | Request Payload (WBIN) | Reply Payload (WBIN) |
| :--- | :---: | :--- | :--- |
| `Ping` | `0x01` | *(empty)* | `"PONG"` (4 raw ASCII bytes) |
| `Stats` | `0x02` | *(empty)* | `[u64 current_lsn][u64 durable_lsn][u32 tables][u32 modules][u32 active_subs][u8 durability][u64 wal_records_since_checkpoint][u64 allocated_pages][u64 page_bytes][u64 blob_bytes][u64 wasm_memory_bytes][u64 wasm_code_bytes]` |
| `ListSchema` | `0x03` | *(empty)* | `[u32 count][TableSchema * count]` |
| `CreateTable` | `0x04` | `[str name][u16 ncols]([str cname][u8 type][u8 flags])*[u16 nidx]([str iname][u16 col_id][u8 kind])*` | `[u32 table_id][TableSchema]` |
| `DropTable` | `0x05` | `[u32 table_id]` | *(empty)* *(requires admin auth when `admin_token` is set)* |
| `CreateIndex` | `0x06` | `[u32 table_id][str name][u16 col_id][u8 kind]` | `[u32 index_id]` |
| `Snapshot` | `0x07` | *(empty)* | `[u64 snapshot_lsn]` *(requires admin auth when `admin_token` is set)* |
| `SqlQuery` | `0x08` | `[str sql]` | `[SqlResult]` *(see §4.1; `DROP TABLE` requires admin auth when `admin_token` is set)* |
| `DropIndex` | `0x09` | `[u32 table_id][u32 index_id]` | *(empty)* *(see §4.2)* |
| `AlterTable` | `0x0A` | `[u32 table_id][u8 alter_op][op_payload...]` | `[TableSchema]` *(see §4.3)* |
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
| `TableClear` | `0x17` | `[u32 table_id]` | *(empty)* |

#### WASM Modules (`0x20..0x25`)

| Opcode | Code | Request Payload (WBIN) | Reply Payload (WBIN) |
| :--- | :---: | :--- | :--- |
| `WhiskPublish` | `0x20` | `[str name][bytes wasm_bytes]` | `[str name][i64 version][str sha256][u32 nfuncs][str func_name * nfuncs]` *(requires admin auth when `admin_token` is set)* |
| `WhiskCall` | `0x21` | `[str mod_name][str func_name][bytes args]` | raw guest result bytes *(not length-prefixed)* |
| `WhiskList` | `0x22` | *(empty)* | `[u32 nmods]([str name][i64 version][str sha256][i64 updated_at_us][u32 nfuncs][str func_name * nfuncs])*` |
| `WhiskDelete` | `0x23` | `[str name]` | *(empty)* *(requires admin auth when `admin_token` is set)* |
| `WhiskMeta` | `0x24` | `[str module_name]` | `[u32 func_count][FuncMeta * func_count]` *(see §4.5)* |
| `WhiskLogs` | `0x25` | `[str module_name][u32 limit (optional, 0 = all)]` | `[u32 count]([i64 timestamp_ms][u8 level][str message])*` *(see §4.6)* |

#### Real-Time Subscriptions (`0x30..0x31`)

| Opcode | Code | Request Payload (WBIN) | Reply Payload (WBIN) |
| :--- | :---: | :--- | :--- |
| `Subscribe` | `0x30` | `[u8 flags (bit0=snapshot)][u8 by_name][u32 table_id \| str table_name]` | `[u32 table_id][u64 snapshot_lsn]` *(followed by `TableSnapshot` push if bit0 set; see §4.7)* |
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

Authenticates the current session against the server's configured `admin_token`. When `admin_token` is unset/empty, `Auth` succeeds immediately as a no-op; when set, `DropTable`, `Snapshot`, `WhiskPublish`, `WhiskDelete`, and SQL `DROP TABLE` return `ErrorCode::AccessDenied (19)` until the session authenticates with a matching token.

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

### 4.7 `Subscribe (0x30)` & `Unsubscribe (0x31)`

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

## 6. Whisk Studio TypeScript Quickstart

Zero dependencies — import `clients/ts/whiskdb_client.ts` directly in Vite/Next.js/React, Bun, Deno, or Node.js 22+ (`node app.ts`):

```ts
import {
  WhiskClient,
  ColumnType,
  PushEventType,
  WhiskError,
  encodeRow,
  decodeRows,
  sqlResultToRecords,
} from "./clients/ts/whiskdb_client.ts";

const db = new WhiskClient();
await db.connect("ws://127.0.0.1:8080");

// 1. Create a table (auto-incrementing U64 primary key + coordinates)
const schema = await db.createTable("drones", [
  { name: "id", type: ColumnType.U64, primaryKey: true, autoInc: true },
  { name: "x",  type: ColumnType.F32 },
  { name: "y",  type: ColumnType.F32 },
  { name: "label", type: ColumnType.String, nullable: true },
]);

// 2. Subscribe to real-time snapshot + deltas (race-free by name or tableId)
const live = new Map<bigint, Record<string, unknown>>();
const sub = await db.subscribe("drones", (ev) => {
  if (ev.eventType === PushEventType.TableSnapshot) {
    live.clear();
    for (const row of decodeRows(schema, ev.rowCount, ev.rows)) {
      live.set(row.id as bigint, row);
    }
  } else {
    if (ev.truncated) live.clear();
    for (const row of decodeRows(schema, ev.deletedCount, ev.deletedRows)) {
      live.delete(row.id as bigint);
    }
    for (const row of decodeRows(schema, ev.insertedCount, ev.insertedRows)) {
      live.set(row.id as bigint, row);
    }
  }
});

// 3. Insert a row (omitting autoInc `id` automatically encodes 0n)
await db.rowInsert(schema.id, encodeRow(schema, { x: 12.5, y: 4.0, label: "alpha" }));

// 4. Run SQL queries & inspect server latency
const res = await db.sql("SELECT id, x, y, label FROM drones WHERE x > 10");
console.log(sqlResultToRecords(res), `(${db.lastExecUs} us)`);

// 5. Inspect & call published WASM modules
for (const mod of await db.listModules()) {
  const meta = await db.getModuleMeta(mod.name);
  console.log(mod.name, meta);
}

// 6. Typed error handling
try {
  await db.dropTable(999999);
} catch (err) {
  if (err instanceof WhiskError) console.error("WhiskDB error:", err.code, err.message);
}

await sub.unsubscribe();
db.close();
```
