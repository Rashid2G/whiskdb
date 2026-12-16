# TypeScript Client API (`whiskdb_client.ts`)

WhiskDB v0.2.0 ships a zero-dependency TypeScript client at `clients/ts/whiskdb_client.ts` written using **erasable TypeScript syntax** — it runs directly in Node.js 22+ (`node app.ts`), Bun, Deno, Vite, and browsers over the Binary WebSocket transport (`ws://host:port`).

---

## Connection & Authentication

```ts
import { WhiskClient, WhiskError, ErrorCode } from "./clients/ts/whiskdb_client.ts";

const client = new WhiskClient();
await client.connect("ws://127.0.0.1:8080", { token: process.env.WHISK_TOKEN });
```

| Member | Signature | Description |
|---|---|---|
| `connect` | `connect(url: string, options?: { token?: string }): Promise<void>` | Opens the Binary WebSocket connection and sends `Opcode.Auth` if `options.token` is provided. |
| `authenticate` | `authenticate(token: string): Promise<void>` | Authenticates the session against the server's `admin_token`. |
| `close` | `close(): void` | Closes the WebSocket and rejects pending requests with `ErrorCode.ConnectionClosed`. |
| `connected` | `get connected(): boolean` | Whether the underlying WebSocket is currently open. |
| `lastExecUs` | `get lastExecUs(): number` | Server execution duration (microseconds) of the latest reply. |

---

## Control, Schema & SQL Methods

| Method | Return Type | Notes |
|---|---|---|
| `ping()` | `Promise<number>` | Returns server execution latency in microseconds. |
| `stats()` | `Promise<EngineStats>` | Returns LSNs, counts, durability mode, and memory breakdown (`allocatedPages`, `pageBytes`, `blobBytes`, `wasmMemoryBytes`, `wasmCodeBytes`). |
| `listSchema()` | `Promise<TableSchema[]>` | Lists all tables, column definitions, and indexes. |
| `createTable(name, columns, extraIndexes?)` | `Promise<TableSchema>` | Creates a table and returns its assigned `TableSchema`. |
| `dropTable(tableId)` | `Promise<void>` | Drops a table *(requires admin auth if `admin_token` is set)*. |
| `createIndex(tableId, name, colId, kind)` | `Promise<number>` | Creates a secondary index and returns `indexId`. |
| `dropIndex(tableId, indexId)` | `Promise<void>` | Drops a non-PK index. |
| `alterTableAddColumn(tableId, col, defaultValue?)` | `Promise<TableSchema>` | Adds a column and returns the updated schema. |
| `alterTableDropColumn(tableId, colId)` | `Promise<TableSchema>` | Drops a column and returns the updated schema. |
| `alterTableRenameTable(tableId, newName)` | `Promise<TableSchema>` | Renames a table and returns the updated schema. |
| `alterTableRenameColumn(tableId, colId, newName)` | `Promise<TableSchema>` | Renames a column and returns the updated schema. |
| `snapshot()` | `Promise<bigint>` | Triggers a checkpoint snapshot and WAL prune *(requires admin auth if set)*. |
| `sql(query)` | `Promise<SqlResult>` | Executes SQL (`DROP TABLE` requires admin auth if set). Convert rows with `sqlResultToRecords(res)`. |

---

## Direct Zero-SQL Table CRUD

| Method | Signature | Description |
|---|---|---|
| `tableScan` | `(tableId: number) => Promise<{ rowCount: number; packedWbin: Uint8Array }>` | Scans all rows as packed WBIN bytes. |
| `rowGet` | `(tableId: number, pk: bigint \| number) => Promise<Uint8Array \| null>` | O(1) lookup by primary key. |
| `rowInsert` | `(tableId: number, rowWbin: Uint8Array) => Promise<Uint8Array>` | Inserts one WBIN row and returns the inserted bytes (`autoInc` populated). |
| `rowUpdate` | `(tableId: number, indexId: number, rowWbin: Uint8Array) => Promise<boolean>` | Updates one row matching a unique index. |
| `rowDelete` | `(tableId: number, indexId: number, keyWbin: Uint8Array) => Promise<number>` | Deletes matching row(s) and returns deleted count. |
| `rowsInsertBatch` | `(tableId: number, packedWbin: Uint8Array) => Promise<number>` | Bulk-inserts concatenated WBIN rows. |
| `rowsUpdateBatch` | `(tableId: number, indexId: number, packedWbin: Uint8Array) => Promise<number>` | Bulk-updates concatenated WBIN rows by unique index. |
| `tableClear` | `(tableId: number) => Promise<void>` | Truncates all rows from a table. |

---

## WASM Modules & Logs

| Method | Signature | Description |
|---|---|---|
| `publishModule` | `(name: string, wasmBytes: Uint8Array) => Promise<ModuleInfo>` | Publishes/upgrades a WASM module *(requires admin auth if set)*. |
| `callWhisk` | `(moduleName: string, funcName: string, args?: Uint8Array) => Promise<Uint8Array>` | Invokes a WASM export with WBIN `args` and returns raw result bytes. |
| `listModules` | `() => Promise<ModuleInfo[]>` | Lists deployed modules, versions, digests, and exports. |
| `getModuleMeta` | `(name: string) => Promise<FuncMeta[]>` | Fetches typed function metadata (`WHISK_EXPORT_META`). |
| `getModuleLogs` | `(name: string, limit?: number) => Promise<ModuleLogEntry[]>` | Fetches up to `limit` (`0` = all) recent entries from the module's 1,000-entry log ring buffer. |
| `deleteModule` | `(name: string) => Promise<void>` | Deletes a published module *(requires admin auth if set)*. |

---

## Live Subscriptions

`subscribe` guarantees race-free delivery: the `TableSnapshot` (when `sendInitialSnapshot` is `true`, default) arrives at `snapshotLsn`, followed strictly by `TableDelta` events with `lsn > snapshotLsn`.

```ts
const sub = await client.subscribe("drones", (ev) => {
  if (ev.eventType === PushEventType.TableSnapshot) {
    const rows = decodeRows(schema, ev.rowCount, ev.rows);
  } else {
    const inserted = decodeRows(schema, ev.insertedCount, ev.insertedRows);
    const deleted = decodeRows(schema, ev.deletedCount, ev.deletedRows);
  }
});

await sub.unsubscribe();
```

---

## WBIN Helpers & Constants

- **Constants (`as const`)**: `Opcode`, `PushEventType`, `ColumnType`, `IndexKind`, `DurabilityMode`, `AlterTableOp`, `SqlResultKind`, `LogLevel`, `ErrorCode`, `errorCodeName(code)`.
- **Row Codecs**: `encodeRow(schema, record)`, `encodeRows(schema, records)`, `decodeRow(schema, bytesOrReader)`, `decodeRows(schema, count, packedWbin)`, `encodeKey(colType, value)`, `sqlResultToRecords(result)`.
- **Low-Level Binary Codec**: `WbinWriter` (`writeU8`, `writeBool`, `writeU16`, `writeI32`, `writeU32`, `writeI64`, `writeU64`, `writeF32`, `writeF64`, `writeBytes`, `writeString`, `finish`) and `WbinReader` (`readU8`, `readBool`, `readU16`, `readI32`, `readU32`, `readI64`, `readU64`, `readF32`, `readF64`, `readBytes`, `readString`, `remaining`, `eof`).

---

## Typed Code Generation (`whisk generate ts`)

Generate strongly typed table interfaces, `TypedTableClient` instances, and module RPC wrappers directly from a running server:

```bash
whisk generate ts --out ./generated_client.ts --client-import ./clients/ts/whiskdb_client.ts
```

See the [End-to-End Tutorial](tutorial.md) for a complete runnable walkthrough.
