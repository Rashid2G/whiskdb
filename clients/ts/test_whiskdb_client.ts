import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import type { ChildProcess } from "node:child_process";
import fs from "node:fs";
import net from "node:net";
import os from "node:os";
import path from "node:path";

import {
  ColumnType,
  DurabilityMode,
  ErrorCode,
  IndexKind,
  PushEventType,
  SqlResultKind,
  WbinWriter,
  WhiskClient,
  WhiskError,
  decodeRow,
  decodeRows,
  encodeKey,
  encodeRow,
  encodeRows,
} from "./whiskdb_client.ts";
import type { TablePushEvent, TableSchema } from "./whiskdb_client.ts";

function parseArgs(argv: string[]): { whiskdbBin: string } {
  let whiskdbBin = "./build/release/whiskdb";
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i]!;
    if (a === "--whiskdb-bin" && i + 1 < argv.length) {
      whiskdbBin = argv[++i]!;
    } else if (a.startsWith("--whiskdb-bin=")) {
      whiskdbBin = a.slice("--whiskdb-bin=".length);
    }
  }
  return { whiskdbBin };
}

function getEphemeralPort(): Promise<number> {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.unref();
    srv.on("error", reject);
    srv.listen(0, "127.0.0.1", () => {
      const addr = srv.address();
      if (!addr || typeof addr === "string") {
        srv.close();
        reject(new Error("Failed to acquire ephemeral port"));
        return;
      }
      const port = addr.port;
      srv.close(() => resolve(port));
    });
  });
}

function sleep(ms: number): Promise<void> {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

async function connectWithRetry(url: string, timeoutMs = 10_000): Promise<WhiskClient> {
  const deadline = Date.now() + timeoutMs;
  let lastErr: unknown = null;
  while (Date.now() < deadline) {
    const cli = new WhiskClient();
    try {
      await cli.connect(url);
      await cli.ping();
      return cli;
    } catch (err) {
      lastErr = err;
      cli.close();
      await sleep(50);
    }
  }
  throw new Error(`Timed out connecting to ${url}: ${String(lastErr)}`);
}

// Minimal valid WASM binary exporting `memory` (1 page) and `ping(i32, i32) -> i32` returning 0.
const MINIMAL_WASM = new Uint8Array([
  0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, // magic + version
  0x01, 0x07, 0x01, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, // type: (i32, i32) -> i32
  0x03, 0x02, 0x01, 0x00, // func 0 -> type 0
  0x05, 0x03, 0x01, 0x00, 0x01, // memory 0: min 1 page
  0x07, 0x11, 0x02, // exports:
  0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, // "memory"
  0x04, 0x70, 0x69, 0x6e, 0x67, 0x00, 0x00, // "ping"
  0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x00, 0x0b, // code: i32.const 0; end
]);

async function main(): Promise<void> {
  const { whiskdbBin } = parseArgs(process.argv.slice(2));
  const resolvedBin = path.resolve(whiskdbBin);
  assert.ok(fs.existsSync(resolvedBin), `whiskdb binary not found at ${resolvedBin}`);

  const port = await getEphemeralPort();
  const dataDir = fs.mkdtempSync(path.join(os.tmpdir(), "whiskdb_ts_e2e_"));
  const wsUrl = `ws://127.0.0.1:${port}`;

  let proc: ChildProcess | null = null;
  let client: WhiskClient | null = null;
  let subClient: WhiskClient | null = null;

  try {
    proc = spawn(
      resolvedBin,
      ["--durability", "strict", "--host", "127.0.0.1", "--port", String(port), "--data-dir", dataDir],
      { stdio: ["ignore", "pipe", "pipe"] },
    );

    client = await connectWithRetry(wsUrl);
    subClient = await connectWithRetry(wsUrl);

    // 1. Ping & Stats
    const pingUs = await client.ping();
    assert.ok(pingUs >= 0);
    const st0 = await client.stats();
    assert.equal(st0.durability, DurabilityMode.Strict);
    assert.equal(st0.tableCount, 0);
    assert.equal(st0.allocatedPages, 0n);
    assert.equal(st0.blobBytes, 0n);

    // 2. CreateTable & ListSchema
    let schema: TableSchema = await client.createTable("items", [
      { name: "id", type: ColumnType.U64, primaryKey: true, autoInc: true },
      { name: "score", type: ColumnType.I64 },
      { name: "payload", type: ColumnType.String },
    ]);
    assert.equal(schema.name, "items");
    assert.equal(schema.columns.length, 3);
    const tid = schema.id;
    const pkIdx = schema.indexes[0]!.id;

    const schemas = await client.listSchema();
    assert.equal(schemas.length, 1);
    assert.equal(schemas[0]!.id, tid);

    // 3. CreateIndex & DropIndex
    const secIdxId = await client.createIndex(tid, "idx_score", 1, IndexKind.BTree);
    assert.ok(secIdxId > 0);
    await client.dropIndex(tid, secIdxId);

    // 4. RowInsert + 10 KiB RowGet + RowUpdate + RowDelete
    const bigPayload = "X".repeat(10 * 1024);
    const ins1Bytes = await client.rowInsert(
      tid,
      encodeRow(schema, { score: 100n, payload: bigPayload }),
    );
    const ins1 = decodeRow(schema, ins1Bytes);
    assert.equal(ins1["id"], 1n);

    const got1 = await client.rowGet(tid, 1n);
    assert.ok(got1 !== null);
    const dec1 = decodeRow(schema, got1);
    assert.equal(dec1["id"], 1n);
    assert.equal(dec1["score"], 100n);
    assert.equal(dec1["payload"], bigPayload);

    const stBlob = await client.stats();
    assert.ok(stBlob.allocatedPages >= 1n);
    assert.equal(stBlob.pageBytes, stBlob.allocatedPages * 65536n);
    assert.ok(stBlob.blobBytes >= BigInt(bigPayload.length));

    const updOk = await client.rowUpdate(
      tid,
      pkIdx,
      encodeRow(schema, { id: 1n, score: 250n, payload: "updated" }),
    );
    assert.equal(updOk, true);

    // 5. RowsInsertBatch + RowsUpdateBatch + TableScan
    const batchCount = await client.rowsInsertBatch(
      tid,
      encodeRows(schema, [
        { score: 10n, payload: "a" },
        { score: 20n, payload: "b" },
      ]),
    );
    assert.equal(batchCount, 2);

    const updBatchCount = await client.rowsUpdateBatch(
      tid,
      pkIdx,
      encodeRows(schema, [
        { id: 2n, score: 11n, payload: "a2" },
        { id: 3n, score: 21n, payload: "b2" },
      ]),
    );
    assert.equal(updBatchCount, 2);

    const scan1 = await client.tableScan(tid);
    assert.equal(scan1.rowCount, 3);
    const scannedRows = decodeRows(schema, scan1.rowCount, scan1.packedWbin);
    assert.equal(scannedRows.length, 3);

    // 6. Subscribe by name AND by id verifying TableSnapshot + decoded TableDelta
    const nameEvents: TablePushEvent[] = [];
    const subByName = await subClient.subscribe("items", (ev) => nameEvents.push(ev), true);
    assert.equal(subByName.tableId, tid);
    await sleep(50);
    assert.ok(nameEvents.length >= 1);
    assert.equal(nameEvents[0]!.eventType, PushEventType.TableSnapshot);
    if (nameEvents[0]!.eventType === PushEventType.TableSnapshot) {
      const snapRows = decodeRows(schema, nameEvents[0]!.rowCount, nameEvents[0]!.rows);
      assert.equal(snapRows.length, 3);
    }

    // Mutate and verify TableDelta
    await client.rowInsert(tid, encodeRow(schema, { score: 300n, payload: "delta_row" }));
    await sleep(50);
    const deltaEv = nameEvents.find((e) => e.eventType === PushEventType.TableDelta);
    assert.ok(deltaEv !== undefined && deltaEv.eventType === PushEventType.TableDelta);
    assert.equal(deltaEv.insertedCount, 1);
    const deltaInserted = decodeRows(schema, deltaEv.insertedCount, deltaEv.insertedRows);
    assert.equal(deltaInserted[0]!["payload"], "delta_row");

    await subByName.unsubscribe();

    // Subscribe by numeric id
    const idEvents: TablePushEvent[] = [];
    const subById = await subClient.subscribe(tid, (ev) => idEvents.push(ev), true);
    await sleep(50);
    assert.ok(idEvents.some((e) => e.eventType === PushEventType.TableSnapshot));
    await subClient.unsubscribe(tid, undefined);
    void subById;

    // 7. RowDelete & TableClear
    const delCnt = await client.rowDelete(tid, pkIdx, encodeKey(ColumnType.U64, 1n));
    assert.equal(delCnt, 1);
    await client.tableClear(tid);
    const scanEmpty = await client.tableScan(tid);
    assert.equal(scanEmpty.rowCount, 0);

    // 8. AlterTable (AddColumn, RenameColumn, DropColumn, RenameTable)
    schema = await client.alterTableAddColumn(tid, { name: "extra", type: ColumnType.I32 }, 42);
    assert.equal(schema.columns.length, 4);
    schema = await client.alterTableRenameColumn(tid, 3, "extra_renamed");
    assert.equal(schema.columns[3]!.name, "extra_renamed");
    schema = await client.alterTableDropColumn(tid, 3);
    assert.equal(schema.columns.length, 3);
    schema = await client.alterTableRenameTable(tid, "items_v2");
    assert.equal(schema.name, "items_v2");

    // 9. SqlQuery
    const sqlRes = await client.sql("SELECT COUNT(*) FROM items_v2");
    assert.equal(sqlRes.kind, SqlResultKind.Rows);
    assert.equal(sqlRes.rows.length, 1);

    // 10. WASM opcodes: WhiskPublish, WhiskList, WhiskMeta, WhiskCall, WhiskDelete
    const modInfo = await client.publishModule("min_mod", MINIMAL_WASM);
    assert.equal(modInfo.name, "min_mod");
    assert.ok(modInfo.exportedFuncs.includes("ping"));

    const mods = await client.listModules();
    assert.equal(mods.length, 1);
    assert.equal(mods[0]!.name, "min_mod");

    const metas = await client.getModuleMeta("min_mod");
    assert.deepEqual(metas, []);

    // Verify WbinWriter produces valid bytes and call zero-arg ping on minimal WASM module
    assert.equal(new WbinWriter(4).writeU32(1).finish().length, 4);
    const callOut = await client.callWhisk("min_mod", "ping", new Uint8Array(0));
    assert.equal(callOut.length, 0);

    const stWasm = await client.stats();
    assert.ok(stWasm.wasmCodeBytes === BigInt(MINIMAL_WASM.length));
    assert.ok(stWasm.wasmMemoryBytes >= 65536n);

    const logs = await client.getModuleLogs("min_mod");
    assert.deepEqual(logs, []);

    await client.deleteModule("min_mod");
    const modsAfter = await client.listModules();
    assert.equal(modsAfter.length, 0);

    // 11. Snapshot & DropTable
    const snapLsn = await client.snapshot();
    assert.ok(snapLsn > 0n);

    await client.dropTable(tid);
    const schemasAfter = await client.listSchema();
    assert.equal(schemasAfter.length, 0);

    // 12. Admin Token Auth E2E
    const authPort = await getEphemeralPort();
    const authProc = spawn(
      resolvedBin,
      [
        "--durability",
        "ephemeral",
        "--host",
        "127.0.0.1",
        "--port",
        String(authPort),
        "--admin-token",
        "ts-secret",
      ],
      { stdio: ["ignore", "pipe", "pipe"] },
    );
    const authUrl = `ws://127.0.0.1:${authPort}`;
    const unauthCli = await connectWithRetry(authUrl);
    const adminCli = new WhiskClient();
    try {
      const authSchema = await unauthCli.createTable("sec", [
        { name: "id", type: ColumnType.U64, primaryKey: true },
      ]);
      await assert.rejects(
        () => unauthCli.dropTable(authSchema.id),
        (e: unknown) => e instanceof WhiskError && e.code === ErrorCode.AccessDenied,
      );
      await assert.rejects(
        () => unauthCli.snapshot(),
        (e: unknown) => e instanceof WhiskError && e.code === ErrorCode.AccessDenied,
      );
      await assert.rejects(
        () => unauthCli.publishModule("m", MINIMAL_WASM),
        (e: unknown) => e instanceof WhiskError && e.code === ErrorCode.AccessDenied,
      );
      await assert.rejects(
        () => unauthCli.sql("DROP TABLE sec;"),
        (e: unknown) => e instanceof WhiskError && e.code === ErrorCode.AccessDenied,
      );

      const badCli = new WhiskClient();
      await assert.rejects(
        () => badCli.connect(authUrl, { token: "wrong" }),
        (e: unknown) => e instanceof WhiskError && e.code === ErrorCode.AccessDenied,
      );
      badCli.close();

      await adminCli.connect(authUrl, { token: "ts-secret" });
      await adminCli.publishModule("m", MINIMAL_WASM);
      await adminCli.deleteModule("m");
      await adminCli.dropTable(authSchema.id);
    } finally {
      adminCli.close();
      unauthCli.close();
      if (authProc.exitCode === null) authProc.kill("SIGTERM");
    }

    console.log("All 27 WhiskDB TypeScript client opcode tests passed!");
  } finally {
    subClient?.close();
    client?.close();
    if (proc && proc.exitCode === null) {
      proc.kill("SIGTERM");
    }
    fs.rmSync(dataDir, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
