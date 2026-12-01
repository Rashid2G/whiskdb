# WhiskDB

An in-memory relational database with co-located WebAssembly execution and configurable WAL persistence, written in C++23 for Linux `x86_64`.

WhiskDB pairs an embedded in-memory SQLite3 engine with sandboxed server-side WebAssembly functions (**Whisks**, powered by `libwasmtime`) in the same memory space.

## Features

- **In-Memory SQL**: Embedded SQLite3 with prepared statement caching, authorizer lockdown, and query step-budget protection.
- **Sandboxed WASM Functions (Whisks)**: Pre-compiled `libwasmtime` modules with fuel metering, Guest SDK v2, and automatic per-call `SAVEPOINT` rollback on error or trap.
- **Binary TCP & Clients**: Asio-based TCP server, `whisk` CLI/REPL, and zero-dependency Python & TypeScript clients in [`clients/`](clients/).
- **Configurable Durability**: `strict`, `group_commit`, `relaxed`, and `memory_only` modes backed by CRC32-verified WAL and binary snapshots.

## Quickstart

```bash
# Install toolchain and build
./scripts/setup-dev.sh
./scripts/macro.sh build-release

# Run the end-to-end demo
bash scripts/demo.sh
```

Or run the server and CLI manually:

```bash
./build/release/whiskdb --host 127.0.0.1 --port 8080 --data-dir ./data --durability group_commit
./build/release/whisk ping
./build/release/whisk sql "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT);"
```

See [`examples/`](examples/) for sample Whisk modules.

### Docker

```bash
docker compose up -d --build
docker compose exec whiskdb whisk ping
```

## Documentation

Full documentation is in [`docs/`](docs/) (serve locally with `mkdocs serve`):

- [User Guide](docs/user-guide.md)
- [Wire Protocol](docs/wire-protocol.md)
- [Development](docs/development.md)
- [Developer Guide](docs/developer-guide.md)

## License

[MIT License](LICENSE)

## Authors

- **Abdullah Al Tamsha**
- **Ibrahim Jamil Karaja**
- **Rashid Alkatheri**
