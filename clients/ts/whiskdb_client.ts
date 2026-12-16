/**
 * WhiskDB v2 TypeScript/Browser Client (Binary WebSocket + WBIN Codec)
 * Zero external dependencies — works directly in browsers (Whisk Studio, live demos),
 * Node.js 22+ (native strip-only TypeScript execution with zero flags), Bun, and Deno
 * over the single WhiskDB binary WebSocket port.
 */

// -----------------------------------------------------------------------------
// Protocol Constants & Types (erasable-syntax compatible for Node 22+ & tsc)
// -----------------------------------------------------------------------------

export const Opcode = {
  // Control & Schema
  Ping:            0x01,
  Stats:           0x02,
  ListSchema:      0x03,
  CreateTable:     0x04,
  DropTable:       0x05,
  CreateIndex:     0x06,
  Snapshot:        0x07,
  SqlQuery:        0x08,
  DropIndex:       0x09,
  AlterTable:      0x0a,
  Auth:            0x0b,

  // Direct Zero-SQL Table CRUD
  TableScan:       0x10,
  RowGet:          0x11,
  RowInsert:       0x12,
  RowUpdate:       0x13,
  RowDelete:       0x14,
  RowsInsertBatch: 0x15,
  RowsUpdateBatch: 0x16,
  TableClear:      0x17,

  // WASM Functions
  WhiskPublish:    0x20,
  WhiskCall:       0x21,
  WhiskList:       0x22,
  WhiskDelete:     0x23,
  WhiskMeta:       0x24,
  WhiskLogs:       0x25,

  // Real-Time Table Subscriptions
  Subscribe:       0x30,
  Unsubscribe:     0x31,
} as const;
export type Opcode = (typeof Opcode)[keyof typeof Opcode];

export const PushEventType = {
  TableDelta:    0x01,
  TableSnapshot: 0x02,
} as const;
export type PushEventType = (typeof PushEventType)[keyof typeof PushEventType];

export const ColumnType = {
  Bool:   1,
  I32:    2,
  I64:    3,
  U32:    4,
  U64:    5,
  F32:    6,
  F64:    7,
  String: 8,
  Bytes:  9,
} as const;
export type ColumnType = (typeof ColumnType)[keyof typeof ColumnType];

export const IndexKind = {
  UniqueDirect: 0,
  UniqueHash:   1,
  Hash:         2,
  UniqueBTree:  3,
  BTree:        4,
} as const;
export type IndexKind = (typeof IndexKind)[keyof typeof IndexKind];

export const DurabilityMode = {
  Strict:    0,
  Relaxed:   1,
  Ephemeral: 2,
} as const;
export type DurabilityMode = (typeof DurabilityMode)[keyof typeof DurabilityMode];

export const AlterTableOp = {
  AddColumn:    1,
  DropColumn:   2,
  RenameTable:  3,
  RenameColumn: 4,
} as const;
export type AlterTableOp = (typeof AlterTableOp)[keyof typeof AlterTableOp];

export const SqlResultKind = {
  Rows:     0,
  Affected: 1,
  Message:  2,
} as const;
export type SqlResultKind = (typeof SqlResultKind)[keyof typeof SqlResultKind];

export const LogLevel = {
  Trace: 0,
  Debug: 1,
  Info:  2,
  Warn:  3,
  Error: 4,
} as const;
export type LogLevel = (typeof LogLevel)[keyof typeof LogLevel];

export const ErrorCode = {
  Ok:                    0,

  // General & Internal
  Unknown:               1,
  Internal:              2,
  InvalidArgument:       3,
  NotImplemented:        4,
  Timeout:               5,

  // Storage & Data
  NotFound:              6,
  KeyNotFound:           7,
  TableDoesNotExist:     8,
  AlreadyExists:         9,
  CorruptedData:         10,
  ChecksumMismatch:      11,
  IoError:               12,
  OutOfMemory:           13,

  // Network & Wire Protocol
  ConnectionClosed:      14,
  ConnectionReset:       15,
  PayloadTooLarge:       16,
  ProtocolError:         17,
  UnknownOpcode:         18,
  AccessDenied:          19,

  // WASM Runtime
  WasmError:             20,
  WasmTrap:              21,
  WasmFuelExhausted:     22,
  WasmMemoryOutOfBounds: 23,
} as const;
export type ErrorCode = (typeof ErrorCode)[keyof typeof ErrorCode];

const ERROR_CODE_NAMES: Readonly<Record<number, string>> = Object.fromEntries(
  Object.entries(ErrorCode).map(([name, code]) => [code, name]),
);

export function errorCodeName(code: ErrorCode | number): string {
  return ERROR_CODE_NAMES[code] ?? `Unknown(${code})`;
}

export class WhiskError extends Error {
  public readonly code: ErrorCode;
  public readonly execUs: number;

  constructor(code: ErrorCode, message: string, execUs = 0) {
    super(message);
    this.name = "WhiskError";
    this.code = code;
    this.execUs = execUs;
  }
}

export type WhiskValue = null | boolean | number | bigint | string | Uint8Array;

export interface ColumnDef {
  name: string;
  type: ColumnType;
  nullable?: boolean;
  primaryKey?: boolean;
  autoInc?: boolean;
}

export interface IndexDef {
  id: number;
  name: string;
  colId: number;
  kind: IndexKind;
}

export interface NewIndexDef {
  name: string;
  colId: number;
  kind: IndexKind;
}

export interface TableSchema {
  id: number;
  name: string;
  columns: ColumnDef[];
  indexes: IndexDef[];
}

export interface EngineStats {
  currentLsn: bigint;
  durableLsn: bigint;
  tableCount: number;
  moduleCount: number;
  activeSubscriptions: number;
  durability: DurabilityMode;
  walRecordsSinceCheckpoint: bigint;
  allocatedPages: bigint;
  pageBytes: bigint;
  blobBytes: bigint;
  wasmMemoryBytes: bigint;
  wasmCodeBytes: bigint;
}

export interface ModuleLogEntry {
  timestampMs: bigint;
  level: number;
  message: string;
}

export interface SqlColumn {
  name: string;
  type: ColumnType;
}

export interface SqlResult {
  kind: SqlResultKind;
  affectedRows: bigint;
  message: string;
  columns: SqlColumn[];
  rows: WhiskValue[][];
}

export interface ModuleInfo {
  name: string;
  version: bigint;
  sha256: string;
  updatedAtUs: bigint;
  exportedFuncs: string[];
}

export interface FuncArgMeta {
  name: string;
  type: ColumnType;
}

export interface FuncMeta {
  name: string;
  args: FuncArgMeta[];
  returnType: ColumnType | null;
}

export interface TableDeltaEvent {
  eventType: typeof PushEventType.TableDelta;
  lsn: bigint;
  tableId: number;
  truncated: boolean;
  insertedCount: number;
  insertedRows: Uint8Array;
  deletedCount: number;
  deletedRows: Uint8Array;
}

export interface TableSnapshotEvent {
  eventType: typeof PushEventType.TableSnapshot;
  lsn: bigint;
  tableId: number;
  rowCount: number;
  rows: Uint8Array;
}

export type TablePushEvent = TableDeltaEvent | TableSnapshotEvent;

export interface SubscriptionHandle {
  tableId: number;
  snapshotLsn: bigint;
  unsubscribe: () => Promise<void>;
}

// -----------------------------------------------------------------------------
// WBIN Little-Endian Binary Writer & Bounds-Checked Reader
// -----------------------------------------------------------------------------

const textEncoder = new TextEncoder();
const textDecoder = new TextDecoder();

export class WbinWriter {
  private buf: Uint8Array;
  private view: DataView;
  private pos = 0;

  constructor(initialCap = 256) {
    const cap = Math.max(16, initialCap | 0);
    this.buf = new Uint8Array(cap);
    this.view = new DataView(this.buf.buffer);
  }

  private ensure(n: number): void {
    if (this.pos + n <= this.buf.length) return;
    let next = this.buf.length * 2;
    while (next < this.pos + n) next *= 2;
    const grown = new Uint8Array(next);
    grown.set(this.buf.subarray(0, this.pos));
    this.buf = grown;
    this.view = new DataView(this.buf.buffer);
  }

  writeU8(v: number): this {
    this.ensure(1);
    this.buf[this.pos++] = v & 0xff;
    return this;
  }

  writeBool(v: boolean): this {
    return this.writeU8(v ? 1 : 0);
  }

  writeU16(v: number): this {
    this.ensure(2);
    this.view.setUint16(this.pos, v, true);
    this.pos += 2;
    return this;
  }

  writeI32(v: number): this {
    this.ensure(4);
    this.view.setInt32(this.pos, v, true);
    this.pos += 4;
    return this;
  }

  writeU32(v: number): this {
    this.ensure(4);
    this.view.setUint32(this.pos, v, true);
    this.pos += 4;
    return this;
  }

  writeI64(v: bigint | number): this {
    this.ensure(8);
    this.view.setBigInt64(this.pos, typeof v === "bigint" ? v : BigInt(v), true);
    this.pos += 8;
    return this;
  }

  writeU64(v: bigint | number): this {
    this.ensure(8);
    this.view.setBigUint64(this.pos, typeof v === "bigint" ? v : BigInt(v), true);
    this.pos += 8;
    return this;
  }

  writeF32(v: number): this {
    this.ensure(4);
    this.view.setFloat32(this.pos, v, true);
    this.pos += 4;
    return this;
  }

  writeF64(v: number): this {
    this.ensure(8);
    this.view.setFloat64(this.pos, v, true);
    this.pos += 8;
    return this;
  }

  writeZeroes(n: number): this {
    if (n <= 0) return this;
    this.ensure(n);
    this.buf.fill(0, this.pos, this.pos + n);
    this.pos += n;
    return this;
  }

  writeRaw(bytes: Uint8Array): this {
    if (bytes.length === 0) return this;
    this.ensure(bytes.length);
    this.buf.set(bytes, this.pos);
    this.pos += bytes.length;
    return this;
  }

  writeBytes(bytes: Uint8Array): this {
    return this.writeU32(bytes.length).writeRaw(bytes);
  }

  writeString(s: string): this {
    return this.writeBytes(textEncoder.encode(s));
  }

  finish(): Uint8Array {
    return this.buf.slice(0, this.pos);
  }
}

export class WbinReader {
  private readonly buf: Uint8Array;
  private readonly view: DataView;
  public pos = 0;

  constructor(buf: Uint8Array) {
    this.buf = buf;
    this.view = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
  }

  remaining(): number {
    return this.buf.length - this.pos;
  }

  eof(): boolean {
    return this.pos >= this.buf.length;
  }

  private need(n: number): void {
    if (n < 0 || !Number.isFinite(n) || this.pos + n > this.buf.length) {
      throw new RangeError(
        `WBIN buffer underflow: need ${n} bytes at offset ${this.pos}, only ${this.remaining()} remaining`,
      );
    }
  }

  skip(n: number): void {
    this.need(n);
    this.pos += n;
  }

  readRaw(n: number): Uint8Array {
    this.need(n);
    const slice = this.buf.subarray(this.pos, this.pos + n);
    this.pos += n;
    return slice;
  }

  readU8(): number {
    this.need(1);
    return this.buf[this.pos++]!;
  }

  readBool(): boolean {
    return this.readU8() !== 0;
  }

  readU16(): number {
    this.need(2);
    const v = this.view.getUint16(this.pos, true);
    this.pos += 2;
    return v;
  }

  readI32(): number {
    this.need(4);
    const v = this.view.getInt32(this.pos, true);
    this.pos += 4;
    return v;
  }

  readU32(): number {
    this.need(4);
    const v = this.view.getUint32(this.pos, true);
    this.pos += 4;
    return v;
  }

  readI64(): bigint {
    this.need(8);
    const v = this.view.getBigInt64(this.pos, true);
    this.pos += 8;
    return v;
  }

  readU64(): bigint {
    this.need(8);
    const v = this.view.getBigUint64(this.pos, true);
    this.pos += 8;
    return v;
  }

  readF32(): number {
    this.need(4);
    const v = this.view.getFloat32(this.pos, true);
    this.pos += 4;
    return v;
  }

  readF64(): number {
    this.need(8);
    const v = this.view.getFloat64(this.pos, true);
    this.pos += 8;
    return v;
  }

  readBytes(): Uint8Array {
    const len = this.readU32();
    this.need(len);
    const slice = this.buf.subarray(this.pos, this.pos + len);
    this.pos += len;
    return slice;
  }

  readString(): string {
    return textDecoder.decode(this.readBytes());
  }
}

// -----------------------------------------------------------------------------
// Schema-Driven WBIN Row, Key & SQL Helpers
// -----------------------------------------------------------------------------

function isVarLenType(type: ColumnType): boolean {
  return type === ColumnType.String || type === ColumnType.Bytes;
}

function fixedTypeSize(type: ColumnType): number {
  switch (type) {
    case ColumnType.Bool: return 1;
    case ColumnType.I32:
    case ColumnType.U32:
    case ColumnType.F32:  return 4;
    case ColumnType.I64:
    case ColumnType.U64:
    case ColumnType.F64:  return 8;
    default:
      throw new RangeError(`Not a fixed-width ColumnType: ${type}`);
  }
}

function writeWbinPrimitive(w: WbinWriter, type: ColumnType, value: WhiskValue, label = "value"): void {
  if (value === null) {
    throw new TypeError(`Expected non-null ${label} for ColumnType ${type}`);
  }
  switch (type) {
    case ColumnType.Bool:
      if (typeof value === "boolean") w.writeBool(value);
      else if (typeof value === "number") w.writeBool(value !== 0);
      else if (typeof value === "bigint") w.writeBool(value !== 0n);
      else throw new TypeError(`Type mismatch for Bool ${label}`);
      return;
    case ColumnType.I32:
      if (typeof value === "number") w.writeI32(value);
      else if (typeof value === "bigint") w.writeI32(Number(value));
      else throw new TypeError(`Type mismatch for I32 ${label}`);
      return;
    case ColumnType.I64:
      if (typeof value === "bigint") w.writeI64(value);
      else if (typeof value === "number") w.writeI64(BigInt(value));
      else throw new TypeError(`Type mismatch for I64 ${label}`);
      return;
    case ColumnType.U32:
      if (typeof value === "number") w.writeU32(value);
      else if (typeof value === "bigint") w.writeU32(Number(value));
      else throw new TypeError(`Type mismatch for U32 ${label}`);
      return;
    case ColumnType.U64:
      if (typeof value === "bigint") w.writeU64(value);
      else if (typeof value === "number") w.writeU64(BigInt(value));
      else throw new TypeError(`Type mismatch for U64 ${label}`);
      return;
    case ColumnType.F32:
      if (typeof value === "number") w.writeF32(value);
      else if (typeof value === "bigint") w.writeF32(Number(value));
      else throw new TypeError(`Type mismatch for F32 ${label}`);
      return;
    case ColumnType.F64:
      if (typeof value === "number") w.writeF64(value);
      else if (typeof value === "bigint") w.writeF64(Number(value));
      else throw new TypeError(`Type mismatch for F64 ${label}`);
      return;
    case ColumnType.String:
      if (typeof value === "string") w.writeString(value);
      else throw new TypeError(`Type mismatch for String ${label}`);
      return;
    case ColumnType.Bytes:
      if (value instanceof Uint8Array) w.writeBytes(value);
      else throw new TypeError(`Type mismatch for Bytes ${label}`);
      return;
    default:
      throw new RangeError(`Unknown ColumnType: ${type}`);
  }
}

function readWbinPrimitive(r: WbinReader, type: ColumnType): WhiskValue {
  switch (type) {
    case ColumnType.Bool:   return r.readBool();
    case ColumnType.I32:    return r.readI32();
    case ColumnType.I64:    return r.readI64();
    case ColumnType.U32:    return r.readU32();
    case ColumnType.U64:    return r.readU64();
    case ColumnType.F32:    return r.readF32();
    case ColumnType.F64:    return r.readF64();
    case ColumnType.String: return r.readString();
    case ColumnType.Bytes:  return r.readBytes().slice();
    default:
      throw new RangeError(`Unknown ColumnType: ${type}`);
  }
}

export function decodeTableSchema(r: WbinReader): TableSchema {
  const id = r.readU32();
  const name = r.readString();
  const colCount = r.readU16();
  const columns: ColumnDef[] = [];
  for (let i = 0; i < colCount; i++) {
    const cname = r.readString();
    const type = r.readU8() as ColumnType;
    const flags = r.readU8();
    columns.push({
      name: cname,
      type,
      nullable: (flags & 0x01) !== 0,
      primaryKey: (flags & 0x02) !== 0,
      autoInc: (flags & 0x04) !== 0,
    });
  }
  const idxCount = r.readU16();
  const indexes: IndexDef[] = [];
  for (let i = 0; i < idxCount; i++) {
    indexes.push({
      id: r.readU32(),
      name: r.readString(),
      colId: r.readU16(),
      kind: r.readU8() as IndexKind,
    });
  }
  return { id, name, columns, indexes };
}

function encodeRowInto(
  w: WbinWriter,
  schema: TableSchema,
  record: Record<string, WhiskValue> | ReadonlyArray<WhiskValue>,
): void {
  const cols = schema.columns;
  const isArr = Array.isArray(record);
  if (isArr && record.length !== cols.length) {
    throw new RangeError(
      `Column count mismatch for table '${schema.name}': got ${record.length}, expected ${cols.length}`,
    );
  }

  const values: WhiskValue[] = new Array(cols.length);
  const hasNullable = cols.some((c) => Boolean(c.nullable));
  const nullBitmapBytes = hasNullable ? Math.ceil(cols.length / 8) : 0;
  const bitmap = nullBitmapBytes > 0 ? new Uint8Array(nullBitmapBytes) : null;

  for (let i = 0; i < cols.length; i++) {
    const col = cols[i]!;
    const raw: WhiskValue | undefined = isArr
      ? (record as ReadonlyArray<WhiskValue>)[i]
      : (record as Record<string, WhiskValue>)[col.name];

    if (raw === undefined) {
      if (col.autoInc) {
        values[i] = (col.type === ColumnType.I64 || col.type === ColumnType.U64) ? 0n : 0;
      } else if (col.nullable) {
        values[i] = null;
        if (bitmap) bitmap[i >> 3] = (bitmap[i >> 3] ?? 0) | (1 << (i & 7));
      } else {
        throw new TypeError(`Missing value for non-nullable column '${col.name}' in table '${schema.name}'`);
      }
    } else if (raw === null) {
      if (!col.nullable) {
        throw new TypeError(`Column '${col.name}' in table '${schema.name}' is not nullable`);
      }
      values[i] = null;
      if (bitmap) bitmap[i >> 3] = (bitmap[i >> 3] ?? 0) | (1 << (i & 7));
    } else {
      values[i] = raw;
    }
  }

  if (bitmap) w.writeRaw(bitmap);

  for (let i = 0; i < cols.length; i++) {
    const col = cols[i]!;
    const val = values[i] ?? null;
    if (val === null) {
      // Packed WBIN rows preserve zero placeholders for NULL values so StaticLayout offsets remain constant
      if (isVarLenType(col.type)) {
        w.writeU32(0);
      } else {
        w.writeZeroes(fixedTypeSize(col.type));
      }
      continue;
    }
    writeWbinPrimitive(w, col.type, val, `column '${col.name}'`);
  }
}

/**
 * Encodes a single row (object keyed by column name, or positional tuple) into packed WBIN bytes.
 * Omitting an `autoInc` column automatically writes `0` so the server assigns the next ID.
 */
export function encodeRow(
  schema: TableSchema,
  record: Record<string, WhiskValue> | ReadonlyArray<WhiskValue>,
): Uint8Array {
  const w = new WbinWriter();
  encodeRowInto(w, schema, record);
  return w.finish();
}

/**
 * Encodes multiple rows into a single concatenated packed WBIN buffer for `rowsInsertBatch` / `rowsUpdateBatch`.
 */
export function encodeRows(
  schema: TableSchema,
  records: ReadonlyArray<Record<string, WhiskValue> | ReadonlyArray<WhiskValue>>,
): Uint8Array {
  const w = new WbinWriter(Math.max(64, records.length * 32));
  for (let i = 0; i < records.length; i++) {
    encodeRowInto(w, schema, records[i]!);
  }
  return w.finish();
}

/**
 * Decodes a single WBIN row from raw bytes or an advancing `WbinReader` into a column-named record.
 */
export function decodeRow(
  schema: TableSchema,
  bytes: Uint8Array | WbinReader,
): Record<string, WhiskValue> {
  const r = bytes instanceof WbinReader ? bytes : new WbinReader(bytes);
  const cols = schema.columns;
  const hasNullable = cols.some((c) => Boolean(c.nullable));
  const nullBitmapBytes = hasNullable ? Math.ceil(cols.length / 8) : 0;
  const nullBitmap = nullBitmapBytes > 0 ? r.readRaw(nullBitmapBytes) : null;

  const out: Record<string, WhiskValue> = {};
  for (let i = 0; i < cols.length; i++) {
    const col = cols[i]!;
    const isNull = nullBitmap !== null && ((nullBitmap[i >> 3] ?? 0) & (1 << (i & 7))) !== 0;
    if (isNull) {
      if (isVarLenType(col.type)) {
        const len = r.readU32();
        r.skip(len);
      } else {
        r.skip(fixedTypeSize(col.type));
      }
      out[col.name] = null;
      continue;
    }
    out[col.name] = readWbinPrimitive(r, col.type);
  }
  return out;
}

/**
 * Decodes `count` concatenated WBIN rows (from `tableScan`, `TableSnapshotEvent`, or `TableDeltaEvent`).
 */
export function decodeRows(
  schema: TableSchema,
  count: number,
  packedWbin: Uint8Array,
): Record<string, WhiskValue>[] {
  const r = new WbinReader(packedWbin);
  const out: Record<string, WhiskValue>[] = [];
  for (let i = 0; i < count; i++) {
    out.push(decodeRow(schema, r));
  }
  return out;
}

/**
 * Encodes a single typed index key into WBIN bytes (for `rowDelete`).
 */
export function encodeKey(colType: ColumnType, value: WhiskValue): Uint8Array {
  const w = new WbinWriter(16);
  writeWbinPrimitive(w, colType, value, "key");
  return w.finish();
}

/**
 * Converts a `SqlResult` into an array of column-named record objects.
 */
export function sqlResultToRecords(result: SqlResult): Record<string, WhiskValue>[] {
  const cols = result.columns;
  return result.rows.map((row) => {
    const rec: Record<string, WhiskValue> = {};
    for (let c = 0; c < cols.length; c++) {
      rec[cols[c]!.name] = row[c] ?? null;
    }
    return rec;
  });
}

// -----------------------------------------------------------------------------
// WhiskClient (Binary WebSocket Client for All 25 Opcodes + Subscriptions)
// -----------------------------------------------------------------------------

interface RawResponse {
  payload: Uint8Array;
  execUs: number;
  flags: number;
}

interface PendingRequest {
  resolve: (res: RawResponse) => void;
  reject: (err: Error) => void;
  /** Optional synchronous hook executed inside `handleMessage` before Promise microtask resolution. */
  onReply?: ((res: RawResponse) => void) | undefined;
}

export class WhiskClient {
  private ws: WebSocket | null = null;
  private nextReqId = 1;
  private _lastExecUs = 0;
  private pending = new Map<number, PendingRequest>();
  private subscribers = new Map<number, Set<(ev: TablePushEvent) => void>>();
  private inFlightSubscribes = 0;
  private bufferedPushes = new Map<number, TablePushEvent[]>();

  /** Server-side execution latency (microseconds) of the most recent completed response. */
  public get lastExecUs(): number {
    return this._lastExecUs;
  }

  /** Whether the underlying WebSocket is currently open and ready for requests. */
  public get connected(): boolean {
    return this.ws !== null && this.ws.readyState === WebSocket.OPEN;
  }

  async connect(url: string, options?: { token?: string }): Promise<void> {
    return new Promise((resolve, reject) => {
      let settled = false;
      const ws = new WebSocket(url);
      ws.binaryType = "arraybuffer";

      ws.onopen = () => {
        this.ws = ws;
        settled = true;
        if (options?.token) {
          this.authenticate(options.token).then(resolve, (err) => {
            this.close();
            reject(err);
          });
        } else {
          resolve();
        }
      };

      ws.onerror = () => {
        if (!settled) {
          settled = true;
          reject(new WhiskError(ErrorCode.ConnectionClosed, `Failed to connect to ${url}`));
        }
      };

      ws.onclose = () => {
        if (!settled) {
          settled = true;
          reject(new WhiskError(ErrorCode.ConnectionClosed, `Connection closed while connecting to ${url}`));
        }
        const err = new WhiskError(ErrorCode.ConnectionClosed, "Connection closed");
        for (const [, p] of this.pending) p.reject(err);
        this.pending.clear();
        this.subscribers.clear();
        this.bufferedPushes.clear();
        this.ws = null;
      };

      ws.onmessage = (ev) => {
        const data = ev.data;
        if (data instanceof ArrayBuffer) {
          this.handleMessage(new Uint8Array(data));
        } else if (ArrayBuffer.isView(data)) {
          this.handleMessage(new Uint8Array(data.buffer, data.byteOffset, data.byteLength));
        } else if (typeof Blob !== "undefined" && data instanceof Blob) {
          void data.arrayBuffer().then((ab) => this.handleMessage(new Uint8Array(ab)));
        }
      };
    });
  }

  close(): void {
    const err = new WhiskError(ErrorCode.ConnectionClosed, "Connection closed by client");
    for (const [, p] of this.pending) p.reject(err);
    this.pending.clear();
    this.subscribers.clear();
    this.bufferedPushes.clear();
    const ws = this.ws;
    this.ws = null;
    ws?.close();
  }

  private handleMessage(body: Uint8Array): void {
    if (body.length < 4) return;
    const dv = new DataView(body.buffer, body.byteOffset, body.byteLength);
    const reqId = dv.getUint32(0, false); // Big-Endian req_id

    if (reqId === 0) {
      // Server PushFrame: [req_id=0 (4B BE)][event(1B)][lsn(8B LE)][table_id(4B LE)][flags(1B)][payload]
      if (body.length < 18) return;
      const eventType = body[4]! as PushEventType;
      const lsn = dv.getBigUint64(5, true);
      const tableId = dv.getUint32(13, true);
      const payload = body.subarray(18);
      const r = new WbinReader(payload);

      let event: TablePushEvent;
      try {
        if (eventType === PushEventType.TableSnapshot) {
          const rowCount = r.readU32();
          event = {
            eventType: PushEventType.TableSnapshot,
            lsn,
            tableId,
            rowCount,
            rows: payload.subarray(r.pos),
          };
        } else if (eventType === PushEventType.TableDelta) {
          const truncated = r.readBool();
          const insertedCount = r.readU32();
          const insertedRows = r.readBytes();
          const deletedCount = r.readU32();
          const deletedRows = r.readBytes();
          event = {
            eventType: PushEventType.TableDelta,
            lsn,
            tableId,
            truncated,
            insertedCount,
            insertedRows,
            deletedCount,
            deletedRows,
          };
        } else {
          return;
        }
      } catch {
        return;
      }

      const handlers = this.subscribers.get(tableId);
      if (handlers && handlers.size > 0) {
        for (const fn of handlers) fn(event);
      } else if (this.inFlightSubscribes > 0) {
        // Buffer push arriving before string-based Subscribe reply resolves so zero snapshots/deltas are dropped
        let queue = this.bufferedPushes.get(tableId);
        if (!queue) {
          queue = [];
          this.bufferedPushes.set(tableId, queue);
        }
        queue.push(event);
      }
      return;
    }

    // Response: [req_id(4B BE)][status(2B BE)][exec_us(4B BE)][flags(1B)][payload]
    const waiter = this.pending.get(reqId);
    if (!waiter) return;
    this.pending.delete(reqId);

    if (body.length < 11) {
      waiter.reject(
        new WhiskError(ErrorCode.ProtocolError, `Truncated response frame (${body.length} bytes)`),
      );
      return;
    }

    const status = dv.getUint16(4, false) as ErrorCode;
    const execUs = dv.getUint32(6, false);
    const flags = body[10]!;
    const payload = body.subarray(11);
    this._lastExecUs = execUs;

    if (status !== ErrorCode.Ok) {
      let msg = `WhiskDB error ${errorCodeName(status)} (${status})`;
      if (payload.length >= 4) {
        try {
          const decoded = new WbinReader(payload).readString();
          if (decoded.length > 0) msg = decoded;
        } catch {
          /* fall back to error code label */
        }
      }
      waiter.reject(new WhiskError(status, msg, execUs));
    } else {
      const res: RawResponse = { payload, execUs, flags };
      if (waiter.onReply) {
        try {
          waiter.onReply(res);
        } catch (err) {
          waiter.reject(err instanceof Error ? err : new Error(String(err)));
          return;
        }
      }
      waiter.resolve(res);
    }
  }

  private send(
    opcode: Opcode,
    payload?: Uint8Array,
    onReply?: (res: RawResponse) => void,
  ): Promise<RawResponse> {
    if (!this.ws || this.ws.readyState !== WebSocket.OPEN) {
      return Promise.reject(new WhiskError(ErrorCode.ConnectionClosed, "Not connected"));
    }
    const reqId = this.nextReqId++;
    if (this.nextReqId > 0xffffffff) this.nextReqId = 1;

    const plen = payload ? payload.length : 0;
    const frame = new Uint8Array(5 + plen);
    const dv = new DataView(frame.buffer);
    dv.setUint32(0, reqId, false);
    frame[4] = opcode;
    if (payload && plen > 0) frame.set(payload, 5);

    return new Promise((resolve, reject) => {
      this.pending.set(reqId, { resolve, reject, onReply });
      try {
        this.ws!.send(frame);
      } catch (err) {
        this.pending.delete(reqId);
        reject(err instanceof Error ? err : new Error(String(err)));
      }
    });
  }

  // ---------------------------------------------------------------------------
  // Control & Schema Opcodes (0x01..0x0A)
  // ---------------------------------------------------------------------------

  /** Ping the server and return server-side execution time in microseconds. */
  async ping(): Promise<number> {
    const res = await this.send(Opcode.Ping);
    return res.execUs;
  }

  /** Authenticate this WebSocket session with a static server admin token. */
  async authenticate(token: string): Promise<void> {
    const w = new WbinWriter(8 + token.length).writeString(token);
    await this.send(Opcode.Auth, w.finish());
  }

  async stats(): Promise<EngineStats> {
    const { payload } = await this.send(Opcode.Stats);
    const r = new WbinReader(payload);
    const currentLsn = r.readU64();
    const durableLsn = r.readU64();
    const tableCount = r.readU32();
    const moduleCount = r.readU32();
    const activeSubscriptions = r.readU32();
    const durability = r.readU8() as DurabilityMode;
    const walRecordsSinceCheckpoint = r.readU64();
    let allocatedPages = 0n;
    let pageBytes = 0n;
    let blobBytes = 0n;
    let wasmMemoryBytes = 0n;
    let wasmCodeBytes = 0n;
    if (r.remaining() >= 40) {
      allocatedPages = r.readU64();
      pageBytes = r.readU64();
      blobBytes = r.readU64();
      wasmMemoryBytes = r.readU64();
      wasmCodeBytes = r.readU64();
    }
    return {
      currentLsn,
      durableLsn,
      tableCount,
      moduleCount,
      activeSubscriptions,
      durability,
      walRecordsSinceCheckpoint,
      allocatedPages,
      pageBytes,
      blobBytes,
      wasmMemoryBytes,
      wasmCodeBytes,
    };
  }

  async listSchema(): Promise<TableSchema[]> {
    const { payload } = await this.send(Opcode.ListSchema);
    const r = new WbinReader(payload);
    const cnt = r.readU32();
    const out: TableSchema[] = [];
    for (let i = 0; i < cnt; i++) out.push(decodeTableSchema(r));
    return out;
  }

  async getModuleLogs(name: string, limit = 0): Promise<ModuleLogEntry[]> {
    const w = new WbinWriter(16 + name.length).writeString(name).writeU32(limit >>> 0);
    const { payload } = await this.send(Opcode.WhiskLogs, w.finish());
    const r = new WbinReader(payload);
    const count = r.readU32();
    const out: ModuleLogEntry[] = [];
    for (let i = 0; i < count; i++) {
      out.push({
        timestampMs: r.readI64(),
        level: r.readU8(),
        message: r.readString(),
      });
    }
    return out;
  }

  async createTable(
    name: string,
    columns: ColumnDef[],
    extraIndexes: NewIndexDef[] = [],
  ): Promise<TableSchema> {
    const w = new WbinWriter();
    w.writeString(name).writeU16(columns.length);
    for (const c of columns) {
      let flags = 0;
      if (c.nullable) flags |= 0x01;
      if (c.primaryKey) flags |= 0x02;
      if (c.autoInc) flags |= 0x04;
      w.writeString(c.name).writeU8(c.type).writeU8(flags);
    }
    w.writeU16(extraIndexes.length);
    for (const idx of extraIndexes) {
      w.writeString(idx.name).writeU16(idx.colId).writeU8(idx.kind);
    }
    const { payload } = await this.send(Opcode.CreateTable, w.finish());
    const r = new WbinReader(payload);
    r.readU32(); // table_id prefix
    return decodeTableSchema(r);
  }

  async dropTable(tableId: number): Promise<void> {
    await this.send(Opcode.DropTable, new WbinWriter(4).writeU32(tableId).finish());
  }

  async createIndex(
    tableId: number,
    name: string,
    colId: number,
    kind: IndexKind,
  ): Promise<number> {
    const w = new WbinWriter(32)
      .writeU32(tableId)
      .writeString(name)
      .writeU16(colId)
      .writeU8(kind);
    const { payload } = await this.send(Opcode.CreateIndex, w.finish());
    return new WbinReader(payload).readU32();
  }

  async dropIndex(tableId: number, indexId: number): Promise<void> {
    const w = new WbinWriter(8).writeU32(tableId).writeU32(indexId);
    await this.send(Opcode.DropIndex, w.finish());
  }

  async alterTableAddColumn(
    tableId: number,
    col: ColumnDef,
    defaultValue?: WhiskValue,
  ): Promise<TableSchema> {
    const w = new WbinWriter(64);
    let flags = 0;
    if (col.nullable) flags |= 0x01;
    if (col.primaryKey) flags |= 0x02;
    if (col.autoInc) flags |= 0x04;

    w.writeU32(tableId)
      .writeU8(AlterTableOp.AddColumn)
      .writeString(col.name)
      .writeU8(col.type)
      .writeU8(flags);

    if (defaultValue !== undefined && defaultValue !== null) {
      w.writeU8(1);
      writeWbinPrimitive(w, col.type, defaultValue, `default value for column '${col.name}'`);
    } else {
      w.writeU8(0);
    }

    const { payload } = await this.send(Opcode.AlterTable, w.finish());
    return decodeTableSchema(new WbinReader(payload));
  }

  async alterTableDropColumn(tableId: number, colId: number): Promise<TableSchema> {
    const w = new WbinWriter(8)
      .writeU32(tableId)
      .writeU8(AlterTableOp.DropColumn)
      .writeU16(colId);
    const { payload } = await this.send(Opcode.AlterTable, w.finish());
    return decodeTableSchema(new WbinReader(payload));
  }

  async alterTableRenameTable(tableId: number, newName: string): Promise<TableSchema> {
    const w = new WbinWriter(32)
      .writeU32(tableId)
      .writeU8(AlterTableOp.RenameTable)
      .writeString(newName);
    const { payload } = await this.send(Opcode.AlterTable, w.finish());
    return decodeTableSchema(new WbinReader(payload));
  }

  async alterTableRenameColumn(
    tableId: number,
    colId: number,
    newName: string,
  ): Promise<TableSchema> {
    const w = new WbinWriter(32)
      .writeU32(tableId)
      .writeU8(AlterTableOp.RenameColumn)
      .writeU16(colId)
      .writeString(newName);
    const { payload } = await this.send(Opcode.AlterTable, w.finish());
    return decodeTableSchema(new WbinReader(payload));
  }

  async snapshot(): Promise<bigint> {
    const { payload } = await this.send(Opcode.Snapshot);
    return new WbinReader(payload).readU64();
  }

  async sql(query: string): Promise<SqlResult> {
    const { payload } = await this.send(Opcode.SqlQuery, new WbinWriter().writeString(query).finish());
    const r = new WbinReader(payload);
    const kind = r.readU8() as SqlResultKind;
    const affectedRows = r.readU64();
    const message = r.readString();
    const colCount = r.readU16();
    const columns: SqlColumn[] = [];
    for (let c = 0; c < colCount; c++) {
      const name = r.readString();
      const type = r.readU8() as ColumnType;
      columns.push({ name, type });
    }
    const rowCount = r.readU32();
    const rows: WhiskValue[][] = [];
    for (let i = 0; i < rowCount; i++) {
      const row: WhiskValue[] = new Array(colCount);
      for (let c = 0; c < colCount; c++) {
        const isNull = r.readU8();
        row[c] = isNull !== 0 ? null : readWbinPrimitive(r, columns[c]!.type);
      }
      rows.push(row);
    }
    return { kind, affectedRows, message, columns, rows };
  }

  // ---------------------------------------------------------------------------
  // Direct Zero-SQL Table CRUD Opcodes (0x10..0x17)
  // ---------------------------------------------------------------------------

  async tableScan(tableId: number): Promise<{ rowCount: number; packedWbin: Uint8Array }> {
    const w = new WbinWriter(4).writeU32(tableId);
    const { payload } = await this.send(Opcode.TableScan, w.finish());
    const r = new WbinReader(payload);
    const rowCount = r.readU32();
    return { rowCount, packedWbin: payload.subarray(r.pos) };
  }

  async rowGet(tableId: number, pk: bigint | number): Promise<Uint8Array | null> {
    const w = new WbinWriter(12).writeU32(tableId).writeU64(pk);
    const { payload } = await this.send(Opcode.RowGet, w.finish());
    const r = new WbinReader(payload);
    const found = r.readBool();
    return found ? payload.subarray(r.pos) : null;
  }

  async rowInsert(tableId: number, rowWbin: Uint8Array): Promise<Uint8Array> {
    const w = new WbinWriter(8 + rowWbin.length).writeU32(tableId).writeBytes(rowWbin);
    const { payload } = await this.send(Opcode.RowInsert, w.finish());
    return new WbinReader(payload).readBytes();
  }

  async rowUpdate(tableId: number, indexId: number, rowWbin: Uint8Array): Promise<boolean> {
    const w = new WbinWriter(12 + rowWbin.length)
      .writeU32(tableId)
      .writeU32(indexId)
      .writeBytes(rowWbin);
    const { payload } = await this.send(Opcode.RowUpdate, w.finish());
    return new WbinReader(payload).readBool();
  }

  async rowDelete(tableId: number, indexId: number, keyWbin: Uint8Array): Promise<number> {
    const w = new WbinWriter(12 + keyWbin.length)
      .writeU32(tableId)
      .writeU32(indexId)
      .writeBytes(keyWbin);
    const { payload } = await this.send(Opcode.RowDelete, w.finish());
    return new WbinReader(payload).readU32();
  }

  async rowsInsertBatch(tableId: number, packedWbin: Uint8Array): Promise<number> {
    const w = new WbinWriter(8 + packedWbin.length).writeU32(tableId).writeBytes(packedWbin);
    const { payload } = await this.send(Opcode.RowsInsertBatch, w.finish());
    return new WbinReader(payload).readU32();
  }

  async rowsUpdateBatch(
    tableId: number,
    indexId: number,
    packedWbin: Uint8Array,
  ): Promise<number> {
    const w = new WbinWriter(12 + packedWbin.length)
      .writeU32(tableId)
      .writeU32(indexId)
      .writeBytes(packedWbin);
    const { payload } = await this.send(Opcode.RowsUpdateBatch, w.finish());
    return new WbinReader(payload).readU32();
  }

  async tableClear(tableId: number): Promise<void> {
    await this.send(Opcode.TableClear, new WbinWriter(4).writeU32(tableId).finish());
  }

  // ---------------------------------------------------------------------------
  // WASM Module Opcodes (0x20..0x24)
  // ---------------------------------------------------------------------------

  async publishModule(name: string, wasmBytes: Uint8Array): Promise<ModuleInfo> {
    const w = new WbinWriter(16 + wasmBytes.length).writeString(name).writeBytes(wasmBytes);
    const { payload } = await this.send(Opcode.WhiskPublish, w.finish());
    const r = new WbinReader(payload);
    const modName = r.readString();
    const version = r.readI64();
    const sha256 = r.readString();
    const nfuncs = r.readU32();
    const exportedFuncs: string[] = [];
    for (let i = 0; i < nfuncs; i++) exportedFuncs.push(r.readString());
    return { name: modName, version, sha256, updatedAtUs: 0n, exportedFuncs };
  }

  async callWhisk(
    moduleName: string,
    funcName: string,
    args: Uint8Array = new Uint8Array(0),
  ): Promise<Uint8Array> {
    const w = new WbinWriter(32 + args.length)
      .writeString(moduleName)
      .writeString(funcName)
      .writeBytes(args);
    const { payload } = await this.send(Opcode.WhiskCall, w.finish());
    return payload;
  }

  async listModules(): Promise<ModuleInfo[]> {
    const { payload } = await this.send(Opcode.WhiskList);
    const r = new WbinReader(payload);
    const count = r.readU32();
    const out: ModuleInfo[] = [];
    for (let i = 0; i < count; i++) {
      const name = r.readString();
      const version = r.readI64();
      const sha256 = r.readString();
      const updatedAtUs = r.readI64();
      const nfuncs = r.readU32();
      const exportedFuncs: string[] = [];
      for (let j = 0; j < nfuncs; j++) exportedFuncs.push(r.readString());
      out.push({ name, version, sha256, updatedAtUs, exportedFuncs });
    }
    return out;
  }

  async getModuleLogs(name: string, limit = 0): Promise<ModuleLogEntry[]> {
    const w = new WbinWriter(16 + name.length).writeString(name).writeU32(limit >>> 0);
    const { payload } = await this.send(Opcode.WhiskLogs, w.finish());
    const r = new WbinReader(payload);
    const count = r.readU32();
    const out: ModuleLogEntry[] = [];
    for (let i = 0; i < count; i++) {
      out.push({
        timestampMs: r.readI64(),
        level: r.readU8(),
        message: r.readString(),
      });
    }
    return out;
  }

  async deleteModule(name: string): Promise<void> {
    await this.send(Opcode.WhiskDelete, new WbinWriter().writeString(name).finish());
  }

  async getModuleMeta(name: string): Promise<FuncMeta[]> {
    const { payload } = await this.send(Opcode.WhiskMeta, new WbinWriter().writeString(name).finish());
    const r = new WbinReader(payload);
    const funcCount = r.readU32();
    const out: FuncMeta[] = [];
    for (let i = 0; i < funcCount; i++) {
      const fname = r.readString();
      const nargs = r.readU8();
      const args: FuncArgMeta[] = [];
      for (let j = 0; j < nargs; j++) {
        const aname = r.readString();
        const atype = r.readU8() as ColumnType;
        args.push({ name: aname, type: atype });
      }
      const hasRet = r.readBool();
      const returnType = hasRet ? (r.readU8() as ColumnType) : null;
      out.push({ name: fname, args, returnType });
    }
    return out;
  }

  async getModuleLogs(name: string, limit = 0): Promise<ModuleLogEntry[]> {
    const w = new WbinWriter(16 + name.length).writeString(name).writeU32(limit >>> 0);
    const { payload } = await this.send(Opcode.WhiskLogs, w.finish());
    const r = new WbinReader(payload);
    const count = r.readU32();
    const out: ModuleLogEntry[] = [];
    for (let i = 0; i < count; i++) {
      out.push({
        timestampMs: r.readI64(),
        level: r.readU8(),
        message: r.readString(),
      });
    }
    return out;
  }

  // ---------------------------------------------------------------------------
  // Real-Time Table Subscriptions (0x30..0x31) — Race-Free (Defense-in-Depth)
  // ---------------------------------------------------------------------------

  async subscribe(
    tableNameOrId: string | number,
    onEvent: (ev: TablePushEvent) => void,
    sendInitialSnapshot = true,
  ): Promise<SubscriptionHandle> {
    const w = new WbinWriter();
    w.writeU8(sendInitialSnapshot ? 0x01 : 0x00);

    if (typeof tableNameOrId === "number") {
      // Numeric tableId: attach handler BEFORE sending so pushes can never be missed under any timing.
      const tableId = tableNameOrId;
      w.writeU8(0).writeU32(tableId);

      let set = this.subscribers.get(tableId);
      if (!set) {
        set = new Set();
        this.subscribers.set(tableId, set);
      }
      const alreadySubscribed = set.has(onEvent);
      set.add(onEvent);

      try {
        const { payload } = await this.send(Opcode.Subscribe, w.finish());
        const r = new WbinReader(payload);
        const confirmedId = r.readU32();
        const snapshotLsn = r.readU64();

        return {
          tableId: confirmedId,
          snapshotLsn,
          unsubscribe: () => this.unsubscribe(confirmedId, onEvent),
        };
      } catch (err) {
        if (!alreadySubscribed) {
          const current = this.subscribers.get(tableId);
          current?.delete(onEvent);
          if (current && current.size === 0) this.subscribers.delete(tableId);
        }
        throw err;
      }
    }

    // String tableName:
    // 1. Server guarantees Subscribe Reply arrives BEFORE TableSnapshot.
    // 2. Synchronous `onReply` hook attaches `onEvent` inside `handleMessage` before any next frame or microtask.
    // 3. `inFlightSubscribes` + `bufferedPushes` additionally captures & flushes any early pushes if out-of-order.
    w.writeU8(1).writeString(tableNameOrId);
    this.inFlightSubscribes++;
    let inFlightCleared = false;
    let resolvedTableId = -1;
    let resolvedSnapshotLsn = 0n;

    const releaseInFlight = () => {
      if (inFlightCleared) return;
      inFlightCleared = true;
      this.inFlightSubscribes = Math.max(0, this.inFlightSubscribes - 1);
      if (this.inFlightSubscribes === 0) {
        this.bufferedPushes.clear();
      }
    };

    try {
      await this.send(Opcode.Subscribe, w.finish(), ({ payload }) => {
        const r = new WbinReader(payload);
        resolvedTableId = r.readU32();
        resolvedSnapshotLsn = r.readU64();

        let set = this.subscribers.get(resolvedTableId);
        if (!set) {
          set = new Set();
          this.subscribers.set(resolvedTableId, set);
        }
        set.add(onEvent);

        const queued = this.bufferedPushes.get(resolvedTableId);
        if (queued) this.bufferedPushes.delete(resolvedTableId);
        releaseInFlight();

        if (queued) {
          for (const ev of queued) onEvent(ev);
        }
      });

      return {
        tableId: resolvedTableId,
        snapshotLsn: resolvedSnapshotLsn,
        unsubscribe: () => this.unsubscribe(resolvedTableId, onEvent),
      };
    } finally {
      releaseInFlight();
    }
  }

  async unsubscribe(
    tableId: number,
    onEvent?: (ev: TablePushEvent) => void,
  ): Promise<void> {
    if (onEvent) {
      const set = this.subscribers.get(tableId);
      set?.delete(onEvent);
      if (set && set.size > 0) return;
    }
    this.subscribers.delete(tableId);
    await this.send(Opcode.Unsubscribe, new WbinWriter(4).writeU32(tableId).finish());
  }
}
