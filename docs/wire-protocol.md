# WhiskDB Wire Protocol Specification (v0.1.0)

WhiskDB speaks a binary length-prefixed request/response protocol over TCP (`whiskdb` default port: `8080`). Every request executes synchronously within a persistent TCP connection and returns a framed response in strict FIFO order per connection.

---

## 1. Frame Envelope

Every frame on the wire consists of a **4-byte unsigned big-endian length prefix** followed immediately by the payload body:

```
+-------------------+--------------------------------------+
| length (4B BE)    | body (`length` bytes)                |
+-------------------+--------------------------------------+
```

* `MAX_PAYLOAD_SIZE = 16 * 1024 * 1024` (16 MiB).
* A header advertising `length > MAX_PAYLOAD_SIZE` causes the server to respond with `ErrorCode::PayloadTooLarge (16)` and close the connection once queued responses drain.

---

## 2. Request & Response Headers

### Request Body

```
+---------------+------------------------------------------+
| opcode (1B)   | opcode-specific payload                  |
+---------------+------------------------------------------+
```

### Response Body

```
+-------------------+-------------------+------------------+
| status (2B BE)    | exec_us (8B BE)   | response payload |
+-------------------+-------------------+------------------+
```

* When `status == 0 (ErrorCode::Ok)`, `response payload` holds the opcode-specific binary/text result.
* When `status != 0`, `response payload` is a UTF-8 error message describing the failure.
* `exec_us` is the server-side handler duration in microseconds (`uint64_t`).

---

## 3. Opcodes & Byte Order

> **Important Endianness Note:** Frame headers, response headers, and all Whisk/Logs control payloads (`0x03`, `0x04`, `0x05`, `0x06`, `0x08`) use **Big-Endian (network byte order)**. SQL statement and result-set serialization (`0x02`, backed by `value_codec`) uses **Little-Endian**.

| Opcode | Name | Request Body Format | Response Payload Format | Byte Order |
| :--- | :--- | :--- | :--- | :--- |
| `0x01` | `Ping` | Optional arbitrary bytes | `"PONG"` (or echoed bytes) | Text |
| `0x02` | `SqlQuery` | `EncodedStatement` | `EncodedQueryResult` | **Little-Endian** |
| `0x03` | `WhiskPublish` | `WhiskPublishRequest` | `WhiskPublishResponse` | **Big-Endian** |
| `0x04` | `WhiskCall` | `WhiskCallRequest` | `WhiskCallResponse` | **Big-Endian** |
| `0x05` | `WhiskList` | Empty (`0` bytes) | `WhiskListResponse` | **Big-Endian** |
| `0x06` | `Logs` | Empty or `[u32 BE limit]` | Newline-delimited UTF-8 logs | **Big-Endian** |
| `0x07` | `Snapshot` | Empty (`0` bytes) | UTF-8 text (`"snapshot saved at LSN N"`) | Text |
| `0x08` | `WhiskDelete` | `WhiskDeleteRequest` | `WhiskDeleteResponse` | **Big-Endian** |
| `0x09` | `Stats` | Empty (`0` bytes) | UTF-8 JSON runtime statistics | JSON |

---

## 4. Payload Layouts

### 4.1 SQL Value Encoding (`0x02`, Little-Endian)

Each `Value` starts with a 1-byte `ValueType` tag:

| Tag | Type | Payload |
| :--- | :--- | :--- |
| `0` | `Null` | *(0 bytes)* |
| `1` | `Int64` | `i64` (8 bytes, signed, LE) |
| `2` | `Double` | `f64` (8 bytes, IEEE-754 binary64, LE) |
| `3` | `Text` | `[u32 LE len][UTF-8 bytes]` |
| `4` | `Blob` | `[u32 LE len][raw bytes]` |

#### `SqlQuery` Request (`0x02`, Little-Endian)

```
[u32 LE sql_len][sql UTF-8 bytes][u32 LE param_count][Value_0]...[Value_{n-1}]
```

#### `SqlQuery` Response (`0x02`, Little-Endian)

```
[u32 LE col_count]
  repeat col_count: [u32 LE col_len][col_name UTF-8 bytes]
[u32 LE row_count]
  repeat (row_count * col_count): [Value]   (row-major)
[u64 LE rows_affected]
[i64 LE last_insert_rowid]
[u64 LE exec_us]
[u8 is_mutation]   (0 = read-only, 1 = mutation)
```

---

### 4.2 Whisk Control & Execution (`0x03`–`0x06`, `0x08`, Big-Endian)

`string_be` denotes `[u32 BE byte_len][UTF-8 bytes]`.

#### `WhiskPublish` (`0x03`)

* **Request:**
  ```
  [string_be module_name]    (must be non-empty)
  [u32 BE wasm_len][wasm_bytes]
  ```
* **Response:**
  ```
  [string_be module_name]
  [i64 BE version]
  [string_be sha256]
  [u32 BE fn_count]
    repeat fn_count: [string_be func_name]
  ```
  *(Note: `test_*` exports are excluded from `exported_funcs` in production.)*

#### `WhiskCall` (`0x04`)

* **Request:**
  ```
  [string_be module_name]    (non-empty)
  [string_be func_name]      (non-empty)
  [string_be args_json]
  ```
* **Response:**
  ```
  [string_be result_json]
  [u64 BE fuel_used]
  ```

#### `WhiskList` (`0x05`)

* **Request:** empty (`0` bytes)
* **Response:**
  ```
  [u32 BE module_count]
    repeat module_count:
      [string_be name]
      [i64 BE version]
      [string_be sha256]
      [u32 BE fn_count]
        repeat fn_count: [string_be func_name]
      [i64 BE updated_at_unix_us]
  ```

#### `Logs` (`0x06`)

* **Request:** empty (`0` bytes, defaults to `200`) or `[u32 BE limit]` (clamped to `[1, 2000]`).
* **Response:** UTF-8 newline-delimited server log lines.

#### `WhiskDelete` (`0x08`)

* **Request:**
  ```
  [string_be module_name]    (non-empty)
  ```
* **Response:**
  ```
  [string_be module_name]
  [u8 deleted]               (1 = deleted)
  ```

---

### 4.3 `Snapshot` (`0x07`) and `Stats` (`0x09`)

* **`Snapshot` (`0x07`):** empty request -> UTF-8 string `"snapshot saved at LSN <lsn>"`.
* **`Stats` (`0x09`):** empty request -> UTF-8 JSON object containing:
  ```json
  {
    "version": "0.1.0",
    "durability": "group_commit",
    "port": 8080,
    "modules_loaded": 2,
    "last_lsn": 42,
    "records_since_checkpoint": 42,
    "sql_cache": {
      "hits": 120,
      "misses": 5,
      "size": 5
    }
  }
  ```

---

## 5. Error Codes (`include/errors.hpp`)

| Code | Name | Meaning |
| :--- | :--- | :--- |
| `0` | `Ok` | Success |
| `1` | `Unknown` | Unclassified internal exception |
| `2` | `Internal` | Unexpected internal error |
| `3` | `InvalidArgument` | Invalid client arguments or disallowed SQL statement (e.g. transaction control) |
| `4` | `NotImplemented` | Unsupported opcode or feature |
| `5` | `Timeout` | Query execution exceeded step budget or timeout |
| `6` | `NotFound` | Requested module, function, or file not found |
| `7` | `KeyNotFound` | Key lookup miss |
| `8` | `TableDoesNotExist` | Referenced SQL table does not exist |
| `9` | `AlreadyExists` | Resource already exists |
| `10` | `CorruptedData` | Persisted snapshot/WAL record corrupted |
| `11` | `ChecksumMismatch` | WAL/snapshot CRC32 mismatch |
| `12` | `IoError` | Filesystem/socket I/O failure |
| `13` | `OutOfMemory` | Allocation or buffer capacity exceeded |
| `14` | `ConnectionClosed` | Peer closed socket |
| `15` | `ConnectionReset` | Socket connection reset |
| `16` | `PayloadTooLarge` | Frame or SQL value exceeds configured limit |
| `17` | `ProtocolError` | Malformed wire frame or trailing bytes |
| `18` | `UnknownOpcode` | Unrecognized request opcode byte |
| `19` | `AccessDenied` | Blocked by SQL sandbox authorizer (`ATTACH`, `DETACH`, mutating `PRAGMA`, `VACUUM`, `_whisk_*` mutation) |
| `20` | `WasmError` | WebAssembly validation, compilation, ABI, or guest error |
| `21` | `WasmTrap` | WebAssembly execution trapped |
| `22` | `WasmFuelExhausted` | WebAssembly module exhausted fuel budget |
| `23` | `WasmMemoryOutOfBounds` | Guest memory pointer/length out of linear memory bounds |
