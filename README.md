# WhiskDB

A reactive **64 KiB paged in-memory state engine** with co-located WebAssembly execution, direct zero-SQL ABI, isolated SQL frontend, and configurable WAL durability — written in C++23 for Linux `x86_64`.

WhiskDB v0.2.0 eliminates external database engines (zero SQLite) and separates hot-path state mutations from SQL parsing:

- **64 KiB Paged State Engine**: Dual-growing 64 KiB memory pages (`Page`) with 64-byte varlen granules, content-addressed `BlobStore`, and typed in-memory indexes (`UniqueDirect`, `UniqueHash`, `Hash`, `UniqueBTree`, `BTree`).
- **Direct Zero-SQL WASM Functions & Guest SDK v2.1**: Pre-compiled `libwasmtime` modules (Cranelift + SIMD + bulk-memory) with persistent warm instances, epoch interruption, optional fuel metering, and [`include/sdk/whisk_guest.hpp`](include/sdk/whisk_guest.hpp) (`WHISK_TABLE`, `TypedTable`, `load_all<N>().commit()`).
- **Isolated Zero-Dependency SQL Frontend**: Standalone lexer, Pratt parser, index-aware planner, and executor in `src/sql/` supporting DDL (`ALTER TABLE`, `DROP INDEX`), DML, DQL (aggregates, `ORDER BY`, `LIMIT`/`OFFSET`, `DISTINCT`), and `SHOW`/`DESCRIBE`/`EXPLAIN`. Opt-out at compile time with `-DWHISKDB_DISABLE_SQL`.
- **Three Durability Modes**: `strict` (non-blocking actor hold until `fdatasync`), `relaxed` (buffered physical WAL, default), and `ephemeral` (purely in-memory, zero disk I/O), backed by CRC32-verified WAL segments and incremental 64 KiB page snapshots.
- **Single-Port TCP & Binary WebSocket + Live Subscriptions**: One listening port (`8080`) auto-detects raw Binary TCP and RFC 6455 Binary WebSockets (`ws://`), with race-free `TableSnapshot` + `TableDelta` push streams.
- **Full `whisk` CLI/REPL & TypeScript Client**: Scaffold, build, test, and deploy WASM modules (`whisk init/build/test/deploy`), run interactive SQL/admin commands, and connect from Whisk Studio, browsers, Node 22+, Bun, or Deno via [`clients/ts/whiskdb_client.ts`](clients/ts/whiskdb_client.ts).

## Quickstart

```bash
# 1. Install toolchain and dependencies (Ubuntu 24.04+ / Debian 13 x86_64)
./scripts/setup-dev.sh

# 2. Build release binaries
./scripts/macro.sh build-release

# 3. Run the end-to-end demo
bash scripts/demo.sh
```

Or start the server and use the `whisk` CLI directly:

```bash
./build/release/whiskdb --host 127.0.0.1 --port 8080 --data-dir ./data --durability relaxed
./build/release/whisk ping
./build/release/whisk sql "CREATE TABLE users (id U64 PRIMARY KEY AUTO_INCREMENT, name STRING NOT NULL);"
```

See [`examples/`](examples/) for sample C++23 Whisk modules.

### Docker Compose

```bash
docker compose up -d --build
docker compose exec whiskdb whisk ping
docker compose exec whiskdb whisk sql "SHOW TABLES;"
```

## Documentation

Full documentation is in [`docs/`](docs/) (serve locally with `mkdocs serve`):

- [Overview](docs/index.md)
- [End-to-End Tutorial](docs/tutorial.md) — `whiskdb` → `whisk init`/`deploy` → `whisk generate ts` → live subscriptions
- [User Guide](docs/user-guide.md) — `whiskdb` server, `config.toml`, admin auth, durability modes, `whisk` CLI/REPL
- [TypeScript Client API](docs/typescript-client.md) — `clients/ts/whiskdb_client.ts` API reference and WBIN helpers
- [SQL Reference](docs/sql-reference.md) — isolated SQL dialect, types, DDL/DML/DQL, `EXPLAIN`, non-goals
- [Guest SDK v2](docs/guest-sdk-v2.md) — C++23 freestanding SDK (`whisk_guest.hpp`), `whisk.toml`, `whisk init/build/test/deploy`
- [Wire Protocol v2](docs/wire-protocol-v2.md) — single-port TCP/WebSocket framing, WBIN encoding, opcodes (`0x01`–`0x31`), error codes
- [Development](docs/development.md) — v0.2.0 actor architecture, build/test/sanitizer/benchmark commands, repo layout
- [Developer Guide](docs/developer-guide.md) — C++23 coding standards and contribution workflow
- [Changelog](CHANGELOG.md) — release history (`v0.1.0` → `v0.2.0`)

## License

[MIT License](LICENSE)

## Authors

- **Abdullah Al Tamsha**
- **Ibrahim Jamil Karaja**
- **Rashid Alkatheri**
