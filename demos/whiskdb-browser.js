/**
 * WhiskDB v2 Browser Client (Zero-Build Plain JS, Binary WebSocket + WBIN Codec)
 * Works directly via <script src="whiskdb-browser.js"> from both file:// and http://.
 * Exposes window.WhiskDB (and module.exports when loaded in Node).
 */
(function (root) {
  "use strict";

  const Opcode = Object.freeze({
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

    // Real-Time Table Subscriptions
    Subscribe:       0x30,
    Unsubscribe:     0x31,
  });

  const PushEventType = Object.freeze({
    TableDelta:    0x01,
    TableSnapshot: 0x02,
  });

  const ColumnType = Object.freeze({
    Bool:   1,
    I32:    2,
    I64:    3,
    U32:    4,
    U64:    5,
    F32:    6,
    F64:    7,
    String: 8,
    Bytes:  9,
  });

  const IndexKind = Object.freeze({
    UniqueDirect: 0,
    UniqueHash:   1,
    Hash:         2,
    UniqueBTree:  3,
    BTree:        4,
  });

  const DurabilityMode = Object.freeze({
    Strict:    0,
    Relaxed:   1,
    Ephemeral: 2,
  });

  const AlterTableOp = Object.freeze({
    AddColumn:    1,
    DropColumn:   2,
    RenameTable:  3,
    RenameColumn: 4,
  });

  const SqlResultKind = Object.freeze({
    Rows:     0,
    Affected: 1,
    Message:  2,
  });

  const ErrorCode = Object.freeze({
    Ok:                    0,
    Unknown:               1,
    Internal:              2,
    InvalidArgument:       3,
    NotImplemented:        4,
    Timeout:               5,
    NotFound:              6,
    KeyNotFound:           7,
    TableDoesNotExist:     8,
    AlreadyExists:         9,
    CorruptedData:         10,
    ChecksumMismatch:      11,
    IoError:               12,
    OutOfMemory:           13,
    ConnectionClosed:      14,
    ConnectionReset:       15,
    PayloadTooLarge:       16,
    ProtocolError:         17,
    UnknownOpcode:         18,
    AccessDenied:          19,
    WasmError:             20,
    WasmTrap:              21,
    WasmFuelExhausted:     22,
    WasmMemoryOutOfBounds: 23,
  });

  const ERROR_CODE_NAMES = Object.fromEntries(
    Object.entries(ErrorCode).map(([name, code]) => [code, name])
  );

  function errorCodeName(code) {
    return ERROR_CODE_NAMES[code] ?? `Unknown(${code})`;
  }

  class WhiskError extends Error {
    constructor(code, message, execUs = 0) {
      super(message);
      this.name = "WhiskError";
      this.code = code;
      this.execUs = execUs;
    }
  }

  const textEncoder = new TextEncoder();
  const textDecoder = new TextDecoder();

  class WbinWriter {
    constructor(initialCap = 256) {
      const cap = Math.max(16, initialCap | 0);
      this.buf = new Uint8Array(cap);
      this.view = new DataView(this.buf.buffer);
      this.pos = 0;
    }

    ensure(n) {
      if (this.pos + n <= this.buf.length) return;
      let next = this.buf.length * 2;
      while (next < this.pos + n) next *= 2;
      const grown = new Uint8Array(next);
      grown.set(this.buf.subarray(0, this.pos));
      this.buf = grown;
      this.view = new DataView(this.buf.buffer);
    }

    writeU8(v) {
      this.ensure(1);
      this.buf[this.pos++] = v & 0xff;
      return this;
    }

    writeBool(v) {
      return this.writeU8(v ? 1 : 0);
    }

    writeU16(v) {
      this.ensure(2);
      this.view.setUint16(this.pos, v, true);
      this.pos += 2;
      return this;
    }

    writeI32(v) {
      this.ensure(4);
      this.view.setInt32(this.pos, v, true);
      this.pos += 4;
      return this;
    }

    writeU32(v) {
      this.ensure(4);
      this.view.setUint32(this.pos, v, true);
      this.pos += 4;
      return this;
    }

    writeI64(v) {
      this.ensure(8);
      this.view.setBigInt64(this.pos, typeof v === "bigint" ? v : BigInt(v), true);
      this.pos += 8;
      return this;
    }

    writeU64(v) {
      this.ensure(8);
      this.view.setBigUint64(this.pos, typeof v === "bigint" ? v : BigInt(v), true);
      this.pos += 8;
      return this;
    }

    writeF32(v) {
      this.ensure(4);
      this.view.setFloat32(this.pos, v, true);
      this.pos += 4;
      return this;
    }

    writeF64(v) {
      this.ensure(8);
      this.view.setFloat64(this.pos, v, true);
      this.pos += 8;
      return this;
    }

    writeZeroes(n) {
      if (n <= 0) return this;
      this.ensure(n);
      this.buf.fill(0, this.pos, this.pos + n);
      this.pos += n;
      return this;
    }

    writeRaw(bytes) {
      if (bytes.length === 0) return this;
      this.ensure(bytes.length);
      this.buf.set(bytes, this.pos);
      this.pos += bytes.length;
      return this;
    }

    writeBytes(bytes) {
      return this.writeU32(bytes.length).writeRaw(bytes);
    }

    writeString(s) {
      return this.writeBytes(textEncoder.encode(s));
    }

    finish() {
      return this.buf.slice(0, this.pos);
    }
  }

  class WbinReader {
    constructor(buf) {
      this.buf = buf;
      this.view = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
      this.pos = 0;
    }

    remaining() {
      return this.buf.length - this.pos;
    }

    eof() {
      return this.pos >= this.buf.length;
    }

    need(n) {
      if (n < 0 || !Number.isFinite(n) || this.pos + n > this.buf.length) {
        throw new RangeError(
          `WBIN buffer underflow: need ${n} bytes at offset ${this.pos}, only ${this.remaining()} remaining`
        );
      }
    }

    skip(n) {
      this.need(n);
      this.pos += n;
    }

    readRaw(n) {
      this.need(n);
      const slice = this.buf.subarray(this.pos, this.pos + n);
      this.pos += n;
      return slice;
    }

    readU8() {
      this.need(1);
      return this.buf[this.pos++];
    }

    readBool() {
      return this.readU8() !== 0;
    }

    readU16() {
      this.need(2);
      const v = this.view.getUint16(this.pos, true);
      this.pos += 2;
      return v;
    }

    readI32() {
      this.need(4);
      const v = this.view.getInt32(this.pos, true);
      this.pos += 4;
      return v;
    }

    readU32() {
      this.need(4);
      const v = this.view.getUint32(this.pos, true);
      this.pos += 4;
      return v;
    }

    readI64() {
      this.need(8);
      const v = this.view.getBigInt64(this.pos, true);
      this.pos += 8;
      return v;
    }

    readU64() {
      this.need(8);
      const v = this.view.getBigUint64(this.pos, true);
      this.pos += 8;
      return v;
    }

    readF32() {
      this.need(4);
      const v = this.view.getFloat32(this.pos, true);
      this.pos += 4;
      return v;
    }

    readF64() {
      this.need(8);
      const v = this.view.getFloat64(this.pos, true);
      this.pos += 8;
      return v;
    }

    readBytes() {
      const len = this.readU32();
      this.need(len);
      const slice = this.buf.subarray(this.pos, this.pos + len);
      this.pos += len;
      return slice;
    }

    readString() {
      return textDecoder.decode(this.readBytes());
    }
  }

  function isVarLenType(type) {
    return type === ColumnType.String || type === ColumnType.Bytes;
  }

  function fixedTypeSize(type) {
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

  function writeWbinPrimitive(w, type, value, label = "value") {
    if (value === null) {
      throw new TypeError(`Expected non-null ${label} for ColumnType ${type}`);
    }
    switch (type) {
      case ColumnType.Bool:
        w.writeBool(typeof value === "bigint" ? value !== 0n : Boolean(value));
        return;
      case ColumnType.I32:
        w.writeI32(typeof value === "bigint" ? Number(value) : value);
        return;
      case ColumnType.I64:
        w.writeI64(typeof value === "bigint" ? value : BigInt(value));
        return;
      case ColumnType.U32:
        w.writeU32(typeof value === "bigint" ? Number(value) : value);
        return;
      case ColumnType.U64:
        w.writeU64(typeof value === "bigint" ? value : BigInt(value));
        return;
      case ColumnType.F32:
        w.writeF32(typeof value === "bigint" ? Number(value) : value);
        return;
      case ColumnType.F64:
        w.writeF64(typeof value === "bigint" ? Number(value) : value);
        return;
      case ColumnType.String:
        w.writeString(value);
        return;
      case ColumnType.Bytes:
        w.writeBytes(value);
        return;
      default:
        throw new RangeError(`Unknown ColumnType: ${type}`);
    }
  }

  function readWbinPrimitive(r, type) {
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

  function decodeTableSchema(r) {
    const id = r.readU32();
    const name = r.readString();
    const colCount = r.readU16();
    const columns = [];
    for (let i = 0; i < colCount; i++) {
      const cname = r.readString();
      const type = r.readU8();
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
    const indexes = [];
    for (let i = 0; i < idxCount; i++) {
      indexes.push({
        id: r.readU32(),
        name: r.readString(),
        colId: r.readU16(),
        kind: r.readU8(),
      });
    }
    return { id, name, columns, indexes };
  }

  function encodeRowInto(w, schema, record) {
    const cols = schema.columns;
    const isArr = Array.isArray(record);
    if (isArr && record.length !== cols.length) {
      throw new RangeError(
        `Column count mismatch for table '${schema.name}': got ${record.length}, expected ${cols.length}`
      );
    }

    const values = new Array(cols.length);
    const hasNullable = cols.some((c) => Boolean(c.nullable));
    const nullBitmapBytes = hasNullable ? Math.ceil(cols.length / 8) : 0;
    const bitmap = nullBitmapBytes > 0 ? new Uint8Array(nullBitmapBytes) : null;

    for (let i = 0; i < cols.length; i++) {
      const col = cols[i];
      const raw = isArr ? record[i] : record[col.name];
      if (raw === undefined) {
        if (col.autoInc) {
          values[i] = (col.type === ColumnType.I64 || col.type === ColumnType.U64) ? 0n : 0;
        } else if (col.nullable) {
          values[i] = null;
          if (bitmap) bitmap[i >> 3] |= 1 << (i & 7);
        } else {
          throw new TypeError(`Missing value for non-nullable column '${col.name}' in table '${schema.name}'`);
        }
      } else if (raw === null) {
        if (!col.nullable) {
          throw new TypeError(`Column '${col.name}' in table '${schema.name}' is not nullable`);
        }
        values[i] = null;
        if (bitmap) bitmap[i >> 3] |= 1 << (i & 7);
      } else {
        values[i] = raw;
      }
    }

    if (bitmap) w.writeRaw(bitmap);

    for (let i = 0; i < cols.length; i++) {
      const col = cols[i];
      const val = values[i] ?? null;
      if (val === null) {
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

  function encodeRow(schema, record) {
    const w = new WbinWriter();
    encodeRowInto(w, schema, record);
    return w.finish();
  }

  function encodeRows(schema, records) {
    const w = new WbinWriter(Math.max(64, records.length * 32));
    for (let i = 0; i < records.length; i++) {
      encodeRowInto(w, schema, records[i]);
    }
    return w.finish();
  }

  function decodeRow(schema, bytes) {
    const r = bytes instanceof WbinReader ? bytes : new WbinReader(bytes);
    const cols = schema.columns;
    const hasNullable = cols.some((c) => Boolean(c.nullable));
    const nullBitmapBytes = hasNullable ? Math.ceil(cols.length / 8) : 0;
    const nullBitmap = nullBitmapBytes > 0 ? r.readRaw(nullBitmapBytes) : null;

    const out = {};
    for (let i = 0; i < cols.length; i++) {
      const col = cols[i];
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

  function decodeRows(schema, count, packedWbin) {
    const r = new WbinReader(packedWbin);
    const out = [];
    for (let i = 0; i < count; i++) {
      out.push(decodeRow(schema, r));
    }
    return out;
  }

  function encodeKey(colType, value) {
    const w = new WbinWriter(16);
    writeWbinPrimitive(w, colType, value, "key");
    return w.finish();
  }

  function sqlResultToRecords(result) {
    const cols = result.columns;
    return result.rows.map((row) => {
      const rec = {};
      for (let c = 0; c < cols.length; c++) {
        rec[cols[c].name] = row[c] ?? null;
      }
      return rec;
    });
  }

  /**
   * Argument encoding helpers for WhiskCall.
   * Usage:
   *   encodeArgs(encodeArgs.u32(100), encodeArgs.u64(500n))
   *   encodeArgs.u32(100) // also works as standalone single-arg Uint8Array via .bytes
   */
  function encodeArgs(...items) {
    const w = new WbinWriter(items.length * 8 + 8);
    for (let i = 0; i < items.length; i++) {
      const item = items[i];
      if (!item || typeof item !== "object" || item.type === undefined) {
        throw new TypeError("encodeArgs expects typed descriptors like encodeArgs.u32(v)");
      }
      writeWbinPrimitive(w, item.type, item.value, `arg[${i}]`);
    }
    return w.finish();
  }

  encodeArgs.bool = (v) => ({ type: ColumnType.Bool, value: v });
  encodeArgs.i32 = (v) => ({ type: ColumnType.I32, value: v });
  encodeArgs.i64 = (v) => ({ type: ColumnType.I64, value: v });
  encodeArgs.u32 = (v) => ({ type: ColumnType.U32, value: v });
  encodeArgs.u64 = (v) => ({ type: ColumnType.U64, value: v });
  encodeArgs.f32 = (v) => ({ type: ColumnType.F32, value: v });
  encodeArgs.f64 = (v) => ({ type: ColumnType.F64, value: v });
  encodeArgs.str = (v) => ({ type: ColumnType.String, value: v });
  encodeArgs.bytes = (v) => ({ type: ColumnType.Bytes, value: v });

  class WhiskClient {
    constructor() {
      this.ws = null;
      this.nextReqId = 1;
      this._lastExecUs = 0;
      this.pending = new Map();
      this.subscribers = new Map();
      this.inFlightSubscribes = 0;
      this.bufferedPushes = new Map();
      this.onClose = null;
    }

    get lastExecUs() {
      return this._lastExecUs;
    }

    get connected() {
      return this.ws !== null && this.ws.readyState === WebSocket.OPEN;
    }

    connect(url) {
      return new Promise((resolve, reject) => {
        let settled = false;
        const ws = new WebSocket(url);
        ws.binaryType = "arraybuffer";

        ws.onopen = () => {
          this.ws = ws;
          settled = true;
          resolve();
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
          if (typeof this.onClose === "function") {
            try { this.onClose(); } catch { /* ignore */ }
          }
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

    close() {
      const err = new WhiskError(ErrorCode.ConnectionClosed, "Connection closed by client");
      for (const [, p] of this.pending) p.reject(err);
      this.pending.clear();
      this.subscribers.clear();
      this.bufferedPushes.clear();
      const ws = this.ws;
      this.ws = null;
      if (ws) ws.close();
    }

    handleMessage(body) {
      if (body.length < 4) return;
      const dv = new DataView(body.buffer, body.byteOffset, body.byteLength);
      const reqId = dv.getUint32(0, false); // Big-Endian req_id

      if (reqId === 0) {
        // Server PushFrame: [req_id=0 (4B BE)][event(1B)][lsn(8B LE)][table_id(4B LE)][flags(1B)][payload]
        if (body.length < 18) return;
        const eventType = body[4];
        const lsn = dv.getBigUint64(5, true);
        const tableId = dv.getUint32(13, true);
        const payload = body.subarray(18);
        const r = new WbinReader(payload);

        let event;
        try {
          if (eventType === PushEventType.TableSnapshot) {
            const rowCount = r.readU32();
            event = {
              eventType: PushEventType.TableSnapshot,
              lsn,
              tableId,
              rowCount,
              rows: payload.subarray(r.pos),
              byteLength: body.length,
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
              byteLength: body.length,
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
          new WhiskError(ErrorCode.ProtocolError, `Truncated response frame (${body.length} bytes)`)
        );
        return;
      }

      const status = dv.getUint16(4, false);
      const execUs = dv.getUint32(6, false);
      const flags = body[10];
      const payload = body.subarray(11);
      this._lastExecUs = execUs;

      if (status !== ErrorCode.Ok) {
        let msg = `WhiskDB error ${errorCodeName(status)} (${status})`;
        if (payload.length >= 4) {
          try {
            const decoded = new WbinReader(payload).readString();
            if (decoded.length > 0) msg = decoded;
          } catch {
            // fall back to error code label
          }
        }
        waiter.reject(new WhiskError(status, msg, execUs));
      } else {
        const res = { payload, execUs, flags };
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

    send(opcode, payload, onReply) {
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
          this.ws.send(frame);
        } catch (err) {
          this.pending.delete(reqId);
          reject(err instanceof Error ? err : new Error(String(err)));
        }
      });
    }

    async ping() {
      const res = await this.send(Opcode.Ping);
      return res.execUs;
    }

    async stats() {
      const { payload } = await this.send(Opcode.Stats);
      const r = new WbinReader(payload);
      return {
        currentLsn: r.readU64(),
        durableLsn: r.readU64(),
        tableCount: r.readU32(),
        moduleCount: r.readU32(),
        activeSubscriptions: r.readU32(),
        durability: r.readU8(),
        walRecordsSinceCheckpoint: r.readU64(),
      };
    }

    async listSchema() {
      const { payload } = await this.send(Opcode.ListSchema);
      const r = new WbinReader(payload);
      const cnt = r.readU32();
      const out = [];
      for (let i = 0; i < cnt; i++) out.push(decodeTableSchema(r));
      return out;
    }

    async snapshot() {
      const { payload } = await this.send(Opcode.Snapshot);
      return new WbinReader(payload).readU64();
    }

    async sql(query) {
      const { payload } = await this.send(Opcode.SqlQuery, new WbinWriter().writeString(query).finish());
      const r = new WbinReader(payload);
      const kind = r.readU8();
      const affectedRows = r.readU64();
      const message = r.readString();
      const colCount = r.readU16();
      const columns = [];
      for (let c = 0; c < colCount; c++) {
        columns.push({ name: r.readString(), type: r.readU8() });
      }
      const rowCount = r.readU32();
      const rows = [];
      for (let i = 0; i < rowCount; i++) {
        const row = new Array(colCount);
        for (let c = 0; c < colCount; c++) {
          const isNull = r.readU8();
          row[c] = isNull !== 0 ? null : readWbinPrimitive(r, columns[c].type);
        }
        rows.push(row);
      }
      return { kind, affectedRows, message, columns, rows };
    }

    async tableScan(tableId) {
      const w = new WbinWriter(4).writeU32(tableId);
      const { payload } = await this.send(Opcode.TableScan, w.finish());
      const r = new WbinReader(payload);
      const rowCount = r.readU32();
      return { rowCount, packedWbin: payload.subarray(r.pos) };
    }

    async rowGet(tableId, pk) {
      const w = new WbinWriter(12).writeU32(tableId).writeU64(pk);
      const { payload } = await this.send(Opcode.RowGet, w.finish());
      const r = new WbinReader(payload);
      const found = r.readBool();
      return found ? payload.subarray(r.pos) : null;
    }

    async rowInsert(tableId, rowWbin) {
      const w = new WbinWriter(8 + rowWbin.length).writeU32(tableId).writeBytes(rowWbin);
      const { payload } = await this.send(Opcode.RowInsert, w.finish());
      return new WbinReader(payload).readBytes();
    }

    async rowUpdate(tableId, indexId, rowWbin) {
      const w = new WbinWriter(12 + rowWbin.length)
        .writeU32(tableId)
        .writeU32(indexId)
        .writeBytes(rowWbin);
      const { payload } = await this.send(Opcode.RowUpdate, w.finish());
      return new WbinReader(payload).readBool();
    }

    async rowDelete(tableId, indexId, keyWbin) {
      const w = new WbinWriter(12 + keyWbin.length)
        .writeU32(tableId)
        .writeU32(indexId)
        .writeBytes(keyWbin);
      const { payload } = await this.send(Opcode.RowDelete, w.finish());
      return new WbinReader(payload).readU32();
    }

    async rowsInsertBatch(tableId, packedWbin) {
      const w = new WbinWriter(8 + packedWbin.length).writeU32(tableId).writeBytes(packedWbin);
      const { payload } = await this.send(Opcode.RowsInsertBatch, w.finish());
      return new WbinReader(payload).readU32();
    }

    async rowsUpdateBatch(tableId, indexId, packedWbin) {
      const w = new WbinWriter(12 + packedWbin.length)
        .writeU32(tableId)
        .writeU32(indexId)
        .writeBytes(packedWbin);
      const { payload } = await this.send(Opcode.RowsUpdateBatch, w.finish());
      return new WbinReader(payload).readU32();
    }

    async tableClear(tableId) {
      await this.send(Opcode.TableClear, new WbinWriter(4).writeU32(tableId).finish());
    }

    async whiskCall(moduleName, funcName, args = new Uint8Array(0)) {
      const w = new WbinWriter(32 + args.length)
        .writeString(moduleName)
        .writeString(funcName)
        .writeBytes(args);
      const { payload } = await this.send(Opcode.WhiskCall, w.finish());
      return payload;
    }

    callWhisk(moduleName, funcName, args) {
      return this.whiskCall(moduleName, funcName, args);
    }

    async whiskList() {
      const { payload } = await this.send(Opcode.WhiskList);
      const r = new WbinReader(payload);
      const count = r.readU32();
      const out = [];
      for (let i = 0; i < count; i++) {
        const name = r.readString();
        const version = r.readI64();
        const sha256 = r.readString();
        const updatedAtUs = r.readI64();
        const nfuncs = r.readU32();
        const exportedFuncs = [];
        for (let j = 0; j < nfuncs; j++) exportedFuncs.push(r.readString());
        out.push({ name, version, sha256, updatedAtUs, exportedFuncs });
      }
      return out;
    }

    listModules() {
      return this.whiskList();
    }

    async getModuleMeta(name) {
      const { payload } = await this.send(Opcode.WhiskMeta, new WbinWriter().writeString(name).finish());
      const r = new WbinReader(payload);
      const funcCount = r.readU32();
      const out = [];
      for (let i = 0; i < funcCount; i++) {
        const fname = r.readString();
        const nargs = r.readU8();
        const args = [];
        for (let j = 0; j < nargs; j++) {
          args.push({ name: r.readString(), type: r.readU8() });
        }
        const hasRet = r.readBool();
        const returnType = hasRet ? r.readU8() : null;
        out.push({ name: fname, args, returnType });
      }
      return out;
    }

    async subscribe(tableNameOrId, onEvent, sendInitialSnapshot = true) {
      const w = new WbinWriter();
      w.writeU8(sendInitialSnapshot ? 0x01 : 0x00);

      if (typeof tableNameOrId === "number") {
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
            if (current) {
              current.delete(onEvent);
              if (current.size === 0) this.subscribers.delete(tableId);
            }
          }
          throw err;
        }
      }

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

    async unsubscribe(tableId, onEvent) {
      if (onEvent) {
        const set = this.subscribers.get(tableId);
        if (set) {
          set.delete(onEvent);
          if (set.size > 0) return;
        }
      }
      this.subscribers.delete(tableId);
      await this.send(Opcode.Unsubscribe, new WbinWriter(4).writeU32(tableId).finish());
    }
  }

  const WhiskDB = Object.freeze({
    Opcode,
    PushEventType,
    ColumnType,
    IndexKind,
    DurabilityMode,
    AlterTableOp,
    SqlResultKind,
    ErrorCode,
    errorCodeName,
    WhiskError,
    WbinWriter,
    WbinReader,
    decodeTableSchema,
    encodeRow,
    encodeRows,
    decodeRow,
    decodeRows,
    encodeKey,
    sqlResultToRecords,
    encodeArgs,
    WhiskClient,
  });

  root.WhiskDB = WhiskDB;
  if (typeof module !== "undefined" && module.exports) {
    module.exports = WhiskDB;
  }
})(typeof globalThis !== "undefined" ? globalThis : window);
