/**
 * Zero-dependency TypeScript TCP client for WhiskDB (wire protocol v0.1.0).
 * Compatible with Node.js (>= 18) and Bun.
 */

import * as fs from "node:fs/promises";
import * as net from "node:net";

export const MAX_PAYLOAD_SIZE = 16 * 1024 * 1024;

export enum Opcode {
  Ping = 0x01,
  SqlQuery = 0x02,
  WhiskPublish = 0x03,
  WhiskCall = 0x04,
  WhiskList = 0x05,
  Logs = 0x06,
  Snapshot = 0x07,
  WhiskDelete = 0x08,
  Stats = 0x09,
}

export enum ErrorCode {
  Ok = 0,
  Unknown = 1,
  Internal = 2,
  InvalidArgument = 3,
  NotImplemented = 4,
  Timeout = 5,
  NotFound = 6,
  KeyNotFound = 7,
  TableDoesNotExist = 8,
  AlreadyExists = 9,
  CorruptedData = 10,
  ChecksumMismatch = 11,
  IoError = 12,
  OutOfMemory = 13,
  ConnectionClosed = 14,
  ConnectionReset = 15,
  PayloadTooLarge = 16,
  ProtocolError = 17,
  UnknownOpcode = 18,
  AccessDenied = 19,
  WasmError = 20,
  WasmTrap = 21,
  WasmFuelExhausted = 22,
  WasmMemoryOutOfBounds = 23,
}

export type SqlValue = null | number | bigint | string | Uint8Array | boolean;

export interface QueryResult {
  columns: string[];
  rows: (null | bigint | number | string | Uint8Array)[][];
  rowsAffected: bigint;
  lastInsertRowid: bigint;
  execUs: bigint;
  isMutation: boolean;
}

export interface ModuleSummary {
  name: string;
  version: bigint;
  sha256: string;
  exportedFuncs: string[];
  updatedAt: bigint;
}

export interface PublishResult {
  moduleName: string;
  version: bigint;
  sha256: string;
  exportedFuncs: string[];
  execUs: bigint;
}

export interface CallResult {
  resultJson: string;
  fuelUsed: bigint;
  execUs: bigint;
}

export interface DeleteResult {
  moduleName: string;
  deleted: boolean;
  execUs: bigint;
}

export interface ServerStats {
  version: string;
  durability: string;
  port: number;
  modules_loaded: number;
  last_lsn: number;
  records_since_checkpoint: number;
  sql_cache: {
    hits: number;
    misses: number;
    size: number;
  };
}

export class WhiskError extends Error {
  constructor(
    public readonly code: ErrorCode,
    public readonly serverMessage: string,
  ) {
    super(`${ErrorCode[code] ?? "Unknown"} (${code}): ${serverMessage}`);
    this.name = "WhiskError";
  }
}

class BufferReader {
  private offset = 0;

  constructor(private readonly buf: Buffer) {}

  get remaining(): number {
    return this.buf.length - this.offset;
  }

  private ensure(n: number): void {
    if (this.remaining < n) {
      throw new WhiskError(
        ErrorCode.ProtocolError,
        `Truncated payload: need ${n} bytes, have ${this.remaining}`,
      );
    }
  }

  readU8(): number {
    this.ensure(1);
    const v = this.buf.readUInt8(this.offset);
    this.offset += 1;
    return v;
  }

  readU32BE(): number {
    this.ensure(4);
    const v = this.buf.readUInt32BE(this.offset);
    this.offset += 4;
    return v;
  }

  readI64BE(): bigint {
    this.ensure(8);
    const v = this.buf.readBigInt64BE(this.offset);
    this.offset += 8;
    return v;
  }

  readU64BE(): bigint {
    this.ensure(8);
    const v = this.buf.readBigUInt64BE(this.offset);
    this.offset += 8;
    return v;
  }

  readU32LE(): number {
    this.ensure(4);
    const v = this.buf.readUInt32LE(this.offset);
    this.offset += 4;
    return v;
  }

  readI64LE(): bigint {
    this.ensure(8);
    const v = this.buf.readBigInt64LE(this.offset);
    this.offset += 8;
    return v;
  }

  readU64LE(): bigint {
    this.ensure(8);
    const v = this.buf.readBigUInt64LE(this.offset);
    this.offset += 8;
    return v;
  }

  readF64LE(): number {
    this.ensure(8);
    const v = this.buf.readDoubleLE(this.offset);
    this.offset += 8;
    return v;
  }

  readBytes(n: number): Buffer {
    this.ensure(n);
    const slice = this.buf.subarray(this.offset, this.offset + n);
    this.offset += n;
    return Buffer.from(slice);
  }

  readStringBE(): string {
    const len = this.readU32BE();
    return this.readBytes(len).toString("utf8");
  }

  readStringLE(): string {
    const len = this.readU32LE();
    return this.readBytes(len).toString("utf8");
  }
}

function encodeStringBE(s: string): Buffer {
  const raw = Buffer.from(s, "utf8");
  const hdr = Buffer.allocUnsafe(4);
  hdr.writeUInt32BE(raw.length, 0);
  return Buffer.concat([hdr, raw]);
}

function encodeValueLE(val: SqlValue): Buffer {
  if (val === null) {
    return Buffer.from([0]);
  }
  if (typeof val === "boolean") {
    const out = Buffer.allocUnsafe(9);
    out.writeUInt8(1, 0);
    out.writeBigInt64LE(val ? 1n : 0n, 1);
    return out;
  }
  if (typeof val === "bigint") {
    const out = Buffer.allocUnsafe(9);
    out.writeUInt8(1, 0);
    out.writeBigInt64LE(val, 1);
    return out;
  }
  if (typeof val === "number") {
    if (Number.isSafeInteger(val)) {
      const out = Buffer.allocUnsafe(9);
      out.writeUInt8(1, 0);
      out.writeBigInt64LE(BigInt(val), 1);
      return out;
    }
    const out = Buffer.allocUnsafe(9);
    out.writeUInt8(2, 0);
    out.writeDoubleLE(val, 1);
    return out;
  }
  if (typeof val === "string") {
    const raw = Buffer.from(val, "utf8");
    const hdr = Buffer.allocUnsafe(5);
    hdr.writeUInt8(3, 0);
    hdr.writeUInt32LE(raw.length, 1);
    return Buffer.concat([hdr, raw]);
  }
  if (val instanceof Uint8Array) {
    const hdr = Buffer.allocUnsafe(5);
    hdr.writeUInt8(4, 0);
    hdr.writeUInt32LE(val.length, 1);
    return Buffer.concat([hdr, Buffer.from(val)]);
  }
  throw new TypeError(`Unsupported SQL value type: ${typeof val}`);
}

function decodeValueLE(r: BufferReader): null | bigint | number | string | Uint8Array {
  const tag = r.readU8();
  switch (tag) {
    case 0:
      return null;
    case 1:
      return r.readI64LE();
    case 2:
      return r.readF64LE();
    case 3:
      return r.readStringLE();
    case 4: {
      const len = r.readU32LE();
      return new Uint8Array(r.readBytes(len));
    }
    default:
      throw new WhiskError(ErrorCode.ProtocolError, `Invalid ValueType tag: ${tag}`);
  }
}

export class WhiskClient {
  private socket: net.Socket | null = null;
  private recvBuffer: Buffer = Buffer.alloc(0);
  private pendingFrames: Buffer[] = [];
  private waiter: ((frame: Buffer) => void) | null = null;
  private waiterReject: ((err: Error) => void) | null = null;
  private closedError: Error | null = null;

  constructor(
    private readonly host = "127.0.0.1",
    private readonly port = 8080,
  ) {}

  async connect(): Promise<void> {
    if (this.socket) {
      return;
    }
    this.closedError = null;
    await new Promise<void>((resolve, reject) => {
      const sock = net.createConnection({ host: this.host, port: this.port }, () => {
        sock.setNoDelay(true);
        this.socket = sock;
        resolve();
      });
      sock.on("data", (chunk: Buffer) => this.onData(chunk));
      sock.on("error", (err) => this.onCloseError(err));
      sock.on("close", () => this.onCloseError(new WhiskError(ErrorCode.ConnectionClosed, "Socket closed")));
      sock.once("error", reject);
    });
  }

  close(): void {
    if (this.socket) {
      this.socket.destroy();
      this.socket = null;
    }
  }

  private onData(chunk: Buffer): void {
    this.recvBuffer = Buffer.concat([this.recvBuffer, chunk]);
    while (this.recvBuffer.length >= 4) {
      const frameLen = this.recvBuffer.readUInt32BE(0);
      if (frameLen > MAX_PAYLOAD_SIZE) {
        this.onCloseError(new WhiskError(ErrorCode.PayloadTooLarge, "Server response exceeds 16 MiB"));
        return;
      }
      if (this.recvBuffer.length < 4 + frameLen) {
        break;
      }
      const body = this.recvBuffer.subarray(4, 4 + frameLen);
      this.recvBuffer = this.recvBuffer.subarray(4 + frameLen);
      if (this.waiter) {
        const resolve = this.waiter;
        this.waiter = null;
        this.waiterReject = null;
        resolve(Buffer.from(body));
      } else {
        this.pendingFrames.push(Buffer.from(body));
      }
    }
  }

  private onCloseError(err: Error): void {
    if (!this.closedError) {
      this.closedError = err;
    }
    if (this.waiterReject) {
      const reject = this.waiterReject;
      this.waiter = null;
      this.waiterReject = null;
      reject(err);
    }
  }

  private nextFrame(): Promise<Buffer> {
    if (this.pendingFrames.length > 0) {
      return Promise.resolve(this.pendingFrames.shift()!);
    }
    if (this.closedError) {
      return Promise.reject(this.closedError);
    }
    return new Promise<Buffer>((resolve, reject) => {
      this.waiter = resolve;
      this.waiterReject = reject;
    });
  }

  private async request(opcode: Opcode, payload: Buffer = Buffer.alloc(0)): Promise<{ execUs: bigint; payload: Buffer }> {
    if (!this.socket) {
      await this.connect();
    }
    const bodyLen = 1 + payload.length;
    if (bodyLen > MAX_PAYLOAD_SIZE) {
      throw new WhiskError(ErrorCode.PayloadTooLarge, "Request exceeds 16 MiB");
    }
    const hdr = Buffer.allocUnsafe(5);
    hdr.writeUInt32BE(bodyLen, 0);
    hdr.writeUInt8(opcode, 4);

    await new Promise<void>((resolve, reject) => {
      this.socket!.write(Buffer.concat([hdr, payload]), (err) => (err ? reject(err) : resolve()));
    });

    const resp = await this.nextFrame();
    if (resp.length < 10) {
      throw new WhiskError(ErrorCode.ProtocolError, "Truncated response header");
    }
    const status = resp.readUInt16BE(0) as ErrorCode;
    const execUs = resp.readBigUInt64BE(2);
    const respPayload = resp.subarray(10);

    if (status !== ErrorCode.Ok) {
      throw new WhiskError(status, respPayload.toString("utf8"));
    }
    return { execUs, payload: Buffer.from(respPayload) };
  }

  async ping(): Promise<bigint> {
    const { execUs, payload } = await this.request(Opcode.Ping);
    if (payload.toString("utf8") !== "PONG") {
      throw new WhiskError(ErrorCode.ProtocolError, "Unexpected PING payload");
    }
    return execUs;
  }

  async query(sql: string, params: SqlValue[] = []): Promise<QueryResult> {
    const sqlBuf = Buffer.from(sql, "utf8");
    const hdr = Buffer.allocUnsafe(4);
    hdr.writeUInt32LE(sqlBuf.length, 0);
    const cnt = Buffer.allocUnsafe(4);
    cnt.writeUInt32LE(params.length, 0);

    const reqPayload = Buffer.concat([hdr, sqlBuf, cnt, ...params.map(encodeValueLE)]);
    const { payload } = await this.request(Opcode.SqlQuery, reqPayload);
    const r = new BufferReader(payload);

    const ncols = r.readU32LE();
    const columns: string[] = [];
    for (let i = 0; i < ncols; i += 1) {
      columns.push(r.readStringLE());
    }
    const nrows = r.readU32LE();
    const rows: (null | bigint | number | string | Uint8Array)[][] = [];
    for (let i = 0; i < nrows; i += 1) {
      const row: (null | bigint | number | string | Uint8Array)[] = [];
      for (let j = 0; j < ncols; j += 1) {
        row.push(decodeValueLE(r));
      }
      rows.push(row);
    }
    const rowsAffected = r.readU64LE();
    const lastInsertRowid = r.readI64LE();
    const execUs = r.readU64LE();
    const isMutation = r.readU8() !== 0;
    if (r.remaining !== 0) {
      throw new WhiskError(ErrorCode.ProtocolError, "Trailing bytes in QueryResult payload");
    }
    return { columns, rows, rowsAffected, lastInsertRowid, execUs, isMutation };
  }

  async publish(moduleName: string, wasmBytes: Uint8Array | string): Promise<PublishResult> {
    const rawWasm = typeof wasmBytes === "string" ? await fs.readFile(wasmBytes) : Buffer.from(wasmBytes);
    const wasmLen = Buffer.allocUnsafe(4);
    wasmLen.writeUInt32BE(rawWasm.length, 0);
    const reqPayload = Buffer.concat([encodeStringBE(moduleName), wasmLen, rawWasm]);
    const { execUs, payload } = await this.request(Opcode.WhiskPublish, reqPayload);

    const r = new BufferReader(payload);
    const name = r.readStringBE();
    const version = r.readI64BE();
    const sha256 = r.readStringBE();
    const fnCount = r.readU32BE();
    const exportedFuncs: string[] = [];
    for (let i = 0; i < fnCount; i += 1) {
      exportedFuncs.push(r.readStringBE());
    }
    if (r.remaining !== 0) {
      throw new WhiskError(ErrorCode.ProtocolError, "Trailing bytes in WhiskPublishResponse");
    }
    return { moduleName: name, version, sha256, exportedFuncs, execUs };
  }

  async call(moduleName: string, funcName: string, args: Record<string, unknown> | string = "{}"): Promise<CallResult> {
    const argsJson = typeof args === "string" ? args : JSON.stringify(args);
    const reqPayload = Buffer.concat([
      encodeStringBE(moduleName),
      encodeStringBE(funcName),
      encodeStringBE(argsJson),
    ]);
    const { execUs, payload } = await this.request(Opcode.WhiskCall, reqPayload);
    const r = new BufferReader(payload);
    const resultJson = r.readStringBE();
    const fuelUsed = r.readU64BE();
    if (r.remaining !== 0) {
      throw new WhiskError(ErrorCode.ProtocolError, "Trailing bytes in WhiskCallResponse");
    }
    return { resultJson, fuelUsed, execUs };
  }

  async listModules(): Promise<ModuleSummary[]> {
    const { payload } = await this.request(Opcode.WhiskList);
    const r = new BufferReader(payload);
    const count = r.readU32BE();
    const modules: ModuleSummary[] = [];
    for (let i = 0; i < count; i += 1) {
      const name = r.readStringBE();
      const version = r.readI64BE();
      const sha256 = r.readStringBE();
      const fnCount = r.readU32BE();
      const exportedFuncs: string[] = [];
      for (let j = 0; j < fnCount; j += 1) {
        exportedFuncs.push(r.readStringBE());
      }
      const updatedAt = r.readI64BE();
      modules.push({ name, version, sha256, exportedFuncs, updatedAt });
    }
    if (r.remaining !== 0) {
      throw new WhiskError(ErrorCode.ProtocolError, "Trailing bytes in WhiskListResponse");
    }
    return modules;
  }

  async deleteModule(moduleName: string): Promise<DeleteResult> {
    const { execUs, payload } = await this.request(Opcode.WhiskDelete, encodeStringBE(moduleName));
    const r = new BufferReader(payload);
    const name = r.readStringBE();
    const deleted = r.readU8() !== 0;
    if (r.remaining !== 0) {
      throw new WhiskError(ErrorCode.ProtocolError, "Trailing bytes in WhiskDeleteResponse");
    }
    return { moduleName: name, deleted, execUs };
  }

  async logs(limit = 200): Promise<string[]> {
    const clamped = Math.max(1, Math.min(2000, Math.floor(limit)));
    const req = Buffer.allocUnsafe(4);
    req.writeUInt32BE(clamped, 0);
    const { payload } = await this.request(Opcode.Logs, req);
    return payload
      .toString("utf8")
      .split(/\r?\n/)
      .filter((line) => line.length > 0);
  }

  async snapshot(): Promise<string> {
    const { payload } = await this.request(Opcode.Snapshot);
    return payload.toString("utf8");
  }

  async stats(): Promise<ServerStats> {
    const { payload } = await this.request(Opcode.Stats);
    return JSON.parse(payload.toString("utf8")) as ServerStats;
  }
}
