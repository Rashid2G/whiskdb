# User Guide

This guide covers running the `whiskdb` server, configuring `config.toml` and durability modes, HTTP health checks, TLS termination, Docker Compose, the full `whisk` CLI & REPL reference, and connecting with the C++ `WhiskClient`.

---

## Running the Server (`whiskdb`)

Start the server with defaults from `./config.toml` (if present) or override settings via CLI flags:

```bash
whiskdb [--config <file>] [--data-dir <dir>] [--host <ip>] [--port <n>] [--durability strict|relaxed|ephemeral] [--admin-token <tok>] [-v|--version] [-h|--help]
```

| Flag | Default | Description |
|---|---|---|
| `--config <file>` | `./config.toml` (if present) | Path to TOML config file (fails if an explicit path is missing or invalid). |
| `--data-dir <dir>` | `./data` | Directory for physical WAL segments and incremental snapshots. |
| `--host <ip>` | `0.0.0.0` | TCP/WebSocket bind address. |
| `--port <n>` | `8080` | Single-port TCP/WebSocket listen port (`0`–`65535`; `0` picks an ephemeral port). |
| `--durability <mode>` | `relaxed` | Durability mode: `strict`, `relaxed`, or `ephemeral`. |
| `--admin-token <tok>` | `WHISKDB_ADMIN_TOKEN` / unset | Optional static admin token protecting `DropTable`, `TableClear`, `DropIndex`, `AlterTable`, `WhiskPublish`, `WhiskPut`, `WhiskDelete`, `Snapshot`, writes to `_whisk_modules`, and SQL `DROP TABLE` / `TRUNCATE` / `ALTER TABLE` / `DROP INDEX`. |
| `-v`, `--version` | — | Print server version (`whiskdb 0.2.0`) and exit. |
| `-h`, `--help` | — | Show usage information and exit. |

### Configuration (`config.toml`)

`whiskdb` reads options from a `[config]` table (or top-level keys) in TOML:

```toml
[config]
host = "0.0.0.0"
port = 8080
data_dir = "./data"

# Durability mode: strict | relaxed | ephemeral
durability_mode = "relaxed"

# Snapshot + prune WAL after this many WAL records (0 = disable auto-checkpoint)
checkpoint_wal_records = 100000

# WebAssembly (WASM) execution limits
wasm_max_memory_mb = 64
wasm_max_exec_ms = 5000
wasm_enable_fuel = false
wasm_max_fuel = 100000000

# Optional module/function run logging (disabled by default; zero hot-path overhead when disabled)
# run_log_enabled = false
# run_log_ring_capacity = 4096
# run_log_file = ""

# Optional static admin token (empty/unset disables auth for backwards compatibility)
# admin_token = "change-me"
```

Alternatively, run logging may be configured via a `[run_log]` TOML subtable (`enabled`, `ring_capacity`, `file`).

### Module Run Logging (`RunLogService`)

WhiskDB includes an opt-in, zero-allocation, lock-free SPSC run logging service (`run_log_enabled = false` by default):

- **Zero overhead when disabled**: When `run_log_enabled = false`, no ring buffer or background thread is created.
- **Lock-free hot path**: When enabled, the Engine Actor writes fixed-size records into a pre-allocated power-of-2 SPSC ring buffer (`run_log_ring_capacity`, default `4096`) without locking, allocating, or performing I/O; a dedicated background consumer thread drains entries into an in-memory history ring and optionally appends JSONL lines to `run_log_file`.
- **Recorded fields**: `timestamp_us`, `module`, `func`, `trigger` (`call`, `init`, `update`, `on_connect`, `on_disconnect`, `tick`, `test`), `exec_us`, `outcome` (`Success`, `Failed`, `Terminated`), `error_code`, `session_id`, and `committed_lsn`.
- **Querying**: Inspect recent runs via `whisk runs [module] [--limit N] [--json]`, REPL `.runs [mod] [limit]`, wire opcode `WhiskRunLogs (0x28)`, `WhiskClient::GetRunLogs(...)`, or embedded `Engine::GetRunLogs` / `GetRunLogStats` / `RunLogDroppedCount` / `FlushRunLogs`.

### Durability Modes

| Mode | Disk Sync Strategy | Use Case |
|---|---|---|
| `strict` | Physical WAL + `fdatasync`; Engine Actor stays non-blocking and holds replies/pushes until `durable_lsn >= wait_lsn`. | Financial ledgers and zero-data-loss workloads. |
| `relaxed` *(default)* | Buffered physical WAL write to OS page cache; replies return immediately. | Low-latency writes that survive process crashes. |
| `ephemeral` | Purely in-memory; zero disk I/O and sub-millisecond boot. | Local tests (`whisk test`) and compute benchmarks. |

### HTTP Health Check (`GET /health`) & TLS Termination

- **Built-in HTTP Health Probe**: Plain HTTP `GET /health` (or `GET /`) on the server's listening port returns `200 OK` with JSON status:
  ```json
  {"status":"ok","version":"0.2.0","durability":"relaxed","tables":2,"modules":1,"active_subscriptions":0,"current_lsn":42}
  ```
- **TLS / `wss://` in Production**: WhiskDB speaks plaintext TCP/WebSocket on localhost/VPC. For public or TLS-encrypted deployments, terminate TLS in front of `whiskdb` with Caddy or Nginx (both binary TCP streams and WebSocket `Upgrade` requests pass straight through).

### Running with Docker Compose

Build and run `whiskdb` using `docker-compose.yml` and `Dockerfile`:

```bash
# Build and start the server in the background
docker compose up -d --build

# Run CLI commands against the running container
docker compose exec whiskdb whisk ping
docker compose exec whiskdb whisk sql "CREATE TABLE users (id U64 PRIMARY KEY AUTO_INCREMENT, name STRING NOT NULL);"

# View logs or stop the container
docker compose logs -f whiskdb
docker compose down
```

- **Port**: Exposes `8080` by default (override with `WHISKDB_PORT=9090 docker compose up -d`).
- **Persistence**: Stores WAL segments and snapshots in the `whiskdb_data` Docker volume (`/var/lib/whiskdb/data`).
- **Configuration**: Mounts `./config.toml` read-only at `/etc/whiskdb/config.toml`.

---

## Command-Line Interface (`whisk`)

The `whisk` CLI connects to `whiskdb` over binary TCP and also provides offline local commands (`init`, `build`, `test`) for WASM module development.

### Global Options

| Option | Default | Description |
|---|---|---|
| `--host <ip>` | `WHISK_HOST` / `127.0.0.1` | Server hostname or IP. |
| `--port <n>` | `WHISK_PORT` / `8080` | Server TCP port (`1`–`65535`). |
| `--token <tok>` | `WHISK_TOKEN` / empty | Admin auth token sent via `Opcode::Auth` before executing commands. |
| `--json` | `false` | Emit machine-readable JSON output. |
| `-v`, `--version` | — | Print CLI version (`whisk 0.2.0`) and exit. |
| `-h`, `--help` | — | Show usage information (or pass `--help` after any subcommand for subcommand-specific help). |

### Local Module Development (No Server Required)

| Command | Usage | Description |
|---|---|---|
| `init` | `whisk init <dir> [--template counter\|drones\|physics\|chat] [--force]` | Scaffold a new C++23 Whisk module (`whisk.toml`, `src/module.cpp`, `.gitignore`). |
| `build` | `whisk build [dir_or_cpp] [--debug] [--sdk-include <dir>]` | Compile a Whisk project (or standalone `.cpp`) to `.wasm` and validate exports. |
| `test` | `whisk test [dir] [--sdk-include <dir>]` | Build and run each `WHISK_TEST` in its own isolated ephemeral WhiskDB engine. |

### Build & Deploy

| Command | Usage | Description |
|---|---|---|
| `deploy` | `whisk deploy [dir\|cpp\|wasm] [--name <override>] [--debug] [--sdk-include <dir>]` | Build/validate a local Whisk project, `.cpp`, or `.wasm` and publish it to `whiskdb`. |
| `dev` | `whisk dev [dir\|cpp\|wasm] [--name <override>] [--interval <ms>] [--debug] [--no-logs] [--sdk-include <dir>]` | Watch source files or a `.wasm` file, rebuild/validate and hot-reload on save, and stream new module logs. |

### SQL & Data

| Command | Usage | Description |
|---|---|---|
| `repl` | `whisk` or `whisk repl` | Open the interactive SQL & admin REPL (default when stdin is a TTY). |
| `sql` | `whisk sql "<query>"` or `whisk sql -f <file.sql>` | Execute one or more semicolon-separated SQL statements (including `SHOW SYSTEM TABLES` and queries on `_whisk_modules`). |
| `tables` | `whisk tables [--all]` | List user tables (pass `--all` to include system tables such as `_whisk_modules`). |
| `schema` | `whisk schema [table] [--all]` | Show column definitions and indexes for all tables or one table (including `_whisk_modules`). |
| `scan` | `whisk scan <table> [--limit N]` | Scan a table directly over binary WBIN (`TableScan`, no SQL overhead; supports `_whisk_modules`). |
| `subscribe` | `whisk subscribe <table> [--no-snapshot]` | Stream live `TableSnapshot` and `TableDelta` push events until `Ctrl-C` (supports `_whisk_modules`). |

### WASM Modules

| Command | Usage | Description |
|---|---|---|
| `publish` | `whisk publish <name> <file.wasm>` | Upload or hot-reload a compiled `.wasm` module (`__init__` / `__update__`). |
| `put` | `whisk put <name> <file.wasm> [--create-only\|--update-only] [--expected-version N]` | Directly write/upsert a compiled `.wasm` module with optional preconditions and full detail output. |
| `modules` *(alias `list`)* | `whisk modules` | List published modules, versions, SHA-256 digests, and exported functions. |
| `inspect` *(alias `get`)* | `whisk inspect <module>` | Show full details, lifecycle hooks, memory stats, and typed function signatures for a module. |
| `fetch` *(alias `pull`)* | `whisk fetch <module> [out_path] [--meta] [--force]` | Download a published module's compiled `.wasm` binary (and optional `.meta.json`) locally. |
| `call` | `whisk call <mod> <fn> [args_json \| --hex <hex> \| --bin <file>]` | Invoke an exported Whisk function with typed JSON args (via `WHISK_EXPORT_META`) or raw WBIN (`--hex` / `--bin`). |
| `logs` | `whisk logs <module> [--limit N]` | Fetch recent log entries (`whisk::Log*`) from the module's 1,000-entry ring buffer. |
| `runs` | `whisk runs [module] [--limit N] [--json]` | Fetch recent module/function run metrics from `RunLogService` (when `run_log_enabled = true`). |
| `delete-module` *(alias `delete`)* | `whisk delete-module <name>` | Delete a published WASM module from the server. |

### Server Admin

| Command | Usage | Description |
|---|---|---|
| `ping` | `whisk ping` | Measure server round-trip latency (`PONG (<us> us)`). |
| `stats` | `whisk stats` | Show LSNs, counts, durability mode, and memory breakdown (`allocated_pages`, `page_bytes`, `blob_bytes`, `wasm_memory_bytes`, `wasm_code_bytes`). |
| `snapshot` | `whisk snapshot` | Trigger a manual incremental snapshot checkpoint and WAL prune. |

---

## Interactive REPL

Running `whisk` on an interactive terminal (or `whisk repl`) opens the REPL:

```text
whisk> CREATE TABLE items (id U64 PRIMARY KEY AUTO_INCREMENT, name STRING NOT NULL, price F64);
OK (0 rows affected)
whisk> INSERT INTO items (name, price) VALUES ('Widget', 19.99), ('Gadget', 49.50);
OK (2 rows affected)
whisk> SELECT * FROM items;
+----+--------+-------+
| id | name   | price |
+----+--------+-------+
| 1  | Widget | 19.99 |
| 2  | Gadget | 49.5  |
+----+--------+-------+
whisk> .watch items
```

SQL statements terminate with `;` (multi-line input continues with `-> `). Meta-commands execute immediately:

| Meta-Command | Description |
|---|---|
| `.help` | Show available REPL commands. |
| `.tables` | List all tables. |
| `.schema [table]` | Show schema for all tables or one table. |
| `.indexes <table>` | Show indexes on a table. |
| `.modules` | List published WASM modules. |
| `.inspect <name>` | Show full details, hooks, and typed signatures for a WASM module. |
| `.fetch <name> [out.wasm]` | Download a compiled `.wasm` module (optionally `--meta`, `--force`). |
| `.put <name> <file.wasm>` | Directly write/upsert a compiled `.wasm` module. |
| `.stats` | Show server engine statistics. |
| `.snapshot` | Trigger a database snapshot checkpoint. |
| `.watch <table>` | Stream live decoded table updates (`Ctrl-C` to stop). |
| `.publish <name> <file.wasm>` | Publish a compiled WASM module. |
| `.call <mod> <fn> [args]` | Invoke a WASM function (JSON, `--hex <h>`, or `--bin <f>`). |
| `.logs <mod> [limit]` | Show recent in-memory log entries for a WASM module. |
| `.runs [mod] [limit]` | Show recent module/function run metrics. |
| `.delete <name>` | Delete a published WASM module. |
| `.timing [on\|off]` | Toggle query execution timing display. |
| `.mode [table\|json]` | Switch output format mode between ASCII table and JSON. |
| `.quit` / `.exit` | Exit the REPL. |

---

## C++ Client Quickstart (`WhiskClient`)

Include [`include/client/whisk_client.hpp`](https://github.com/Rashid2G/whiskdb/blob/dev/include/client/whisk_client.hpp) and link `whiskdb_core` to interact with `whiskdb` over raw binary TCP (`WBIN`):

```cpp
#include "client/whisk_client.hpp"
#include "store/wbin.hpp"

database::WhiskClient db;
if (!db.Connect("127.0.0.1", 8080)) return 1;

auto schema = db.CreateTable("drones", {
    {"id", database::ColumnType::U64, false, true, true},
    {"x",  database::ColumnType::F32, false, false, false},
    {"y",  database::ColumnType::F32, false, false, false},
});

std::vector<uint8_t> row;
database::WbinWriter w(row);
w.WriteU64(0);      // autoInc assigns ID
w.WriteF32(12.5f);
w.WriteF32(4.0f);
(void)db.RowInsert(schema->id, row);

auto sql_res = db.ExecuteSql("SELECT * FROM drones;");

// Optional module & observability helpers:
// auto all_tables = db.ListSchema(/*include_system=*/true);
// auto mod_detail = db.GetModule("my_mod", /*include_wasm=*/true);
// auto put_detail = db.PutModule("my_mod", wasm_bytes, {.update_only = true});
// auto run_logs   = db.GetRunLogs("my_mod", /*limit=*/50);

db.Close();
```

See the [End-to-End Tutorial](tutorial.md) and [Wire Protocol v2](wire-protocol-v2.md) documentation for subscriptions, WBIN encoding, and opcodes.
