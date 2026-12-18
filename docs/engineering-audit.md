# WhiskDB Pre-Demo Engineering Hardening Audit (v0.1.0 Archive)

!!! warning "Archived Historical Document (v0.1.0 — SQLite Era)"
    This audit documents the **v0.1.0** prototype prior to the **v0.2.0 rewrite**. References below to SQLite3 (`sqlite3_serialize`, `AuthorizerCallback`, `StatementCache`), `clients/python`, `clients/ts`, and `group_commit` durability are **historical only** and no longer apply to v0.2.0 (which replaced SQLite3 with the 64 KiB paged `Datastore`, isolated zero-dependency SQL frontend, C++ `WhiskClient` + CLI/REPL, and `strict`/`relaxed`/`ephemeral` durability).

**Archived Release:** `v0.1.0`  
**Tracking Issues:** `#79` (Engine Performance & Concurrency), `#80` (Sandbox, Protocol & CLI Hardening), `#81` (Demo-App Enablement, Guest SDK v2 & Clients), `#82` (CI/CD, Licensing & Documentation)

---

## Executive Summary

Prior to the graduation demonstration, we conducted a systematic end-to-end engineering audit across WhiskDB's SQL engine, WebAssembly host runtime, Asio TCP network stack, Guest SDK, CLI tooling, wire protocol, and CI workflows. The audit identified subtle performance bottlenecks, concurrency hazards, SQLite sandbox escape vectors, protocol framing ambiguities, and missing developer/client primitives.

Every finding was addressed with surgical fixes, guarded by new unit, integration, and adversarial regression tests verified under Debug **AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer** (`23/23` CTest suites passing) as well as live **Release** end-to-end tests and benchmarks.

### Headline Quantitative Improvements

| Metric | Before Hardening | After Hardening | Impact |
| :--- | :--- | :--- | :--- |
| **`StatementCache` Hit Rate (`hotpath_inproc` / `hotpath_tcp`)** | `0.00% (cached=0)` | `100.00% (cached=5)` | **Fixed full cache wipe per savepoint** |
| **In-Process Co-Located Whisk Throughput (`hotpath_inproc`)** | `5,910.4 ops/sec` (`p50 163.8 us`) | `7,151.2 ops/sec` (`p50 135.9 us`) | **+21.0% ops/sec** |
| **Sequential In-Memory `INSERT` (`--quick`)** | `113,796.1 ops/sec` (`p50 8.2 us`) | `173,370.3 ops/sec` (`p50 5.3 us`) | **+52.3% ops/sec** |
| **4-Thread Concurrent `INSERT` (`--quick`)** | `65,587.9 ops/sec` (`p50 14.1 us`) | `108,930.2 ops/sec` (`p50 9.4 us`) | **+66.1% ops/sec** |
| **Point `UPDATE` (`--quick`)** | `109,491.8 ops/sec` (`p50 8.8 us`) | `173,329.5 ops/sec` (`p50 5.5 us`) | **+58.3% ops/sec** |
| **8-Client `group_commit` 4-RTT SQL Throughput** | `94.8 ops/sec` (`p99 1,408,131.6 us`) | `229.6 ops/sec` (`p99 35,361.7 us`) | **+142% ops/sec, 39.8× lower p99 tail** |

---

## 1. Engine Performance & Concurrency (`#79`)

### 1.1 `TransactionGuard` Wiping `StatementCache` (`0.00%` -> `100.00%` Hit Rate)
* **Root Cause:** `TransactionGuard::Begin()`, `Commit()`, and `Rollback()` executed `SAVEPOINT whisk_sp_<N>` via `SqlEngine::ExecuteScript()`. Because `ExecuteScript()` was used for general multi-statement DDL scripts, it cleared `statement_cache_->Clear()` on every call—invalidating every prepared SQL statement on every single transactional SQL write and every `CallWhisk` invocation. In `hotpath_inproc`, `sql_cache_hit` measured `0.00% (cached=0)`.
* **Fix:** Added `SqlEngine::ExecuteTransactionControl(std::string_view sql)` guarded by `internal_tx_depth_` (`include/sql/sql_engine.hpp`, `src/sql/sql_engine.cpp`), which runs savepoint control via `sqlite3_exec()` without clearing `statement_cache_`, and updated `TransactionGuard` (`src/sql/transaction_guard.cpp`) to call it.
* **Verification:** `TestSandboxLockdownAndLimits` (`tests/test_sql_engine.cpp`), `TestStatementCacheAcrossWhiskCalls` (`tests/test_whisk_transactions.cpp`), and `whisk_bench --hotpath` (`100.00%` hit rate).

### 1.2 Wasmtime Pooling Allocator & Out-of-Lock Cranelift Compilation
* **Root Cause:** Every `WasmRuntime` instance allocated guest linear memories via demand-paged OS mappings, and `Engine::PublishModule()` ran Cranelift machine-code compilation (`PreparePublish`) while holding `write_mutex_`, blocking concurrent SQL reads and writes during module upload.
* **Fix:**
  * Enabled `wasmtime_pooling_allocation_config_t` in `src/wasm/wasm_runtime.cpp` (32 core instance/memory/table slots, 16 warm slots kept resident up to 2 MiB each, 64 KiB guard pages) under `#ifdef WASMTIME_FEATURE_POOLING_ALLOCATOR`. Verified compatible with ASAN/LSAN.
  * Split module preparation into `ModuleRegistry::CompileAndValidate()` (runs without `write_mutex_`) and `ModuleRegistry::PreparePublishCompiled()` (`include/wasm/module_registry.hpp`, `src/wasm/module_registry.cpp`, `src/engine.cpp`).
  * Consolidated duplicated WAL batch append/commit/auto-checkpoint logic across `PublishModule`, `CallWhiskInternal`, and `DeleteModule` into `Engine::AppendSqlBatchLocked(TransactionGuard&, std::span<const DecodedStatement>)`.

### 1.3 Decoupled Asio Worker Pool & `Server::Stop()` Strand Race Fix
* **Root Cause:** `Server` ran synchronous request handlers (`Engine::Handle`) directly on its 2 Asio I/O threads. Under concurrent load with `group_commit` durability, handlers blocked on `wal_->WaitDurable()` starved Asio event loops (`colocation_sql` 8-client `p99` latency reached `1.408 s`). Additionally, `Server::Stop()` called `session->Close()` directly across threads while I/O handlers could still be accessing `strand_`-owned socket state.
* **Fix:** Added `asio::thread_pool request_pool_` (default 16 worker threads) to `Server` (`include/network/server.hpp`, `src/network/server.cpp`), with per-session bounded FIFO queues (`kMaxPendingRequests = 1024`), read backpressure pause/resume, buffer shrinking after oversized bursts (`> 256 KiB` back to `64 KiB`), and `PostClose()` + synchronous cleanup after all `request_pool_` and `io_context_` threads join.
* **Architectural Trade-off:** Decoupling I/O framing from request execution adds two cross-thread `asio::post` hops per request (`strand -> request_pool_ -> strand`), adding ~22–70 us on single-client uncontended TCP loopback (`colocation_whisk` 1c `p50: 261.1 -> 283.1 us`), while eliminating I/O starvation under concurrency (`colocation_sql` 8c `94.8 -> 229.6 ops/sec`, `p99: 1,408,131.6 -> 35,361.7 us`).

---

## 2. Sandbox, Protocol & CLI Hardening (`#80`)

### 2.1 SQLite Sandbox Lockdown & `sqlite3_serialize()` / `sqlite3_deserialize()` Discovery
* **Root Cause:** `SqlEngine::AuthorizerCallback` protected `_whisk_*` catalog tables against DDL/DML, but still permitted `ATTACH DATABASE`, `DETACH DATABASE`, arbitrary mutating `PRAGMA` statements (e.g. `PRAGMA journal_mode = WAL`, `PRAGMA foreign_keys = OFF`), `VACUUM`, user `BEGIN`/`SAVEPOINT`, and unbounded recursive CTEs. Meanwhile, `Engine::IsTransactionControl()` and `IsReadOnlyQuery()` failed to skip `--` / `/* */` comments and treated all `PRAGMA` statements as read-only.
* **Fix (`include/sql/sql_engine.hpp`, `src/sql/sql_engine.cpp`, `src/engine.cpp`):**
  * Denied `SQLITE_ATTACH`, `SQLITE_DETACH`, `VACUUM`, non-allowlisted `SQLITE_PRAGMA` actions (schema introspection pragmas remain permitted; state-reading pragmas such as `foreign_keys` and `page_count` require `arg2 == nullptr`), and `SQLITE_TRANSACTION`/`SQLITE_SAVEPOINT` whenever `internal_tx_depth_ == 0`.
  * Enabled `SQLITE_DBCONFIG_DEFENSIVE` and configured `sqlite3_limit()` caps (`LENGTH=16 MiB`, `SQL_LENGTH=1 MiB`, `COMPOUND_SELECT=64`, `EXPR_DEPTH=256`).
  * Attached `sqlite3_progress_handler` enforcing `kDefaultMaxSqlSteps = 5,000,000` (`SQLITE_INTERRUPT` -> `ErrorCode::Timeout`) to terminate runaway CTEs.
  * Added comment-skipping SQL keyword parsing (`SkipSqlWhitespaceAndComments`) and removed `PRAGMA` from `IsReadOnlyQuery`.
* **Real-World Finding Caught by ASAN CTest:** Enabling the hardened authorizer immediately exposed an undocumented SQLite internal detail in `5` tests:
  1. `sqlite3_serialize(db, "main", ...)` internally prepares `PRAGMA "main".page_count` (and `BEGIN IMMEDIATE; COMMIT;` on empty DBs), which `AuthorizerCallback` blocked with `SQLITE_AUTH`, causing `sqlite3_serialize()` to return `size = -1` and `SqlEngine::Serialize()` to silently emit empty `0`-byte snapshots.
  2. `sqlite3_deserialize(db, "main", ...)` internally prepares `ATTACH x AS 'main'`, which `AuthorizerCallback` blocked before session pragmas ran.
  * **Resolution:** Introduced an RAII `SqlEngine::ScopedAuthorizerSuspend` guard around both `Serialize()` and `Deserialize()` (with explicit `size < 0` error reporting in `Serialize()` and `ConfigureLimitsAndGuards()` re-applied before the authorizer re-attaches).
* **Verification:** `TestSandboxLockdownAndLimits` (`tests/test_sql_engine.cpp`) and Scenarios 7–8 in `tests/test_wasm_sandbox_safety.cpp` (`sql_sandbox_escape_attack`, `runaway_cte_attack`).

### 2.2 Explicit Wire Framing vs. Heuristic Ambiguity
* **Root Cause:** `Protocol::DecodeRequest` and `Protocol::DecodeResponse` used a fallback heuristic that stripped the first 4 bytes whenever their big-endian value happened to equal `in.size() - 4`, allowing ambiguous deframed payloads to be misinterpreted as length-prefixed frames.
* **Fix (`include/network/protocol.hpp`, `src/network/protocol.cpp`, `src/network/server.cpp`, `src/network/tcp_client.cpp`):** Replaced `DecodeRequest`/`DecodeResponse` with explicit `DecodeRequestBody`/`DecodeRequestFrame` and `DecodeResponseBody`/`DecodeResponseFrame`.
* **Verification:** `test_protocol_framing_edge_cases` (`tests/test_framing_protocol.cpp`).

### 2.3 CLI & Subprocess Safety (`whisk`, `whiskdb`, `whisk build`, `whisk test`)
* **Fixes:**
  * `app/whiskdb.cpp`: Fixed loop index bug (missing `arg_idx` increment after consuming option values), added strict numeric validation (`std::from_chars` rejecting invalid `--port abc` and out-of-range ports), added `--io-threads <n>` and `--version`/`-v`, rejected unknown flags with exit code `2`, and failed cleanly on missing/invalid explicit `--config`.
  * `src/cli/dev_workflow.cpp`: Replaced `/bin/sh`-based `::popen()` with `pipe()` + `fork()` + `execvp()` + `waitpid()` so project paths with spaces require no shell quoting; added `-std=c++23` (also in `tests/wasm_test_helper.hpp` and `app/whisk_bench.cpp`); sanitized `DeriveModuleName` so paths with spaces yield valid `[A-Za-z0-9_-]` module names; fixed raw JSON string interpolation in `InitProject`'s `hello` template using `whisk::JsonGetStrUnescaped` + `buf.append_json_str()`.

---

## 3. Demo Enablement, Guest SDK v2 & Client Libraries (`#81`)

* **Host ABI v2 (`include/wasm/host_abi.hpp`, `src/wasm/host_abi.cpp`):** Added `whisk_now_ms() -> i64`, `whisk_last_insert_rowid() -> i64`, and `whisk_last_error(i32 out_ptr, i32 out_cap) -> i32`.
* **Guest SDK v2 (`include/sdk/whisk_guest.hpp`):**
  * Replaced substring `find()` JSON scanning with a depth-aware top-level object scanner (ignoring matching keys in nested objects and escaped string literals).
  * Added `JsonGetDouble`, `JsonGetBool`, `JsonUnescape` (including `\uXXXX` UTF-8 conversion), `JsonGetStrUnescaped`, `QueryCursor`, `QueryInto`, `NowMs()`, `LastInsertRowId()`, `LastError()`.
  * Fixed `Buf::append_double()` emitting `"-null"` on values `<= -1e18`, increased query/result buffers to `256 KiB`, and made `whisk::Ok()` return error `1` rather than truncating oversized JSON.
* **Module Lifecycle, Test Isolation & Observability:**
  * Partitioned `test_*` exports out of production `exported_funcs` into `CachedModule::test_funcs`, blocked `test_*` calls from production `CallWhisk()`, and exposed `CallWhiskTest()` + `ListModuleTestFuncs()` so `whisk test` runs each `WHISK_TEST` inside its own isolated `MemoryOnly` engine (`src/cli/dev_workflow.cpp`).
  * Added `Opcode::WhiskDelete (0x08)` and `Opcode::Stats (0x09)` across `Protocol`, `whisk_codec`, `Engine`, `WhiskClient`, `whisk` (`delete`, `stats`, `.delete`, `.stats`), plus `.tables`, `--version`, and JSON array output for `whisk --json logs`.
* **Wire Protocol Specification & Clients:** Added `docs/wire-protocol.md`, zero-dependency Python client + live server E2E suite (`clients/python/whiskdb_client.py`, `clients/python/test_whiskdb_client.py`), and zero-dependency TypeScript client (`clients/ts/whiskdb_client.ts`).

---

## 4. CI/CD, Licensing & Versioning Hygiene (`#82`)

* Kept project version accurately at **`0.1.0`** (`CMakeLists.txt`, `--version`, `whisk_bench`, `scripts/demo.sh`), replacing stale `1.0` strings.
* Added MIT `LICENSE` (2026) and removed unused `page_size = 4096` from `config.toml`; bumped `CMakeLists.txt` minimum to `3.25` with `install()` targets.
* Upgraded `.github/workflows/ci.yml` to run real `clang-tidy` on `build/tidy`, `test_whiskdb_client.py`, and `gh-pages` docs deployment on push to `master`/`main`; updated `.github/workflows/performance.yml` with `clang`, Wasmtime caching, and `dev` PR support.
* **Toolchain Transparency Note:** This local development environment uses a Zig/Clang 22 wrapper where `~/.whisk-tools/bin/clang-tidy` is a mock shim (`exit 0`). Real `clang-tidy` static analysis executes in GitHub Actions `ubuntu-24.04`. Locally, all `23/23` CTest suites compiled with **zero warnings** under `-Wall -Wextra -Wpedantic` and passed under Debug **ASAN + UBSAN + LeakSanitizer**.

---

## 5. Before vs. After Release Benchmarks

Measured identically in Release mode (`./scripts/macro.sh build-release`) on the same Linux `x86_64` host before (`1cfdbac`) and after all hardening edits:

### 5.1 Hot-Path & Statement Cache (`whisk_bench --hotpath --clients 1 --iterations 200 --markdown`)

**Before:**
```text
| Mode | Benchmark | Clients | Iterations | Ops/sec | p50 (us) | p95 (us) | p99 (us) | Notes |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| memory_only | hotpath_inproc | 1 | 200 | 5910.4 | 163.8 | 186.8 | 204.2 | sql_cache_hit=0.00% (cached=0) |
| memory_only | hotpath_tcp | 1 | 200 | 3541.6 | 265.6 | 312.2 | 445.7 | sql_cache_hit=0.00% (cached=0) |
```

**After:**
```text
| Mode | Benchmark | Clients | Iterations | Ops/sec | p50 (us) | p95 (us) | p99 (us) | Notes |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| memory_only | hotpath_inproc | 1 | 200 | 7151.2 | 135.9 | 148.6 | 161.3 | sql_cache_hit=100.00% (cached=5) |
| memory_only | hotpath_tcp | 1 | 200 | 3546.0 | 255.7 | 392.7 | 436.4 | sql_cache_hit=100.00% (cached=5) |
```

### 5.2 Co-Location 1 Client (`rtt=0us`, `--colocation --clients 1 --iterations 200 --markdown`)

**Before:**
```text
| Mode | Benchmark | Clients | Iterations | Ops/sec | p50 (us) | p95 (us) | p99 (us) | Notes |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| memory_only | colocation_sql | 1 | 200 | 3022.6 | 324.4 | 352.7 | 384.6 | 4x TCP SQL, rtt=0us |
| memory_only | colocation_whisk | 1 | 200 | 3739.9 | 261.1 | 290.2 | 364.7 | 1.24x faster (rtt=0us) |
```

**After:**
```text
| Mode | Benchmark | Clients | Iterations | Ops/sec | p50 (us) | p95 (us) | p99 (us) | Notes |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| memory_only | colocation_sql | 1 | 200 | 2456.4 | 395.6 | 465.8 | 573.2 | 4x TCP SQL, rtt=0us |
| memory_only | colocation_whisk | 1 | 200 | 3097.9 | 283.1 | 426.9 | 595.4 | 1.26x faster (rtt=0us) |
```

### 5.3 Co-Location 1 Client (`rtt=500us`, `--colocation --clients 1 --iterations 100 --simulated-rtt-us 500 --markdown`)

**Before:**
```text
| Mode | Benchmark | Clients | Iterations | Ops/sec | p50 (us) | p95 (us) | p99 (us) | Notes |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| memory_only | colocation_sql | 1 | 100 | 372.0 | 2686.8 | 2715.2 | 2760.8 | 4x TCP SQL, rtt=500us |
| memory_only | colocation_whisk | 1 | 100 | 1156.0 | 859.5 | 894.3 | 964.7 | 3.11x faster (rtt=500us) |
```

**After:**
```text
| Mode | Benchmark | Clients | Iterations | Ops/sec | p50 (us) | p95 (us) | p99 (us) | Notes |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| memory_only | colocation_sql | 1 | 100 | 356.9 | 2789.1 | 2877.7 | 2975.5 | 4x TCP SQL, rtt=500us |
| memory_only | colocation_whisk | 1 | 100 | 1074.0 | 911.4 | 1023.3 | 1093.6 | 3.01x faster (rtt=500us) |
```

### 5.4 Co-Location 8 Concurrent Clients (`--colocation --clients 8 --iterations 200 --mode group_commit --markdown`)

**Before:**
```text
| Mode | Benchmark | Clients | Iterations | Ops/sec | p50 (us) | p95 (us) | p99 (us) | Notes |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| group_commit | colocation_sql | 8 | 200 | 94.8 | 28830.9 | 34694.4 | 1408131.6 | 4x TCP SQL, rtt=0us |
| group_commit | colocation_whisk | 8 | 200 | 848.1 | 9392.3 | 9602.4 | 9649.4 | 8.94x faster (rtt=0us) |
```

**After:**
```text
| Mode | Benchmark | Clients | Iterations | Ops/sec | p50 (us) | p95 (us) | p99 (us) | Notes |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| group_commit | colocation_sql | 8 | 200 | 229.6 | 34794.4 | 35234.5 | 35361.7 | 4x TCP SQL, rtt=0us |
| group_commit | colocation_whisk | 8 | 200 | 677.5 | 11783.1 | 12021.1 | 12100.4 | 2.95x faster (rtt=0us) |
```

### 5.5 In-Memory SQL Engine Throughput (`--quick --mode memory_only --markdown`)

**Before:**
```text
| Mode | Benchmark | Clients | Iterations | Ops/sec | p50 (us) | p95 (us) | p99 (us) | Notes |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| memory_only | insert_seq | 1 | 2000 | 113796.1 | 8.2 | 8.4 | 14.6 |  |
| memory_only | insert_concur | 4 | 2000 | 65587.9 | 14.1 | 18.6 | 30.9 | 4 threads |
| memory_only | point_read | 1 | 2000 | 492405.1 | 1.9 | 1.9 | 2.0 |  |
| memory_only | update_point | 1 | 2000 | 109491.8 | 8.8 | 10.1 | 16.2 |  |
| memory_only | range_scan | 1 | 500 | 107580.1 | 9.0 | 9.1 | 9.6 | window=50 |
```

**After:**
```text
| Mode | Benchmark | Clients | Iterations | Ops/sec | p50 (us) | p95 (us) | p99 (us) | Notes |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| memory_only | insert_seq | 1 | 2000 | 173370.3 | 5.3 | 5.4 | 10.1 |  |
| memory_only | insert_concur | 4 | 2000 | 108930.2 | 9.4 | 46.2 | 672.5 | 4 threads |
| memory_only | point_read | 1 | 2000 | 466855.8 | 2.0 | 2.0 | 2.1 |  |
| memory_only | update_point | 1 | 2000 | 173329.5 | 5.5 | 6.8 | 11.7 |  |
| memory_only | range_scan | 1 | 500 | 106910.3 | 9.0 | 9.2 | 9.6 | window=50 |
```
