#include "client/whisk_client.hpp"
#include "store/wbin.hpp"

namespace database {

namespace {

Error DecodeRemoteError(const Response& resp) {
    WbinReader r(resp.payload);
    std::string_view msg;
    if (r.ReadStringView(msg)) {
        return Error(resp.status, std::string(msg));
    }
    return Error(resp.status, std::string(ToString(resp.status)));
}

bool IsValidColumnTypeU8(uint8_t v) noexcept {
    return v >= static_cast<uint8_t>(ColumnType::Bool) &&
           v <= static_cast<uint8_t>(ColumnType::Bytes);
}

Result<void> WriteTypedWbinValue(WbinWriter& w, ColumnType type, const Value& val) {
    switch (type) {
        case ColumnType::Bool:
            if (const auto* b = std::get_if<bool>(&val)) { w.WriteBool(*b); return {}; }
            if (const auto* i = std::get_if<int64_t>(&val)) { w.WriteBool(*i != 0); return {}; }
            break;
        case ColumnType::I32:
            if (const auto* i = std::get_if<int32_t>(&val)) { w.WriteI32(*i); return {}; }
            if (const auto* i64 = std::get_if<int64_t>(&val)) { w.WriteI32(static_cast<int32_t>(*i64)); return {}; }
            break;
        case ColumnType::I64:
            if (const auto* i64 = std::get_if<int64_t>(&val)) { w.WriteI64(*i64); return {}; }
            if (const auto* i32 = std::get_if<int32_t>(&val)) { w.WriteI64(static_cast<int64_t>(*i32)); return {}; }
            break;
        case ColumnType::U32:
            if (const auto* u = std::get_if<uint32_t>(&val)) { w.WriteU32(*u); return {}; }
            if (const auto* u64 = std::get_if<uint64_t>(&val)) { w.WriteU32(static_cast<uint32_t>(*u64)); return {}; }
            if (const auto* i64 = std::get_if<int64_t>(&val)) {
                if (*i64 < 0) return MAKE_ERROR(ErrorCode::InvalidArgument, "Negative default for U32 column");
                w.WriteU32(static_cast<uint32_t>(*i64));
                return {};
            }
            break;
        case ColumnType::U64:
            if (const auto* u64 = std::get_if<uint64_t>(&val)) { w.WriteU64(*u64); return {}; }
            if (const auto* u32 = std::get_if<uint32_t>(&val)) { w.WriteU64(static_cast<uint64_t>(*u32)); return {}; }
            if (const auto* i64 = std::get_if<int64_t>(&val)) {
                if (*i64 < 0) return MAKE_ERROR(ErrorCode::InvalidArgument, "Negative default for U64 column");
                w.WriteU64(static_cast<uint64_t>(*i64));
                return {};
            }
            break;
        case ColumnType::F32:
            if (const auto* f = std::get_if<float>(&val)) { w.WriteF32(*f); return {}; }
            if (const auto* d = std::get_if<double>(&val)) { w.WriteF32(static_cast<float>(*d)); return {}; }
            break;
        case ColumnType::F64:
            if (const auto* d = std::get_if<double>(&val)) { w.WriteF64(*d); return {}; }
            if (const auto* f = std::get_if<float>(&val)) { w.WriteF64(static_cast<double>(*f)); return {}; }
            break;
        case ColumnType::String:
            if (const auto* s = std::get_if<std::string>(&val)) { w.WriteString(*s); return {}; }
            break;
        case ColumnType::Bytes:
            if (const auto* b = std::get_if<Blob>(&val)) { w.WriteBytes(*b); return {}; }
            break;
    }
    return MAKE_ERROR(ErrorCode::InvalidArgument,
                      "Default value type mismatch for column type {}", ColumnTypeName(type));
}

} // namespace

Result<void> WhiskClient::Connect(const std::string& host, uint16_t port) {
    return tcp_.Connect(host, port);
}

void WhiskClient::Close() { tcp_.Close(); }
bool WhiskClient::IsConnected() const { return tcp_.IsConnected(); }
void WhiskClient::SetTimeout(std::chrono::milliseconds timeout) { tcp_.SetTimeout(timeout); }

Result<Response> WhiskClient::SendChecked(Opcode op, std::vector<uint8_t> payload) {
    Request req;
    req.req_id = 0; // auto-assigned by TcpClient
    req.opcode = op;
    req.payload = std::move(payload);
    auto resp = tcp_.Send(std::move(req));
    if (!resp) return resp;
    last_exec_us_ = resp->exec_us;
    if (!resp->IsOk()) return std::unexpected(DecodeRemoteError(*resp));
    return resp;
}

Result<void> WhiskClient::Ping() {
    auto r = SendChecked(Opcode::Ping);
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<void> WhiskClient::Authenticate(std::string_view token) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteString(token);
    auto r = SendChecked(Opcode::Auth, std::move(buf));
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<EngineStats> WhiskClient::Stats() {
    auto r = SendChecked(Opcode::Stats);
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    EngineStats st{};
    uint8_t dur = 0;
    if (!rd.ReadU64(st.current_lsn) || !rd.ReadU64(st.durable_lsn) ||
        !rd.ReadU32(st.table_count) || !rd.ReadU32(st.module_count) ||
        !rd.ReadU32(st.active_subscriptions) || !rd.ReadU8(dur) ||
        !rd.ReadU64(st.wal_records_since_checkpoint)) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated Stats reply");
    }
    st.durability = static_cast<DurabilityMode>(dur);
    if (rd.Remaining() >= 40) {
        if (!rd.ReadU64(st.allocated_pages) || !rd.ReadU64(st.page_bytes) ||
            !rd.ReadU64(st.blob_bytes) || !rd.ReadU64(st.wasm_memory_bytes) ||
            !rd.ReadU64(st.wasm_code_bytes)) {
            return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated Stats memory breakdown");
        }
    }
    return st;
}

Result<std::vector<TableSchema>> WhiskClient::ListSchema(bool include_system) {
    std::vector<uint8_t> buf;
    if (include_system) {
        WbinWriter w(buf);
        w.WriteU8(0x01);
    }
    auto r = SendChecked(Opcode::ListSchema, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    uint32_t cnt = 0;
    if (!rd.ReadU32(cnt)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated ListSchema reply");
    std::vector<TableSchema> out;
    out.reserve(cnt);
    size_t off = rd.Offset();
    for (uint32_t i = 0; i < cnt; ++i) {
        auto s = TableSchema::Decode(r->payload, off);
        if (!s) return std::unexpected(s.error());
        out.push_back(std::move(*s));
    }
    return out;
}

Result<TableSchema> WhiskClient::CreateTable(std::string_view name,
                                             const std::vector<ColumnDef>& cols,
                                             const std::vector<IndexDef>& extra_indexes) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteString(name);
    w.WriteU16(static_cast<uint16_t>(cols.size()));
    for (const auto& c : cols) {
        w.WriteString(c.name);
        w.WriteU8(static_cast<uint8_t>(c.type));
        uint8_t f = 0;
        if (c.nullable) f |= 0x01;
        if (c.primary_key) f |= 0x02;
        if (c.auto_inc) f |= 0x04;
        w.WriteU8(f);
    }
    w.WriteU16(static_cast<uint16_t>(extra_indexes.size()));
    for (const auto& idx : extra_indexes) {
        w.WriteString(idx.name);
        w.WriteU16(idx.col_id);
        w.WriteU8(static_cast<uint8_t>(idx.kind));
    }

    auto r = SendChecked(Opcode::CreateTable, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    TableId tid = 0;
    if (!rd.ReadU32(tid)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated CreateTable reply");
    size_t off = rd.Offset();
    return TableSchema::Decode(r->payload, off);
}

Result<void> WhiskClient::DropTable(TableId tid) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    auto r = SendChecked(Opcode::DropTable, std::move(buf));
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<IndexId> WhiskClient::CreateIndex(TableId tid, std::string_view name, ColId col_id, IndexKind kind) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    w.WriteString(name);
    w.WriteU16(col_id);
    w.WriteU8(static_cast<uint8_t>(kind));
    auto r = SendChecked(Opcode::CreateIndex, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    IndexId iid = 0;
    if (!rd.ReadU32(iid)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated CreateIndex reply");
    return iid;
}

Result<void> WhiskClient::DropIndex(TableId tid, IndexId iid) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    w.WriteU32(iid);
    auto r = SendChecked(Opcode::DropIndex, std::move(buf));
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<TableSchema> WhiskClient::AlterTableAddColumn(TableId tid, const ColumnDef& col,
                                                     const Value& default_val) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    w.WriteU8(1); // AddColumn
    w.WriteString(col.name);
    w.WriteU8(static_cast<uint8_t>(col.type));
    uint8_t f = 0;
    if (col.nullable) f |= 0x01;
    if (col.primary_key) f |= 0x02;
    if (col.auto_inc) f |= 0x04;
    w.WriteU8(f);
    if (std::holds_alternative<std::monostate>(default_val)) {
        w.WriteU8(0);
    } else {
        w.WriteU8(1);
        if (auto wr = WriteTypedWbinValue(w, col.type, default_val); !wr) {
            return std::unexpected(wr.error());
        }
    }
    auto r = SendChecked(Opcode::AlterTable, std::move(buf));
    if (!r) return std::unexpected(r.error());
    size_t off = 0;
    return TableSchema::Decode(r->payload, off);
}

Result<TableSchema> WhiskClient::AlterTableDropColumn(TableId tid, ColId col_id) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    w.WriteU8(2); // DropColumn
    w.WriteU16(col_id);
    auto r = SendChecked(Opcode::AlterTable, std::move(buf));
    if (!r) return std::unexpected(r.error());
    size_t off = 0;
    return TableSchema::Decode(r->payload, off);
}

Result<TableSchema> WhiskClient::AlterTableRenameTable(TableId tid, std::string_view new_name) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    w.WriteU8(3); // RenameTable
    w.WriteString(new_name);
    auto r = SendChecked(Opcode::AlterTable, std::move(buf));
    if (!r) return std::unexpected(r.error());
    size_t off = 0;
    return TableSchema::Decode(r->payload, off);
}

Result<TableSchema> WhiskClient::AlterTableRenameColumn(TableId tid, ColId col_id, std::string_view new_name) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    w.WriteU8(4); // RenameColumn
    w.WriteU16(col_id);
    w.WriteString(new_name);
    auto r = SendChecked(Opcode::AlterTable, std::move(buf));
    if (!r) return std::unexpected(r.error());
    size_t off = 0;
    return TableSchema::Decode(r->payload, off);
}

Result<lsn_t> WhiskClient::Snapshot() {
    auto r = SendChecked(Opcode::Snapshot);
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    lsn_t lsn = 0;
    if (!rd.ReadU64(lsn)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated Snapshot reply");
    return lsn;
}

#ifndef WHISKDB_DISABLE_SQL
Result<SqlResult> WhiskClient::ExecuteSql(std::string_view sql) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteString(sql);
    auto r = SendChecked(Opcode::SqlQuery, std::move(buf));
    if (!r) return std::unexpected(r.error());
    return SqlResult::Decode(r->payload);
}
#endif

Result<ScanResult> WhiskClient::TableScan(TableId tid) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    auto r = SendChecked(Opcode::TableScan, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    ScanResult out;
    if (!rd.ReadU32(out.row_count)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated TableScan reply");
    out.packed_wbin.assign(r->payload.begin() + 4, r->payload.end());
    return out;
}

Result<std::optional<std::vector<uint8_t>>> WhiskClient::RowGet(TableId tid, uint64_t pk) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    w.WriteU64(pk);
    auto r = SendChecked(Opcode::RowGet, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    bool found = false;
    if (!rd.ReadBool(found)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated RowGet reply");
    if (!found) return std::nullopt;
    return std::vector<uint8_t>(r->payload.begin() + 1, r->payload.end());
}

Result<std::vector<uint8_t>> WhiskClient::RowInsert(TableId tid, std::span<const uint8_t> wbin) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    w.WriteBytes(wbin);
    auto r = SendChecked(Opcode::RowInsert, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    std::span<const uint8_t> row_out;
    if (!rd.ReadBytesSpan(row_out)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated RowInsert reply");
    return std::vector<uint8_t>(row_out.begin(), row_out.end());
}

Result<bool> WhiskClient::RowUpdate(TableId tid, IndexId iid, std::span<const uint8_t> wbin) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    w.WriteU32(iid);
    w.WriteBytes(wbin);
    auto r = SendChecked(Opcode::RowUpdate, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    bool updated = false;
    if (!rd.ReadBool(updated)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated RowUpdate reply");
    return updated;
}

Result<uint32_t> WhiskClient::RowDelete(TableId tid, IndexId iid, std::span<const uint8_t> key_wbin) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    w.WriteU32(iid);
    w.WriteBytes(key_wbin);
    auto r = SendChecked(Opcode::RowDelete, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    uint32_t cnt = 0;
    if (!rd.ReadU32(cnt)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated RowDelete reply");
    return cnt;
}

Result<uint32_t> WhiskClient::RowsInsertBatch(TableId tid, std::span<const uint8_t> packed_wbin) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    w.WriteBytes(packed_wbin);
    auto r = SendChecked(Opcode::RowsInsertBatch, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    uint32_t cnt = 0;
    if (!rd.ReadU32(cnt)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated RowsInsertBatch reply");
    return cnt;
}

Result<uint32_t> WhiskClient::RowsUpdateBatch(TableId tid, IndexId iid, std::span<const uint8_t> packed_wbin) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    w.WriteU32(iid);
    w.WriteBytes(packed_wbin);
    auto r = SendChecked(Opcode::RowsUpdateBatch, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    uint32_t cnt = 0;
    if (!rd.ReadU32(cnt)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated RowsUpdateBatch reply");
    return cnt;
}

Result<void> WhiskClient::TableClear(TableId tid) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    auto r = SendChecked(Opcode::TableClear, std::move(buf));
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<ModuleInfo> WhiskClient::PublishModule(std::string_view name, std::span<const uint8_t> wasm_bytes) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteString(name);
    w.WriteBytes(wasm_bytes);
    auto r = SendChecked(Opcode::WhiskPublish, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    ModuleInfo info;
    std::string_view mn, sha;
    uint32_t fcnt = 0;
    if (!rd.ReadStringView(mn) || !rd.ReadI64(info.version) ||
        !rd.ReadStringView(sha) || !rd.ReadU32(fcnt)) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated WhiskPublish reply");
    }
    info.name = std::string(mn);
    info.sha256 = std::string(sha);
    for (uint32_t i = 0; i < fcnt; ++i) {
        std::string_view fn;
        if (!rd.ReadStringView(fn)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated func name");
        info.exported_funcs.emplace_back(fn);
    }
    return info;
}

namespace {

Result<ModuleDetails> DecodeModuleDetailsPayload(std::span<const uint8_t> payload) {
    WbinReader rd(payload);
    ModuleDetails d;
    std::string_view mn, sha;
    uint32_t fcnt = 0, tcnt = 0, mcnt = 0;
    if (!rd.ReadStringView(mn) || !rd.ReadI64(d.version) || !rd.ReadStringView(sha) ||
        !rd.ReadI64(d.updated_at_us) || !rd.ReadU64(d.wasm_size) ||
        !rd.ReadU64(d.linear_memory_bytes) || !rd.ReadU64(d.tick_interval_ms) ||
        !rd.ReadU8(d.hook_flags) || !rd.ReadU32(fcnt)) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated ModuleDetails reply header");
    }
    d.name = std::string(mn);
    d.sha256 = std::string(sha);
    d.exported_funcs.reserve(fcnt);
    for (uint32_t i = 0; i < fcnt; ++i) {
        std::string_view fn;
        if (!rd.ReadStringView(fn)) {
            return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated exported func in ModuleDetails");
        }
        d.exported_funcs.emplace_back(fn);
    }
    if (!rd.ReadU32(tcnt)) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated test func count in ModuleDetails");
    }
    d.test_funcs.reserve(tcnt);
    for (uint32_t i = 0; i < tcnt; ++i) {
        std::string_view fn;
        if (!rd.ReadStringView(fn)) {
            return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated test func in ModuleDetails");
        }
        d.test_funcs.emplace_back(fn);
    }
    if (!rd.ReadU32(mcnt)) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated func_meta count in ModuleDetails");
    }
    d.func_metas.reserve(mcnt);
    for (uint32_t i = 0; i < mcnt; ++i) {
        std::string_view fname;
        uint8_t nargs = 0;
        if (!rd.ReadStringView(fname) || !rd.ReadU8(nargs)) {
            return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated FuncMeta entry in ModuleDetails");
        }
        FuncMeta fm;
        fm.name = std::string(fname);
        fm.args.reserve(nargs);
        for (uint8_t a = 0; a < nargs; ++a) {
            std::string_view aname;
            uint8_t ctype = 0;
            if (!rd.ReadStringView(aname) || !rd.ReadU8(ctype) || !IsValidColumnTypeU8(ctype)) {
                return MAKE_ERROR(ErrorCode::ProtocolError, "Malformed FuncArgMeta in ModuleDetails");
            }
            fm.args.push_back(FuncArgMeta{std::string(aname), static_cast<ColumnType>(ctype)});
        }
        uint8_t has_ret = 0;
        if (!rd.ReadU8(has_ret)) {
            return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated FuncMeta return flag in ModuleDetails");
        }
        if (has_ret != 0) {
            uint8_t rtype = 0;
            if (!rd.ReadU8(rtype) || !IsValidColumnTypeU8(rtype)) {
                return MAKE_ERROR(ErrorCode::ProtocolError, "Malformed FuncMeta return type in ModuleDetails");
            }
            fm.return_type = static_cast<ColumnType>(rtype);
        }
        d.func_metas.push_back(std::move(fm));
    }
    std::span<const uint8_t> wasm_sp;
    if (!rd.ReadBytesSpan(wasm_sp)) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated wasm_bytes in ModuleDetails");
    }
    d.wasm_bytes.assign(wasm_sp.begin(), wasm_sp.end());
    return d;
}

} // namespace

Result<ModuleDetails> WhiskClient::GetModule(std::string_view name, bool include_wasm) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteString(name);
    w.WriteU8(include_wasm ? 0x01 : 0x00);
    auto r = SendChecked(Opcode::WhiskGet, std::move(buf));
    if (!r) return std::unexpected(r.error());
    return DecodeModuleDetailsPayload(r->payload);
}

Result<ModuleDetails> WhiskClient::PutModule(std::string_view name,
                                             std::span<const uint8_t> wasm_bytes,
                                             ModulePutOptions opts) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteString(name);
    w.WriteBytes(wasm_bytes);
    uint8_t flags = 0;
    if (opts.create_only) flags |= kPutCreateOnly;
    if (opts.update_only) flags |= kPutUpdateOnly;
    if (opts.expected_version.has_value()) flags |= kPutCheckVersion;
    if (opts.return_wasm) flags |= kPutReturnWasm;
    w.WriteU8(flags);
    if (opts.expected_version.has_value()) {
        w.WriteI64(*opts.expected_version);
    }
    auto r = SendChecked(Opcode::WhiskPut, std::move(buf));
    if (!r) return std::unexpected(r.error());
    return DecodeModuleDetailsPayload(r->payload);
}

Result<std::vector<uint8_t>> WhiskClient::CallWhisk(std::string_view module_name,
                                                    std::string_view func_name,
                                                    std::span<const uint8_t> args) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteString(module_name);
    w.WriteString(func_name);
    w.WriteBytes(args);
    auto r = SendChecked(Opcode::WhiskCall, std::move(buf));
    if (!r) return std::unexpected(r.error());
    return std::move(r->payload);
}

Result<std::vector<ModuleInfo>> WhiskClient::ListModules() {
    auto r = SendChecked(Opcode::WhiskList);
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    uint32_t cnt = 0;
    if (!rd.ReadU32(cnt)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated WhiskList reply");
    std::vector<ModuleInfo> out;
    out.reserve(cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
        ModuleInfo m;
        std::string_view mn, sha;
        uint32_t fcnt = 0;
        if (!rd.ReadStringView(mn) || !rd.ReadI64(m.version) ||
            !rd.ReadStringView(sha) || !rd.ReadI64(m.updated_at_us) || !rd.ReadU32(fcnt)) {
            return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated module entry");
        }
        m.name = std::string(mn);
        m.sha256 = std::string(sha);
        for (uint32_t j = 0; j < fcnt; ++j) {
            std::string_view fn;
            if (!rd.ReadStringView(fn)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated func name");
            m.exported_funcs.emplace_back(fn);
        }
        out.push_back(std::move(m));
    }
    return out;
}

Result<void> WhiskClient::DeleteModule(std::string_view name) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteString(name);
    auto r = SendChecked(Opcode::WhiskDelete, std::move(buf));
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<std::vector<FuncMeta>> WhiskClient::GetModuleMeta(std::string_view module_name) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteString(module_name);
    auto r = SendChecked(Opcode::WhiskMeta, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    uint32_t fcnt = 0;
    if (!rd.ReadU32(fcnt)) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated WhiskMeta reply");
    }
    std::vector<FuncMeta> out;
    out.reserve(fcnt);
    for (uint32_t i = 0; i < fcnt; ++i) {
        std::string_view fname;
        uint8_t nargs = 0;
        if (!rd.ReadStringView(fname) || !rd.ReadU8(nargs)) {
            return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated WhiskMeta function entry");
        }
        FuncMeta fm;
        fm.name = std::string(fname);
        fm.args.reserve(nargs);
        for (uint8_t a = 0; a < nargs; ++a) {
            std::string_view aname;
            uint8_t ctype = 0;
            if (!rd.ReadStringView(aname) || !rd.ReadU8(ctype) || !IsValidColumnTypeU8(ctype)) {
                return MAKE_ERROR(ErrorCode::ProtocolError, "Malformed WhiskMeta argument entry");
            }
            fm.args.push_back(FuncArgMeta{std::string(aname), static_cast<ColumnType>(ctype)});
        }
        uint8_t has_ret = 0;
        if (!rd.ReadU8(has_ret)) {
            return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated WhiskMeta return flag");
        }
        if (has_ret != 0) {
            uint8_t rtype = 0;
            if (!rd.ReadU8(rtype) || !IsValidColumnTypeU8(rtype)) {
                return MAKE_ERROR(ErrorCode::ProtocolError, "Malformed WhiskMeta return type");
            }
            fm.return_type = static_cast<ColumnType>(rtype);
        }
        out.push_back(std::move(fm));
    }
    return out;
}

Result<std::vector<ModuleLogEntry>> WhiskClient::GetModuleLogs(std::string_view module_name,
                                                               uint32_t limit) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteString(module_name);
    w.WriteU32(limit);
    auto r = SendChecked(Opcode::WhiskLogs, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    uint32_t count = 0;
    if (!rd.ReadU32(count)) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated WhiskLogs reply");
    }
    std::vector<ModuleLogEntry> out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        ModuleLogEntry entry;
        std::string_view msg;
        if (!rd.ReadI64(entry.timestamp_ms) || !rd.ReadU8(entry.level) || !rd.ReadStringView(msg)) {
            return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated WhiskLogs entry");
        }
        entry.message.assign(msg);
        out.push_back(std::move(entry));
    }
    return out;
}

Result<RunLogsReply> WhiskClient::GetRunLogs(std::string_view module_name, uint32_t limit) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteString(module_name);
    w.WriteU32(limit);
    auto r = SendChecked(Opcode::WhiskRunLogs, std::move(buf));
    if (!r) return std::unexpected(r.error());

    WbinReader rd(r->payload);
    RunLogsReply reply;
    uint8_t enabled_u8 = 0;
    uint32_t count = 0;
    if (!rd.ReadU8(enabled_u8) || !rd.ReadU64(reply.total_recorded) ||
        !rd.ReadU64(reply.dropped_count) || !rd.ReadU32(count)) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated WhiskRunLogs reply");
    }
    reply.enabled = (enabled_u8 != 0);
    reply.entries.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        RunLogEntry entry;
        std::string_view mname, fname;
        uint8_t trigger_u8 = 0, outcome_u8 = 0;
        uint16_t err_u16 = 0;
        if (!rd.ReadI64(entry.timestamp_us) || !rd.ReadStringView(mname) ||
            !rd.ReadStringView(fname) || !rd.ReadU8(trigger_u8) ||
            !rd.ReadU64(entry.exec_us) || !rd.ReadU8(outcome_u8) ||
            !rd.ReadU16(err_u16) || !rd.ReadU64(entry.session_id) ||
            !rd.ReadU64(entry.committed_lsn)) {
            return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated WhiskRunLogs entry");
        }
        entry.module_name.assign(mname);
        entry.func_name.assign(fname);
        entry.trigger = static_cast<RunTriggerKind>(trigger_u8);
        entry.outcome = static_cast<RunOutcome>(outcome_u8);
        entry.error_code = static_cast<ErrorCode>(err_u16);
        reply.entries.push_back(std::move(entry));
    }
    return reply;
}

Result<SubscribeResult> WhiskClient::Subscribe(TableId tid, bool send_initial_snapshot) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU8(send_initial_snapshot ? 0x01 : 0x00);
    w.WriteU8(0); // by table_id
    w.WriteU32(tid);
    auto r = SendChecked(Opcode::Subscribe, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    SubscribeResult res;
    if (!rd.ReadU32(res.table_id) || !rd.ReadU64(res.snapshot_lsn)) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated Subscribe reply");
    }
    return res;
}

Result<SubscribeResult> WhiskClient::SubscribeByName(std::string_view table_name, bool send_initial_snapshot) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU8(send_initial_snapshot ? 0x01 : 0x00);
    w.WriteU8(1); // by name
    w.WriteString(table_name);
    auto r = SendChecked(Opcode::Subscribe, std::move(buf));
    if (!r) return std::unexpected(r.error());
    WbinReader rd(r->payload);
    SubscribeResult res;
    if (!rd.ReadU32(res.table_id) || !rd.ReadU64(res.snapshot_lsn)) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated Subscribe reply");
    }
    return res;
}

Result<void> WhiskClient::Unsubscribe(TableId tid) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU32(tid);
    auto r = SendChecked(Opcode::Unsubscribe, std::move(buf));
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<PushFrame> WhiskClient::ReadPush() {
    return tcp_.ReadPush();
}

} // namespace database
