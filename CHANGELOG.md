# Changelog

All notable changes to WhiskDB are documented in this file.

## [0.2.0] - 2026-12-16

### Architecture & Storage Rewrite
- **Replaced SQLite3 with custom 64 KiB paged `Datastore`**: dual-growing 64 KiB `Page` layout (fixed slots upward, 64-byte varlen granules downward), content-addressed `BlobStore`, packed WBIN rows, and typed in-memory indexes (`UniqueDirect`, `UniqueHash`, `Hash`, `UniqueBTree`, `BTree`).
- **Single-writer Engine Actor + single Asio I/O loop**: zero internal locks on the hot path, off-actor Cranelift WASM compilation pool, and non-blocking `strict` durability hold queue (`durable_lsn >= wait_lsn`).
- **Physical WAL & Incremental Snapshots**: CRC32C-verified `TxDiff` physical WAL segments (`strict`, `relaxed`, `ephemeral` durability modes) and content-addressed 64 KiB page/blob snapshots.
- **Isolated Zero-Dependency SQL Frontend (`src/sql/`)**: standalone lexer, Pratt parser, index-aware planner, and executor supporting DDL (`CREATE/ALTER/DROP TABLE`, `CREATE/DROP INDEX`), DML, DQL (aggregates, `ORDER BY`, `LIMIT`/`OFFSET`, `DISTINCT`), `SHOW`/`DESCRIBE`/`EXPLAIN`, and `-DWHISKDB_DISABLE_SQL`.
- **Single-Port Wire Protocol v2 & TypeScript Client**: auto-detected raw Binary TCP and RFC 6455 Binary WebSocket on one port, gapless `TableSnapshot` + `TableDelta` subscriptions, and zero-dependency [`clients/ts/whiskdb_client.ts`](clients/ts/whiskdb_client.ts).
- **Guest SDK v2.1 (`include/sdk/whisk_guest.hpp`)**: 28-byte direct ABI descriptor (`whisk_abi_layout`), schema epoch sync, `WHISK_TABLE` / `TypedTable`, `load_all<N>().commit()`, `WHISK_EXPORT_META`, and `WHISK_TEST`.

### Added
- **Static Admin Token Authentication**: optional `admin_token` (`config.toml`, `--admin-token`, `WHISKDB_ADMIN_TOKEN`) protecting `DropTable`, `WhiskPublish`, `WhiskDelete`, `Snapshot`, and SQL `DROP TABLE` via `Opcode::Auth (0x0B)`, `WhiskClient::Authenticate`, `whisk --token` / `WHISK_TOKEN`, and `WhiskClient.connect(url, { token })`.
- **Caller Identity & Connection Lifecycle Hooks**: `whisk_caller_id() -> u64` (`whisk::CallerId()`) in `WhiskCallContext` plus `WHISK_ON_CONNECT()` (`__on_connect__`) and `WHISK_ON_DISCONNECT()` (`__on_disconnect__`) guest lifecycle exports.
- **Autonomous Scheduled Module Ticks**: `WHISK_TICK()` (`__tick__`) and `whisk::ScheduleTick(interval_ms)` backed by a single Asio timer dispatching `ModuleTick` tasks into the Engine Actor.
- **Per-Module Log Ring Buffer**: 1,000-entry in-memory ring buffer capturing `whisk::Log*` calls, exposed via `Opcode::WhiskLogs (0x25)`, `whisk logs <module> [--limit N] [--json]`, REPL `.logs`, and `WhiskClient.getModuleLogs()`.
- **Memory Breakdown in `whisk stats`**: reports `allocated_pages`, `page_bytes`, `blob_bytes`, `wasm_memory_bytes`, and `wasm_code_bytes` in `EngineStats`, `Stats` wire replies, `whisk stats`, and TypeScript `stats()`.
- **TypeScript Client Codegen (`whisk generate ts`)**: generates strongly typed table/module wrappers from live server `ListSchema` and `WhiskMeta` metadata.
- **Per-Subcommand `--help` & Documentation**: dedicated `--help` output for every `whisk` subcommand, full `whisk.toml` and TypeScript client API docs, and an end-to-end tutorial.

### Removed
- Removed SQLite3 dependency (`libsqlite3`), `clients/python`, and `group_commit` durability mode.

## [0.1.0] - 2026-04-01

- Initial graduation prototype backed by in-memory SQLite3 (`sqlite3_serialize` snapshots, logical SQL WAL, thread-pool workers, JSON TCP protocol, and Python/WASM prototype tooling).
