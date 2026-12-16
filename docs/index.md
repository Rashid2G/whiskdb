# WhiskDB v0.2.0 Documentation

**WhiskDB** is a reactive **64 KiB paged in-memory state engine** with co-located WebAssembly execution, an isolated zero-dependency SQL frontend, and configurable WAL persistence — written in C++23 for Linux `x86_64`.

---

## Overview

Traditional architectures separate application logic from database state across a network boundary, adding serialization and round-trip latency to every multi-step operation. WhiskDB v2 co-locates typed 64 KiB paged tables (`Datastore`) and sandboxed WebAssembly modules (**Whisks**, via `libwasmtime`) inside a single-writer Engine Actor:

- **64 KiB Dual-Growing Pages**: Fixed-width row slots grow upward while 64-byte varlen granules grow downward inside each 64 KiB page, with spilled large values stored in a content-addressed `BlobStore`.
- **Direct Zero-SQL WASM ABI & Guest SDK v2.1**: Modules compiled with `include/sdk/whisk_guest.hpp` call host table/index primitives directly over linear memory — zero SQL parsing on the hot path — with persistent warm instances, epoch interruption, optional fuel metering, and atomic rollback on error or trap.
- **Isolated Zero-Dependency SQL Frontend**: Standalone SQL parser, index-aware planner, and executor in `src/sql/` (zero SQLite3) with compile-time opt-out (`-DWHISKDB_DISABLE_SQL`).
- **Three Durability Modes**: `strict`, `relaxed` (default), and `ephemeral`, backed by a CRC32-verified physical WAL and incremental 64 KiB page snapshots.
- **Single-Port TCP & Binary WebSocket**: One port (`8080`) serves both raw Binary TCP clients and RFC 6455 Binary WebSocket clients (`ws://`), including gapless `TableSnapshot` + `TableDelta` live subscriptions.

---

## Quickstart

```bash
# 1. Install dependencies (Ubuntu 24.04+ / Debian 13 x86_64)
./scripts/setup-dev.sh

# 2. Build release binaries
./scripts/macro.sh build-release

# 3. Run the end-to-end demo
bash scripts/demo.sh
```

---

## Guides

- **[End-to-End Tutorial](tutorial.md)** — Start `whiskdb`, scaffold and deploy a WASM module, generate TypeScript bindings, and run live subscriptions.
- **[User Guide](user-guide.md)** — Running `whiskdb`, `config.toml`, admin token auth, durability modes, Docker Compose, and full `whisk` CLI & REPL reference.
- **[TypeScript Client API](typescript-client.md)** — Full API reference for `clients/ts/whiskdb_client.ts`, WBIN helpers, subscriptions, and `whisk generate ts`.
- **[SQL Reference](sql-reference.md)** — Isolated SQL dialect: types, DDL (`ALTER TABLE`, `DROP INDEX`), DML, DQL (aggregates, `ORDER BY`, `LIMIT`/`OFFSET`, `DISTINCT`), `SHOW`/`DESCRIBE`/`EXPLAIN`, and intentional non-goals.
- **[Guest SDK v2](guest-sdk-v2.md)** — Writing freestanding C++23 Whisk modules with `whisk_guest.hpp`, `whisk.toml` manifest schema, lifecycle/tick hooks, caller identity, and sandbox guarantees.
- **[Wire Protocol v2](wire-protocol-v2.md)** — Single-port TCP/WebSocket framing, WBIN primitives & packed rows, all 27 opcodes (`0x01`–`0x31`), push events, and error codes.
- **[Development](development.md)** — v0.2.0 actor architecture, build & test commands, sanitizers, benchmarks, and repository layout.
- **[Developer Guide](developer-guide.md)** — C++23 coding standards, `Result<T>` / `D_ASSERT` conventions, and contributing workflow.
- **[Engineering Audit (v0.1.0 Archive)](engineering-audit.md)** — Historical v0.1.0 SQLite-era hardening audit (archived for reference).
