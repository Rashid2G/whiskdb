#include "store/datastore.hpp"
#include "store/wbin.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

namespace database {

namespace {

void EncodeValue(WbinWriter& w, const Value& val) {
    if (std::holds_alternative<std::monostate>(val)) {
        w.WriteU8(0);
    } else if (const auto* b = std::get_if<bool>(&val)) {
        w.WriteU8(1);
        w.WriteBool(*b);
    } else if (const auto* v = std::get_if<int32_t>(&val)) {
        w.WriteU8(2);
        w.WriteI32(*v);
    } else if (const auto* v = std::get_if<int64_t>(&val)) {
        w.WriteU8(3);
        w.WriteI64(*v);
    } else if (const auto* v = std::get_if<uint32_t>(&val)) {
        w.WriteU8(4);
        w.WriteU32(*v);
    } else if (const auto* v = std::get_if<uint64_t>(&val)) {
        w.WriteU8(5);
        w.WriteU64(*v);
    } else if (const auto* v = std::get_if<float>(&val)) {
        w.WriteU8(6);
        w.WriteF32(*v);
    } else if (const auto* v = std::get_if<double>(&val)) {
        w.WriteU8(7);
        w.WriteF64(*v);
    } else if (const auto* s = std::get_if<std::string>(&val)) {
        w.WriteU8(8);
        w.WriteString(*s);
    } else if (const auto* bl = std::get_if<Blob>(&val)) {
        w.WriteU8(9);
        w.WriteBytes(*bl);
    } else {
        w.WriteU8(0);
    }
}

Result<Value> DecodeValue(WbinReader& r) {
    uint8_t tag = 0;
    if (!r.ReadU8(tag)) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated Value tag in DdlOp");
    }
    switch (tag) {
        case 0: return Value{std::monostate{}};
        case 1: {
            bool v = false;
            if (!r.ReadBool(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated Bool Value");
            return Value{v};
        }
        case 2: {
            int32_t v = 0;
            if (!r.ReadI32(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated I32 Value");
            return Value{v};
        }
        case 3: {
            int64_t v = 0;
            if (!r.ReadI64(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated I64 Value");
            return Value{v};
        }
        case 4: {
            uint32_t v = 0;
            if (!r.ReadU32(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated U32 Value");
            return Value{v};
        }
        case 5: {
            uint64_t v = 0;
            if (!r.ReadU64(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated U64 Value");
            return Value{v};
        }
        case 6: {
            float v = 0;
            if (!r.ReadF32(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated F32 Value");
            return Value{v};
        }
        case 7: {
            double v = 0;
            if (!r.ReadF64(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated F64 Value");
            return Value{v};
        }
        case 8: {
            std::string_view sv;
            if (!r.ReadStringView(sv)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated String Value");
            return Value{std::string(sv)};
        }
        case 9: {
            std::span<const uint8_t> sp;
            if (!r.ReadBytesSpan(sp)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated Bytes Value");
            return Value{Blob(sp.begin(), sp.end())};
        }
        default:
            return MAKE_ERROR(ErrorCode::CorruptedData, "Invalid Value tag {} in DdlOp", tag);
    }
}

Result<void> ValidateDefaultValue(const ColumnDef& col, const Value& val) {
    if (std::holds_alternative<std::monostate>(val)) {
        return {};
    }
    switch (col.type) {
        case ColumnType::Bool:
            if (std::holds_alternative<bool>(val) || std::holds_alternative<int64_t>(val)) return {};
            break;
        case ColumnType::I32:
            if (std::holds_alternative<int32_t>(val) || std::holds_alternative<int64_t>(val)) return {};
            break;
        case ColumnType::I64:
            if (std::holds_alternative<int64_t>(val) || std::holds_alternative<int32_t>(val)) return {};
            break;
        case ColumnType::U32:
            if (std::holds_alternative<uint32_t>(val) || std::holds_alternative<uint64_t>(val) ||
                std::holds_alternative<int64_t>(val)) return {};
            break;
        case ColumnType::U64:
            if (std::holds_alternative<uint64_t>(val) || std::holds_alternative<uint32_t>(val) ||
                std::holds_alternative<int64_t>(val)) return {};
            break;
        case ColumnType::F32:
            if (std::holds_alternative<float>(val) || std::holds_alternative<double>(val)) return {};
            break;
        case ColumnType::F64:
            if (std::holds_alternative<double>(val) || std::holds_alternative<float>(val)) return {};
            break;
        case ColumnType::String:
            if (std::holds_alternative<std::string>(val)) return {};
            break;
        case ColumnType::Bytes:
            if (std::holds_alternative<Blob>(val)) return {};
            break;
    }
    return MAKE_ERROR(ErrorCode::InvalidArgument,
                      "Default value type mismatch for column '{}' ({})",
                      col.name, ColumnTypeName(col.type));
}

void AdvanceAutoIncFromWbin(Table& tbl, std::span<const uint8_t> wbin) noexcept {
    const TableSchema& schema = tbl.Schema();
    if (!schema.auto_inc_col) return;
    const KeyView kv = ExtractKeyFromWbin(schema, *schema.auto_inc_col, wbin);
    if (kv.is_null) return;
    uint64_t val = 0;
    switch (kv.type) {
        case ColumnType::U64: val = kv.scalar.u64; break;
        case ColumnType::U32: val = kv.scalar.u32; break;
        case ColumnType::I64:
            if (kv.scalar.i64 < 0) return;
            val = static_cast<uint64_t>(kv.scalar.i64);
            break;
        case ColumnType::I32:
            if (kv.scalar.i32 < 0) return;
            val = static_cast<uint64_t>(kv.scalar.i32);
            break;
        default: return;
    }
    if (val < std::numeric_limits<uint64_t>::max()) {
        const uint64_t next = val + 1;
        if (next > tbl.NextAutoInc()) {
            tbl.SetNextAutoInc(next);
        }
    }
}

Result<void> CheckUniqueConstraintsCommitted(const Table& committed,
                                             RowPointer ignore_ptr,
                                             std::span<const uint8_t> row) {
    const TableSchema& schema = committed.Schema();
    for (const auto& uidx : committed.Indexes()) {
        if (!uidx.IsUnique()) continue;
        const KeyView uk = ExtractKeyFromWbin(schema, uidx.Def().col_id, row);
        if (uk.is_null) continue;
        const RowPointer existing = uidx.FindUnique(uk);
        if (!existing.IsNull() && existing != ignore_ptr) {
            return MAKE_ERROR(ErrorCode::AlreadyExists,
                              "Unique constraint violation on table '{}' index '{}'",
                              schema.name, uidx.Def().name);
        }
    }
    return {};
}

} // namespace

// -----------------------------------------------------------------------------
// TxDiff Binary Codec (shared by Physical WAL and SubscriptionHub)
// -----------------------------------------------------------------------------
void TxDiff::Encode(std::vector<uint8_t>& out) const {
    WbinWriter w(out);
    w.WriteU64(lsn);
    w.WriteU32(static_cast<uint32_t>(ddl_ops.size()));
    for (const auto& op : ddl_ops) {
        w.WriteU8(static_cast<uint8_t>(op.kind));
        w.WriteU32(op.table_id);
        switch (op.kind) {
            case DdlKind::CreateTable:
                if (op.schema) op.schema->Encode(out);
                break;
            case DdlKind::DropTable:
                break;
            case DdlKind::CreateIndex:
                if (op.index_def) {
                    w.WriteU32(op.index_def->id);
                    w.WriteString(op.index_def->name);
                    w.WriteU16(op.index_def->col_id);
                    w.WriteU8(static_cast<uint8_t>(op.index_def->kind));
                }
                break;
            case DdlKind::DropIndex:
                w.WriteU32(op.index_id);
                break;
            case DdlKind::AlterTableAddCol:
                if (op.col_def) {
                    w.WriteString(op.col_def->name);
                    w.WriteU8(static_cast<uint8_t>(op.col_def->type));
                    uint8_t flags = 0;
                    if (op.col_def->nullable)    flags |= 0x01;
                    if (op.col_def->primary_key) flags |= 0x02;
                    if (op.col_def->auto_inc)    flags |= 0x04;
                    w.WriteU8(flags);
                    EncodeValue(w, op.default_val);
                }
                break;
            case DdlKind::AlterTableDropCol:
                w.WriteU16(op.col_id);
                break;
            case DdlKind::AlterTableRenameTable:
                w.WriteString(op.new_name);
                break;
            case DdlKind::AlterTableRenameCol:
                w.WriteU16(op.col_id);
                w.WriteString(op.new_name);
                break;
        }
    }

    w.WriteU32(static_cast<uint32_t>(tables.size()));
    for (const auto& td : tables) {
        w.WriteU32(td.table_id);
        w.WriteBool(td.truncated);
        w.WriteU32(td.inserted_count);
        w.WriteBytes(td.inserted_rows);
        w.WriteU32(td.deleted_count);
        w.WriteBytes(td.deleted_rows);
    }
}

Result<TxDiff> TxDiff::Decode(std::span<const uint8_t> bytes) {
    WbinReader r(bytes);
    TxDiff diff;
    uint32_t ddl_count = 0;
    if (!r.ReadU64(diff.lsn) || !r.ReadU32(ddl_count)) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated TxDiff header");
    }

    constexpr size_t kMinDdlOpBytes = 5; // u8 kind + u32 table_id
    if (static_cast<size_t>(ddl_count) > r.Remaining() / kMinDdlOpBytes) {
        return MAKE_ERROR(ErrorCode::CorruptedData,
                          "DdlOp count {} exceeds remaining bytes {} in TxDiff",
                          ddl_count, r.Remaining());
    }
    diff.ddl_ops.reserve(ddl_count);
    for (uint32_t i = 0; i < ddl_count; ++i) {
        uint8_t kind_u8 = 0;
        TableId tid = 0;
        if (!r.ReadU8(kind_u8) || !r.ReadU32(tid)) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated DdlOp in TxDiff");
        }
        if (kind_u8 < static_cast<uint8_t>(DdlKind::CreateTable) ||
            kind_u8 > static_cast<uint8_t>(DdlKind::AlterTableRenameCol)) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "Unknown DdlKind {} in TxDiff", kind_u8);
        }
        DdlOp op;
        op.kind = static_cast<DdlKind>(kind_u8);
        op.table_id = tid;
        switch (op.kind) {
            case DdlKind::CreateTable: {
                size_t off = r.Offset();
                auto s = TableSchema::Decode(bytes, off);
                if (!s) return std::unexpected(s.error());
                r.SetOffset(off);
                op.schema = std::move(*s);
                break;
            }
            case DdlKind::DropTable:
                break;
            case DdlKind::CreateIndex: {
                IndexDef def{};
                std::string_view iname;
                uint8_t ikind = 0;
                if (!r.ReadU32(def.id) || !r.ReadStringView(iname) || !r.ReadU16(def.col_id) || !r.ReadU8(ikind)) {
                    return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated CreateIndex in TxDiff");
                }
                if (ikind > static_cast<uint8_t>(IndexKind::BTree)) {
                    return MAKE_ERROR(ErrorCode::CorruptedData, "Invalid IndexKind {} in TxDiff", ikind);
                }
                def.name = std::string(iname);
                def.kind = static_cast<IndexKind>(ikind);
                op.index_def = std::move(def);
                break;
            }
            case DdlKind::DropIndex: {
                if (!r.ReadU32(op.index_id)) {
                    return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated DropIndex in TxDiff");
                }
                break;
            }
            case DdlKind::AlterTableAddCol: {
                std::string_view cname;
                uint8_t ctype = 0;
                uint8_t flags = 0;
                if (!r.ReadStringView(cname) || !r.ReadU8(ctype) || !r.ReadU8(flags)) {
                    return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated AlterTableAddCol in TxDiff");
                }
                if (ctype < static_cast<uint8_t>(ColumnType::Bool) ||
                    ctype > static_cast<uint8_t>(ColumnType::Bytes)) {
                    return MAKE_ERROR(ErrorCode::CorruptedData, "Invalid ColumnType {} in AlterTableAddCol", ctype);
                }
                op.col_def = ColumnDef{
                    .name = std::string(cname),
                    .type = static_cast<ColumnType>(ctype),
                    .nullable = (flags & 0x01) != 0,
                    .primary_key = (flags & 0x02) != 0,
                    .auto_inc = (flags & 0x04) != 0,
                };
                auto dv = DecodeValue(r);
                if (!dv) return std::unexpected(dv.error());
                op.default_val = std::move(*dv);
                break;
            }
            case DdlKind::AlterTableDropCol: {
                if (!r.ReadU16(op.col_id)) {
                    return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated AlterTableDropCol in TxDiff");
                }
                break;
            }
            case DdlKind::AlterTableRenameTable: {
                std::string_view nname;
                if (!r.ReadStringView(nname)) {
                    return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated AlterTableRenameTable in TxDiff");
                }
                op.new_name = std::string(nname);
                break;
            }
            case DdlKind::AlterTableRenameCol: {
                std::string_view nname;
                if (!r.ReadU16(op.col_id) || !r.ReadStringView(nname)) {
                    return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated AlterTableRenameCol in TxDiff");
                }
                op.new_name = std::string(nname);
                break;
            }
        }
        diff.ddl_ops.push_back(std::move(op));
    }

    uint32_t tbl_count = 0;
    if (!r.ReadU32(tbl_count)) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated table delta count in TxDiff");
    }
    constexpr size_t kMinTableDeltaBytes = 21; // u32 table_id + bool + 2*(u32 count + u32 bytes len)
    if (static_cast<size_t>(tbl_count) > r.Remaining() / kMinTableDeltaBytes) {
        return MAKE_ERROR(ErrorCode::CorruptedData,
                          "TableDelta count {} exceeds remaining bytes {} in TxDiff",
                          tbl_count, r.Remaining());
    }
    diff.tables.reserve(tbl_count);
    for (uint32_t i = 0; i < tbl_count; ++i) {
        TableDelta td;
        std::span<const uint8_t> ins_sp;
        std::span<const uint8_t> del_sp;
        if (!r.ReadU32(td.table_id) || !r.ReadBool(td.truncated) ||
            !r.ReadU32(td.inserted_count) || !r.ReadBytesSpan(ins_sp) ||
            !r.ReadU32(td.deleted_count) || !r.ReadBytesSpan(del_sp)) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated TableDelta in TxDiff");
        }
        td.inserted_rows.assign(ins_sp.begin(), ins_sp.end());
        td.deleted_rows.assign(del_sp.begin(), del_sp.end());
        diff.tables.push_back(std::move(td));
    }
    return diff;
}

// -----------------------------------------------------------------------------
// Datastore Implementation
// -----------------------------------------------------------------------------
Datastore::Datastore() {
    InitSystemTables();
}
Datastore::~Datastore() = default;

void Datastore::InitSystemTables() {
    std::vector<ColumnDef> cols = {
        {"name",                ColumnType::String, false, true,  false},
        {"version",             ColumnType::I64,    false, false, false},
        {"sha256",              ColumnType::String, false, false, false},
        {"updated_at_us",       ColumnType::I64,    false, false, false},
        {"wasm_size",           ColumnType::U64,    false, false, false},
        {"linear_memory_bytes", ColumnType::U64,    false, false, false},
        {"tick_interval_ms",    ColumnType::U64,    false, false, false},
        {"hook_flags",          ColumnType::U32,    false, false, false},
        {"exported_funcs",      ColumnType::String, false, false, false},
        {"test_funcs",          ColumnType::String, false, false, false},
        {"func_metas",          ColumnType::String, false, false, false},
        {"wasm_bytes",          ColumnType::Bytes,  false, false, false},
    };
    std::vector<IndexDef> idxs = {
        IndexDef{
            .id = kSystemModulesPkIndexId,
            .name = "pk__whisk_modules",
            .col_id = 0,
            .kind = IndexKind::UniqueHash,
        },
    };
    auto schema_res = TableSchema::Build(
        kSystemModulesTableId, std::string(kSystemModulesTableName), std::move(cols), std::move(idxs));
    D_ASSERT(schema_res.has_value());
    system_modules_table_ = std::make_unique<Table>(
        std::move(*schema_res), SquashedOffset::CommittedState, &sys_page_pool_);
}

Result<void> Datastore::UpsertSystemModuleRow(std::span<const uint8_t> row_wbin,
                                              std::vector<uint8_t>* out_old_row_wbin) {
    if (out_old_row_wbin) out_old_row_wbin->clear();
    if (!system_modules_table_) InitSystemTables();

    const TableSchema& schema = system_modules_table_->Schema();
    auto val_res = ValidateWbinRow(schema, row_wbin);
    if (!val_res) return std::unexpected(val_res.error());
    auto row = row_wbin.subspan(0, *val_res);

    const TypedIndex* pk_idx = system_modules_table_->PrimaryKeyIndex();
    if (!pk_idx) return MAKE_ERROR(ErrorCode::Internal, "_whisk_modules missing primary key index");

    const KeyView key = ExtractKeyFromWbin(schema, 0, row);
    const RowPointer existing = pk_idx->FindUnique(key);
    if (!existing.IsNull()) {
        if (out_old_row_wbin) {
            system_modules_table_->ReadRowWbinAppend(existing, sys_blobs_, *out_old_row_wbin);
        }
        system_modules_table_->DeleteByPtr(existing, sys_blobs_, true);
    }
    auto ins = system_modules_table_->InsertWbin(row, sys_blobs_, true);
    if (!ins) return std::unexpected(ins.error());
    return {};
}

Result<std::optional<std::vector<uint8_t>>> Datastore::DeleteSystemModuleRow(std::string_view module_name) {
    if (!system_modules_table_) return std::nullopt;
    const TypedIndex* pk_idx = system_modules_table_->PrimaryKeyIndex();
    if (!pk_idx) return MAKE_ERROR(ErrorCode::Internal, "_whisk_modules missing primary key index");

    const KeyView key = KeyView::FromString(module_name);
    const RowPointer existing = pk_idx->FindUnique(key);
    if (existing.IsNull()) return std::nullopt;

    std::vector<uint8_t> old_row;
    system_modules_table_->ReadRowWbinAppend(existing, sys_blobs_, old_row);
    system_modules_table_->DeleteByPtr(existing, sys_blobs_, true);
    return old_row;
}

std::optional<std::vector<uint8_t>> Datastore::GetSystemModuleRow(std::string_view module_name) const {
    if (!system_modules_table_) return std::nullopt;
    const TypedIndex* pk_idx = system_modules_table_->PrimaryKeyIndex();
    if (!pk_idx) return std::nullopt;

    const KeyView key = KeyView::FromString(module_name);
    const RowPointer existing = pk_idx->FindUnique(key);
    if (existing.IsNull()) return std::nullopt;

    std::vector<uint8_t> row;
    system_modules_table_->ReadRowWbinAppend(existing, sys_blobs_, row);
    return row;
}

void Datastore::ClearSystemModuleRows() {
    if (system_modules_table_) {
        system_modules_table_->Clear(sys_blobs_);
    }
    sys_blobs_.Clear();
}

Result<TableId> Datastore::CreateTable(std::string name,
                                       std::vector<ColumnDef> columns,
                                       std::vector<IndexDef> extra_indexes,
                                       std::optional<TableId> explicit_id) {
    if (IsReservedSystemTableName(name)) {
        return MAKE_ERROR(ErrorCode::AccessDenied,
                          "Table name '{}' is reserved for the WhiskDB system catalog", name);
    }
    if (explicit_id.has_value() && IsSystemTableId(*explicit_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied,
                          "Table id {} is reserved for the WhiskDB system catalog", *explicit_id);
    }
    if (name_to_table_.Find(std::string_view(name)) != nullptr) {
        return MAKE_ERROR(ErrorCode::AlreadyExists, "Table '{}' already exists", name);
    }

    const TableId tid = explicit_id.value_or(next_table_id_);
    if (tid < tables_.size() && tables_[tid]) {
        return MAKE_ERROR(ErrorCode::AlreadyExists, "Table id {} already exists", tid);
    }
    if (tid >= next_table_id_) next_table_id_ = tid + 1;

    // Assign IDs to indexes and auto-create primary key index if primary_key column is marked
    std::vector<IndexDef> all_indexes;
    bool has_pk_idx = false;
    std::optional<ColId> pk_col;
    for (ColId i = 0; i < static_cast<ColId>(columns.size()); ++i) {
        if (columns[i].primary_key) {
            pk_col = i;
            break;
        }
    }

    for (auto& idx : extra_indexes) {
        if (idx.id == kInvalidIndexId) idx.id = next_index_id_++;
        else if (idx.id >= next_index_id_) next_index_id_ = idx.id + 1;
        if (pk_col && idx.col_id == *pk_col && IsUniqueIndexKind(idx.kind)) {
            has_pk_idx = true;
        }
        all_indexes.push_back(std::move(idx));
    }

    if (pk_col && !has_pk_idx) {
        const ColumnType pt = columns[*pk_col].type;
        const IndexKind kind = (pt == ColumnType::U32 || pt == ColumnType::U64)
                                   ? IndexKind::UniqueDirect
                                   : IndexKind::UniqueHash;
        all_indexes.insert(all_indexes.begin(), IndexDef{
            .id = next_index_id_++,
            .name = "pk_" + columns[*pk_col].name,
            .col_id = *pk_col,
            .kind = kind,
        });
    }

    auto schema_res = TableSchema::Build(tid, std::move(name), std::move(columns), std::move(all_indexes));
    if (!schema_res) return std::unexpected(schema_res.error());

    TableSchema schema_copy = *schema_res;
    if (tid >= tables_.size()) {
        tables_.resize(tid + 1);
    }
    if (tid >= overlay_pool_.size()) {
        overlay_pool_.resize(tid + 1);
    }
    overlay_pool_[tid].inserts.reset(); // invalidate any stale cached overlay schema for reused tid
    name_to_table_.Emplace(schema_res->name, tid);
    tables_[tid] = std::make_unique<Table>(std::move(*schema_res), SquashedOffset::CommittedState, &page_pool_);
    ++live_table_count_;
    BumpSchemaEpoch();

    if (in_tx_) {
        DdlUndoEntry undo{};
        undo.kind = DdlKind::CreateTable;
        undo.table_id = tid;
        tx_ddl_undo_.push_back(std::move(undo));

        DdlOp op{};
        op.kind = DdlKind::CreateTable;
        op.table_id = tid;
        op.schema = std::move(schema_copy);
        tx_ddl_ops_.push_back(std::move(op));
    }
    return tid;
}

Result<void> Datastore::DropTable(TableId table_id) {
    if (IsSystemTableId(table_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied, "Cannot drop system table '{}'", kSystemModulesTableName);
    }
    if (table_id >= tables_.size() || !tables_[table_id]) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    name_to_table_.Erase(std::string_view(tables_[table_id]->Name()));
    if (in_tx_) {
        // Keep table + blob refs intact in undo log until CommitTx or RollbackTx
        DdlUndoEntry undo{};
        undo.kind = DdlKind::DropTable;
        undo.table_id = table_id;
        undo.old_table = std::move(tables_[table_id]);
        tx_ddl_undo_.push_back(std::move(undo));
    } else {
        tables_[table_id]->Clear(blobs_);
        tables_[table_id].reset();
    }
    if (table_id < overlay_pool_.size()) {
        overlay_pool_[table_id].inserts.reset();
        overlay_pool_[table_id].deletes.Clear();
        overlay_pool_[table_id].inplace_pairs.clear();
        overlay_pool_[table_id].truncated = false;
        overlay_pool_[table_id].pure_inplace_updates = true;
        overlay_pool_[table_id].active = false;
    }
    std::erase(active_overlay_ids_, table_id);
    --live_table_count_;
    BumpSchemaEpoch();

    if (in_tx_) {
        DdlOp op{};
        op.kind = DdlKind::DropTable;
        op.table_id = table_id;
        tx_ddl_ops_.push_back(std::move(op));
    }
    return {};
}

Result<IndexId> Datastore::CreateIndex(TableId table_id, std::string name, ColId col_id, IndexKind kind) {
    if (IsSystemTableId(table_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied, "Cannot create index on system table '{}'", kSystemModulesTableName);
    }
    Table* tbl = GetTable(table_id);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    IndexDef def{
        .id = next_index_id_++,
        .name = std::move(name),
        .col_id = col_id,
        .kind = kind,
    };
    IndexDef def_copy = def;
    auto res = tbl->AddIndex(std::move(def), blobs_);
    if (!res) return res;

    if (table_id < overlay_pool_.size()) {
        TxTableOverlay& ov = overlay_pool_[table_id];
        if (ov.active && ov.inserts && ov.inserts->RowCount() > 0) {
            auto tx_res = ov.inserts->AddIndex(def_copy, tx_blobs_);
            if (!tx_res) {
                (void)tbl->DropIndex(*res);
                return std::unexpected(tx_res.error());
            }
            if (IsUniqueIndexKind(kind) && !ov.truncated) {
                const TypedIndex* c_idx = tbl->GetIndexById(*res);
                const uint16_t stride = tbl->Schema().fixed_row_size;
                bool dup = false;
                ov.inserts->ForEachRow([&](RowPointer tx_ptr) {
                    if (dup || !c_idx) return;
                    const Page* tp = ov.inserts->GetPage(tx_ptr.GetPageIndex());
                    if (!tp) return;
                    const KeyView k = tp->ExtractKey(ov.inserts->Schema(), tx_ptr.GetPageOffset(),
                                                     col_id, tx_blobs_, key_scratch_);
                    if (k.is_null) return;
                    const RowPointer cptr = c_idx->FindUnique(k);
                    if (!cptr.IsNull() &&
                        !ov.deletes.IsDeleted(cptr.GetPageIndex(), cptr.GetPageOffset(), stride)) {
                        dup = true;
                    }
                });
                if (dup) {
                    (void)ov.inserts->DropIndex(*res);
                    (void)tbl->DropIndex(*res);
                    return MAKE_ERROR(ErrorCode::AlreadyExists,
                                      "Unique constraint violation creating index '{}' on table '{}'",
                                      def_copy.name, tbl->Name());
                }
            }
            ov.pure_inplace_updates = false;
        } else {
            ov.inserts.reset(); // refresh overlay schema on next tx
            if (ov.active) ov.pure_inplace_updates = false;
        }
    }
    BumpSchemaEpoch();

    if (in_tx_) {
        DdlUndoEntry undo{};
        undo.kind = DdlKind::CreateIndex;
        undo.table_id = table_id;
        undo.index_id = *res;
        tx_ddl_undo_.push_back(std::move(undo));

        DdlOp op{};
        op.kind = DdlKind::CreateIndex;
        op.table_id = table_id;
        op.index_def = std::move(def_copy);
        tx_ddl_ops_.push_back(std::move(op));
    }
    return *res;
}

Result<void> Datastore::DropIndex(TableId table_id, IndexId index_id) {
    if (IsSystemTableId(table_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied, "Cannot drop index on system table '{}'", kSystemModulesTableName);
    }
    Table* tbl = GetTable(table_id);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    auto dropped = tbl->DropIndex(index_id);
    if (!dropped) return std::unexpected(dropped.error());

    if (table_id < overlay_pool_.size()) {
        TxTableOverlay& ov = overlay_pool_[table_id];
        if (ov.active && ov.inserts && ov.inserts->RowCount() > 0) {
            (void)ov.inserts->DropIndex(index_id);
            ov.pure_inplace_updates = false;
        } else {
            ov.inserts.reset();
            if (ov.active) ov.pure_inplace_updates = false;
        }
    }
    BumpSchemaEpoch();

    if (in_tx_) {
        DdlUndoEntry undo{};
        undo.kind = DdlKind::DropIndex;
        undo.table_id = table_id;
        undo.index_id = index_id;
        undo.old_index = std::move(*dropped);
        tx_ddl_undo_.push_back(std::move(undo));

        DdlOp op{};
        op.kind = DdlKind::DropIndex;
        op.table_id = table_id;
        op.index_id = index_id;
        tx_ddl_ops_.push_back(std::move(op));
    }
    return {};
}

bool Datastore::HasUncommittedOverlayWrites(TableId table_id) const noexcept {
    if (!in_tx_) return false;
    const TxTableOverlay* ov = FindOverlay(table_id);
    if (!ov) return false;
    return ov->truncated || ov->deletes.deleted_count > 0 ||
           (ov->inserts && ov->inserts->RowCount() > 0);
}

Result<void> Datastore::AlterTableAddColumn(TableId table_id, ColumnDef col, Value default_val) {
    return AlterTableAddColumnImpl(table_id, std::move(col), std::move(default_val), true, true);
}

Result<void> Datastore::AlterTableDropColumn(TableId table_id, ColId col_id) {
    return AlterTableDropColumnImpl(table_id, col_id, true, true);
}

Result<void> Datastore::AlterTableRenameTable(TableId table_id, std::string new_name) {
    return AlterTableRenameTableImpl(table_id, std::move(new_name), true);
}

Result<void> Datastore::AlterTableRenameColumn(TableId table_id, ColId col_id, std::string new_name) {
    return AlterTableRenameColumnImpl(table_id, col_id, std::move(new_name), true);
}

Result<void> Datastore::AlterTableAddColumnImpl(TableId table_id, ColumnDef col, Value default_val,
                                                bool update_indexes, bool record_tx) {
    if (IsSystemTableId(table_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied, "Cannot alter system table '{}'", kSystemModulesTableName);
    }
    Table* tbl = GetTable(table_id);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    if (col.primary_key) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Cannot add primary key column '{}' via AlterTableAddColumn", col.name);
    }
    if (record_tx && HasUncommittedOverlayWrites(table_id)) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Cannot alter table '{}' with uncommitted row changes in active transaction",
                          tbl->Name());
    }
    if (auto dv_res = ValidateDefaultValue(col, default_val); !dv_res) {
        return dv_res;
    }
    if (!col.nullable && std::holds_alternative<std::monostate>(default_val) && tbl->RowCount() > 0) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Non-nullable column '{}' requires a default value on non-empty table '{}'",
                          col.name, tbl->Name());
    }

    const TableSchema& old_schema = tbl->Schema();
    std::vector<ColumnDef> new_cols = old_schema.columns;
    new_cols.push_back(col);
    std::vector<IndexDef> new_indexes = old_schema.indexes;

    auto new_schema_res = TableSchema::Build(table_id, old_schema.name,
                                             std::move(new_cols), std::move(new_indexes));
    if (!new_schema_res) return std::unexpected(new_schema_res.error());

    auto new_tbl = std::make_unique<Table>(std::move(*new_schema_res), SquashedOffset::CommittedState, &page_pool_);
    new_tbl->SetNextAutoInc(tbl->NextAutoInc());

    std::vector<uint8_t> row_buf;
    Result<void> mig_err{};
    tbl->ForEachRow([&](RowPointer ptr) {
        if (!mig_err) return;
        row_buf.clear();
        tbl->ReadRowWbinAppend(ptr, blobs_, row_buf);
        auto vals_res = DecodeWbinRowToValues(old_schema, row_buf);
        if (!vals_res) {
            mig_err = std::unexpected(vals_res.error());
            return;
        }
        vals_res->push_back(default_val);
        auto enc_res = EncodeRowValuesToWbin(new_tbl->Schema(), *vals_res);
        if (!enc_res) {
            mig_err = std::unexpected(enc_res.error());
            return;
        }
        auto ins_res = new_tbl->InsertWbin(*enc_res, blobs_, update_indexes);
        if (!ins_res) {
            mig_err = std::unexpected(ins_res.error());
            return;
        }
    });
    if (!mig_err) {
        new_tbl->Clear(blobs_);
        return mig_err;
    }

    if (record_tx && in_tx_) {
        DdlUndoEntry undo{};
        undo.kind = DdlKind::AlterTableAddCol;
        undo.table_id = table_id;
        undo.old_table = std::move(tables_[table_id]);
        tx_ddl_undo_.push_back(std::move(undo));

        DdlOp op{};
        op.kind = DdlKind::AlterTableAddCol;
        op.table_id = table_id;
        op.col_def = std::move(col);
        op.default_val = std::move(default_val);
        tx_ddl_ops_.push_back(std::move(op));
    } else {
        tables_[table_id]->Clear(blobs_);
    }

    tables_[table_id] = std::move(new_tbl);
    if (table_id < overlay_pool_.size()) {
        overlay_pool_[table_id].inserts.reset();
    }
    BumpSchemaEpoch();
    return {};
}

Result<void> Datastore::AlterTableDropColumnImpl(TableId table_id, ColId col_id,
                                                 bool update_indexes, bool record_tx) {
    if (IsSystemTableId(table_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied, "Cannot alter system table '{}'", kSystemModulesTableName);
    }
    Table* tbl = GetTable(table_id);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    const TableSchema& old_schema = tbl->Schema();
    if (col_id >= old_schema.columns.size()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Column id {} out of range on table '{}'", col_id, tbl->Name());
    }
    if (old_schema.columns.size() <= 1) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Cannot drop the only remaining column of table '{}'", tbl->Name());
    }
    if (old_schema.primary_key_col.has_value() && *old_schema.primary_key_col == col_id) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Cannot drop primary key column '{}' on table '{}'",
                          old_schema.columns[col_id].name, tbl->Name());
    }
    for (const auto& idx : old_schema.indexes) {
        if (idx.col_id == col_id) {
            return MAKE_ERROR(ErrorCode::InvalidArgument,
                              "Cannot drop indexed column '{}' (referenced by index '{}') on table '{}'",
                              old_schema.columns[col_id].name, idx.name, tbl->Name());
        }
    }
    if (record_tx && HasUncommittedOverlayWrites(table_id)) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Cannot alter table '{}' with uncommitted row changes in active transaction",
                          tbl->Name());
    }

    std::vector<ColumnDef> new_cols = old_schema.columns;
    new_cols.erase(new_cols.begin() + static_cast<std::ptrdiff_t>(col_id));

    std::vector<IndexDef> new_indexes = old_schema.indexes;
    for (auto& idx : new_indexes) {
        if (idx.col_id > col_id) {
            --idx.col_id;
        }
    }

    auto new_schema_res = TableSchema::Build(table_id, old_schema.name,
                                             std::move(new_cols), std::move(new_indexes));
    if (!new_schema_res) return std::unexpected(new_schema_res.error());

    auto new_tbl = std::make_unique<Table>(std::move(*new_schema_res), SquashedOffset::CommittedState, &page_pool_);
    new_tbl->SetNextAutoInc(tbl->NextAutoInc());

    std::vector<uint8_t> row_buf;
    Result<void> mig_err{};
    tbl->ForEachRow([&](RowPointer ptr) {
        if (!mig_err) return;
        row_buf.clear();
        tbl->ReadRowWbinAppend(ptr, blobs_, row_buf);
        auto vals_res = DecodeWbinRowToValues(old_schema, row_buf);
        if (!vals_res) {
            mig_err = std::unexpected(vals_res.error());
            return;
        }
        vals_res->erase(vals_res->begin() + static_cast<std::ptrdiff_t>(col_id));
        auto enc_res = EncodeRowValuesToWbin(new_tbl->Schema(), *vals_res);
        if (!enc_res) {
            mig_err = std::unexpected(enc_res.error());
            return;
        }
        auto ins_res = new_tbl->InsertWbin(*enc_res, blobs_, update_indexes);
        if (!ins_res) {
            mig_err = std::unexpected(ins_res.error());
            return;
        }
    });
    if (!mig_err) {
        new_tbl->Clear(blobs_);
        return mig_err;
    }

    if (record_tx && in_tx_) {
        DdlUndoEntry undo{};
        undo.kind = DdlKind::AlterTableDropCol;
        undo.table_id = table_id;
        undo.old_table = std::move(tables_[table_id]);
        tx_ddl_undo_.push_back(std::move(undo));

        DdlOp op{};
        op.kind = DdlKind::AlterTableDropCol;
        op.table_id = table_id;
        op.col_id = col_id;
        tx_ddl_ops_.push_back(std::move(op));
    } else {
        tables_[table_id]->Clear(blobs_);
    }

    tables_[table_id] = std::move(new_tbl);
    if (table_id < overlay_pool_.size()) {
        overlay_pool_[table_id].inserts.reset();
    }
    BumpSchemaEpoch();
    return {};
}

Result<void> Datastore::AlterTableRenameTableImpl(TableId table_id, std::string new_name, bool record_tx) {
    if (IsSystemTableId(table_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied, "Cannot rename system table '{}'", kSystemModulesTableName);
    }
    if (IsReservedSystemTableName(new_name)) {
        return MAKE_ERROR(ErrorCode::AccessDenied,
                          "Table name '{}' is reserved for the WhiskDB system catalog", new_name);
    }
    Table* tbl = GetTable(table_id);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    if (new_name.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "New table name cannot be empty");
    }
    if (tbl->Name() == new_name) {
        return {};
    }
    if (name_to_table_.Find(std::string_view(new_name)) != nullptr) {
        return MAKE_ERROR(ErrorCode::AlreadyExists, "Table '{}' already exists", new_name);
    }

    std::string old_name = tbl->Name();
    name_to_table_.Erase(std::string_view(old_name));
    name_to_table_.Emplace(new_name, table_id);
    tbl->MutableSchema().name = new_name;
    if (table_id < overlay_pool_.size() && overlay_pool_[table_id].inserts) {
        overlay_pool_[table_id].inserts->MutableSchema().name = new_name;
    }
    BumpSchemaEpoch();

    if (record_tx && in_tx_) {
        DdlUndoEntry undo{};
        undo.kind = DdlKind::AlterTableRenameTable;
        undo.table_id = table_id;
        undo.old_name = std::move(old_name);
        tx_ddl_undo_.push_back(std::move(undo));

        DdlOp op{};
        op.kind = DdlKind::AlterTableRenameTable;
        op.table_id = table_id;
        op.new_name = std::move(new_name);
        tx_ddl_ops_.push_back(std::move(op));
    }
    return {};
}

Result<void> Datastore::AlterTableRenameColumnImpl(TableId table_id, ColId col_id,
                                                   std::string new_name, bool record_tx) {
    if (IsSystemTableId(table_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied, "Cannot alter system table '{}'", kSystemModulesTableName);
    }
    Table* tbl = GetTable(table_id);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    if (col_id >= tbl->Schema().columns.size()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Column id {} out of range on table '{}'", col_id, tbl->Name());
    }
    if (new_name.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "New column name cannot be empty");
    }
    if (tbl->Schema().columns[col_id].name == new_name) {
        return {};
    }
    if (tbl->Schema().FindColumn(new_name).has_value()) {
        return MAKE_ERROR(ErrorCode::AlreadyExists,
                          "Column '{}' already exists on table '{}'", new_name, tbl->Name());
    }

    std::string old_name = tbl->Schema().columns[col_id].name;
    tbl->MutableSchema().columns[col_id].name = new_name;
    if (table_id < overlay_pool_.size() && overlay_pool_[table_id].inserts &&
        col_id < overlay_pool_[table_id].inserts->Schema().columns.size()) {
        overlay_pool_[table_id].inserts->MutableSchema().columns[col_id].name = new_name;
    }
    BumpSchemaEpoch();

    if (record_tx && in_tx_) {
        DdlUndoEntry undo{};
        undo.kind = DdlKind::AlterTableRenameCol;
        undo.table_id = table_id;
        undo.col_id = col_id;
        undo.old_name = std::move(old_name);
        tx_ddl_undo_.push_back(std::move(undo));

        DdlOp op{};
        op.kind = DdlKind::AlterTableRenameCol;
        op.table_id = table_id;
        op.col_id = col_id;
        op.new_name = std::move(new_name);
        tx_ddl_ops_.push_back(std::move(op));
    }
    return {};
}

std::optional<TableId> Datastore::FindTableId(std::string_view name) const noexcept {
    const TableId* p = name_to_table_.Find(name);
    if (p) return *p;
    if (name == kSystemModulesTableName && system_modules_table_) {
        return kSystemModulesTableId;
    }
    return std::nullopt;
}

std::optional<IndexId> Datastore::FindIndexId(TableId table_id, std::string_view name) const noexcept {
    const Table* tbl = GetTable(table_id);
    if (!tbl) return std::nullopt;
    const auto slot = tbl->Schema().FindIndexSlotByName(name);
    if (!slot) return std::nullopt;
    return tbl->Schema().indexes[*slot].id;
}

std::vector<const TableSchema*> Datastore::ListSchemas(bool include_system) const {
    std::vector<const TableSchema*> out;
    out.reserve(live_table_count_ + (include_system ? 1 : 0));
    for (const auto& t : tables_) {
        if (t) out.push_back(&t->Schema());
    }
    if (include_system && system_modules_table_) {
        out.push_back(&system_modules_table_->Schema());
    }
    return out;
}

std::vector<const TableSchema*> Datastore::ListSystemSchemas() const {
    std::vector<const TableSchema*> out;
    if (system_modules_table_) {
        out.push_back(&system_modules_table_->Schema());
    }
    return out;
}

void Datastore::BeginTx() {
    D_ASSERT(!in_tx_);
    in_tx_ = true;
}

Datastore::TxTableOverlay& Datastore::GetOrCreateOverlay(TableId table_id) {
    if (table_id >= overlay_pool_.size()) {
        overlay_pool_.resize(table_id + 1);
    }
    TxTableOverlay& ov = overlay_pool_[table_id];
    if (!ov.active) {
        ov.table_id = table_id;
        ov.active = true;
        ov.truncated = false;
        ov.pure_inplace_updates = true;
        active_overlay_ids_.push_back(table_id);
    }
    return ov;
}

const Datastore::TxTableOverlay* Datastore::FindOverlay(TableId table_id) const noexcept {
    if (table_id >= overlay_pool_.size()) return nullptr;
    const TxTableOverlay& ov = overlay_pool_[table_id];
    return ov.active ? &ov : nullptr;
}

bool Datastore::IsCommittedRowDeleted(TableId table_id, RowPointer ptr, uint16_t stride) const noexcept {
    if (!in_tx_ || active_overlay_ids_.empty()) return false;
    const TxTableOverlay* ov = FindOverlay(table_id);
    if (!ov) return false;
    if (ov->truncated) return true;
    return ov->deletes.IsDeleted(ptr.GetPageIndex(), ptr.GetPageOffset(), stride);
}

void Datastore::RollbackTx() noexcept {
    if (!in_tx_) return;
    for (TableId tid : active_overlay_ids_) {
        TxTableOverlay& ov = overlay_pool_[tid];
        if (ov.inserts) ov.inserts->ClearRetainCapacity(tx_blobs_);
        ov.deletes.Clear();
        ov.inplace_pairs.clear();
        ov.truncated = false;
        ov.pure_inplace_updates = true;
        ov.active = false;
    }
    active_overlay_ids_.clear();
    tx_blobs_.Clear();

    const bool had_ddl = !tx_ddl_undo_.empty();
    for (auto it = tx_ddl_undo_.rbegin(); it != tx_ddl_undo_.rend(); ++it) {
        DdlUndoEntry& e = *it;
        switch (e.kind) {
            case DdlKind::CreateTable:
                if (e.table_id < tables_.size() && tables_[e.table_id]) {
                    name_to_table_.Erase(std::string_view(tables_[e.table_id]->Name()));
                    tables_[e.table_id]->Clear(blobs_);
                    tables_[e.table_id].reset();
                    --live_table_count_;
                }
                if (e.table_id < overlay_pool_.size()) {
                    overlay_pool_[e.table_id].inserts.reset();
                }
                break;
            case DdlKind::DropTable:
                if (e.old_table) {
                    if (e.table_id >= tables_.size()) {
                        tables_.resize(e.table_id + 1);
                    }
                    name_to_table_.Emplace(e.old_table->Name(), e.table_id);
                    tables_[e.table_id] = std::move(e.old_table);
                    ++live_table_count_;
                }
                if (e.table_id < overlay_pool_.size()) {
                    overlay_pool_[e.table_id].inserts.reset();
                }
                break;
            case DdlKind::CreateIndex:
                if (Table* tbl = GetTable(e.table_id)) {
                    (void)tbl->DropIndex(e.index_id);
                }
                if (e.table_id < overlay_pool_.size()) {
                    overlay_pool_[e.table_id].inserts.reset();
                }
                break;
            case DdlKind::DropIndex:
                if (Table* tbl = GetTable(e.table_id)) {
                    if (e.old_index) {
                        (void)tbl->AddIndex(std::move(*e.old_index), blobs_);
                    }
                }
                if (e.table_id < overlay_pool_.size()) {
                    overlay_pool_[e.table_id].inserts.reset();
                }
                break;
            case DdlKind::AlterTableAddCol:
            case DdlKind::AlterTableDropCol:
                if (e.table_id < tables_.size()) {
                    if (tables_[e.table_id]) {
                        tables_[e.table_id]->Clear(blobs_);
                    }
                    tables_[e.table_id] = std::move(e.old_table);
                }
                if (e.table_id < overlay_pool_.size()) {
                    overlay_pool_[e.table_id].inserts.reset();
                }
                break;
            case DdlKind::AlterTableRenameTable:
                if (Table* tbl = GetTable(e.table_id)) {
                    name_to_table_.Erase(std::string_view(tbl->Name()));
                    tbl->MutableSchema().name = e.old_name;
                    name_to_table_.Emplace(e.old_name, e.table_id);
                    if (e.table_id < overlay_pool_.size() && overlay_pool_[e.table_id].inserts) {
                        overlay_pool_[e.table_id].inserts->MutableSchema().name = e.old_name;
                    }
                }
                break;
            case DdlKind::AlterTableRenameCol:
                if (Table* tbl = GetTable(e.table_id)) {
                    if (e.col_id < tbl->Schema().columns.size()) {
                        tbl->MutableSchema().columns[e.col_id].name = e.old_name;
                        if (e.table_id < overlay_pool_.size() && overlay_pool_[e.table_id].inserts &&
                            e.col_id < overlay_pool_[e.table_id].inserts->Schema().columns.size()) {
                            overlay_pool_[e.table_id].inserts->MutableSchema().columns[e.col_id].name = e.old_name;
                        }
                    }
                }
                break;
        }
    }
    if (had_ddl) {
        BumpSchemaEpoch();
    }
    tx_ddl_undo_.clear();
    tx_ddl_ops_.clear();
    in_tx_ = false;
}

Result<TxDiff> Datastore::CommitTx(bool emit_all_diffs,
                                   const std::function<bool(TableId)>& need_table_diff) {
    D_ASSERT(in_tx_);
    TxDiff diff;

    // Zero-cost fast path for read-only / empty transactions
    if (active_overlay_ids_.empty() && tx_ddl_ops_.empty()) {
        tx_ddl_undo_.clear();
        in_tx_ = false;
        return diff;
    }

    const lsn_t new_lsn = ++current_lsn_;
    diff.lsn = new_lsn;
    if (!tx_ddl_ops_.empty()) {
        diff.ddl_ops = std::move(tx_ddl_ops_);
        tx_ddl_ops_.clear();
    }

    // Release blobs & pages owned by dropped/replaced tables in DDL undo log
    for (auto& u : tx_ddl_undo_) {
        if (u.old_table) {
            u.old_table->Clear(blobs_);
        }
    }
    tx_ddl_undo_.clear();

    for (TableId tid : active_overlay_ids_) {
        TxTableOverlay& ov = overlay_pool_[tid];
        ov.active = false;
        Table* committed = GetTable(tid);
        if (!committed) {
            if (ov.inserts) ov.inserts->ClearRetainCapacity(tx_blobs_);
            ov.deletes.Clear();
            ov.inplace_pairs.clear();
            ov.truncated = false;
            ov.pure_inplace_updates = true;
            continue;
        }

        const bool want_diff = emit_all_diffs || (need_table_diff && need_table_diff(tid));
        const bool has_deletes = (ov.deletes.deleted_count > 0);
        const bool has_inserts = (ov.inserts && ov.inserts->RowCount() > 0);
        if (!ov.truncated && !has_deletes && !has_inserts) {
            ov.inplace_pairs.clear();
            ov.pure_inplace_updates = true;
            continue;
        }

        const TableSchema& schema = committed->Schema();
        const uint16_t stride = schema.fixed_row_size;

        // ULTRA-FAST IN-PLACE COMMIT PATH for pure fixed-width same-key updates!
        // Zero index erase, zero index insert, zero page alloc — just direct slot memcpy!
        if (!ov.truncated && ov.pure_inplace_updates && schema.static_layout.has_value() &&
            !ov.inplace_pairs.empty() &&
            ov.inplace_pairs.size() == ov.deletes.deleted_count &&
            ov.inserts && ov.inplace_pairs.size() == ov.inserts->RowCount()) {
            const StaticLayout& layout = *schema.static_layout;
            const size_t wlen = layout.wbin_size;
            TableDelta delta;
            if (want_diff) {
                delta.table_id = tid;
                delta.deleted_rows.resize(ov.inplace_pairs.size() * wlen);
                delta.inserted_rows.resize(ov.inplace_pairs.size() * wlen);
                delta.deleted_count = static_cast<uint32_t>(ov.inplace_pairs.size());
                delta.inserted_count = static_cast<uint32_t>(ov.inplace_pairs.size());
            }

            auto& c_pages = committed->MutablePages();
            const auto& tx_pages = ov.inserts->Pages();
            size_t d_off = 0;
            for (const InPlacePair& pair : ov.inplace_pairs) {
                Page* cp = c_pages[pair.committed_ptr.GetPageIndex()].get();
                const Page* tp = tx_pages[pair.tx_ptr.GetPageIndex()].get();
                uint8_t* c_slot = cp->RowSlotPtr(pair.committed_ptr.GetPageOffset());
                const uint8_t* t_slot = tp->RowSlotPtr(pair.tx_ptr.GetPageOffset());
                if (want_diff) {
                    layout.ReadPageToWbin(c_slot, delta.deleted_rows.data() + d_off);
                    layout.ReadPageToWbin(t_slot, delta.inserted_rows.data() + d_off);
                    d_off += wlen;
                }
                std::memcpy(c_slot, t_slot, stride);
                cp->header.has_hash = 0;
            }

            ov.inserts->ClearRetainCapacity(tx_blobs_);
            ov.deletes.Clear();
            ov.inplace_pairs.clear();
            ov.pure_inplace_updates = true;
            if (want_diff) {
                diff.tables.push_back(std::move(delta));
            }
            continue;
        }

        TableDelta delta;
        delta.table_id = tid;
        delta.truncated = ov.truncated;

        if (ov.truncated) {
            committed->Clear(blobs_);
        } else if (has_deletes) {
            for (PageIndex pi : ov.deletes.touched_pages) {
                const auto& bits = ov.deletes.page_bits[pi];
                for (size_t wi = 0; wi < bits.size(); ++wi) {
                    uint64_t word = bits[wi];
                    while (word != 0) {
                        const unsigned b = static_cast<unsigned>(std::countr_zero(word));
                        const PageOffset off = static_cast<PageOffset>((wi * 64 + b) * stride);
                        const RowPointer ptr = RowPointer::Make(SquashedOffset::CommittedState, pi, off);
                        if (want_diff) {
                            committed->ReadRowWbinAppend(ptr, blobs_, delta.deleted_rows);
                            ++delta.deleted_count;
                        }
                        committed->DeleteByPtr(ptr, blobs_, true);
                        word &= (word - 1);
                    }
                }
            }
        }

        if (has_inserts) {
            if (schema.static_layout.has_value() && schema.static_layout->is_identity) {
                const size_t wlen = schema.static_layout->wbin_size;
                if (want_diff) {
                    delta.inserted_rows.reserve(ov.inserts->RowCount() * wlen);
                }
                for (const auto& tp_ptr : ov.inserts->Pages()) {
                    const Page* tp = tp_ptr.get();
                    if (!tp || tp->IsEmpty()) continue;
                    tp->ForEachSlot([&](PageOffset off) {
                        auto slot_span = std::span<const uint8_t>(tp->RowSlotPtr(off), wlen);
                        (void)committed->InsertWbin(slot_span, blobs_, true, true);
                        if (want_diff) {
                            const size_t old = delta.inserted_rows.size();
                            delta.inserted_rows.resize(old + wlen);
                            std::memcpy(delta.inserted_rows.data() + old, slot_span.data(), wlen);
                            ++delta.inserted_count;
                        }
                    });
                }
            } else if (schema.static_layout.has_value()) {
                const size_t wlen = schema.static_layout->wbin_size;
                commit_row_buf_.resize(wlen);
                if (want_diff) {
                    delta.inserted_rows.reserve(ov.inserts->RowCount() * wlen);
                }
                ov.inserts->ForEachRow([&](RowPointer tx_ptr) {
                    ov.inserts->ReadRowWbinInto(tx_ptr, tx_blobs_, commit_row_buf_.data(), wlen);
                    (void)committed->InsertWbin(commit_row_buf_, blobs_, true, true);
                    if (want_diff) {
                        const size_t old = delta.inserted_rows.size();
                        delta.inserted_rows.resize(old + wlen);
                        std::memcpy(delta.inserted_rows.data() + old, commit_row_buf_.data(), wlen);
                        ++delta.inserted_count;
                    }
                });
            } else {
                ov.inserts->ForEachRow([&](RowPointer tx_ptr) {
                    commit_row_buf_.clear();
                    ov.inserts->ReadRowWbinAppend(tx_ptr, tx_blobs_, commit_row_buf_);
                    (void)committed->InsertWbin(commit_row_buf_, blobs_, true, true);
                    if (want_diff) {
                        delta.inserted_rows.insert(delta.inserted_rows.end(),
                                                   commit_row_buf_.begin(), commit_row_buf_.end());
                        ++delta.inserted_count;
                    }
                });
            }
            ov.inserts->ClearRetainCapacity(tx_blobs_);
        }

        ov.deletes.Clear();
        ov.inplace_pairs.clear();
        ov.truncated = false;
        ov.pure_inplace_updates = true;
        if (want_diff && (delta.truncated || delta.inserted_count > 0 || delta.deleted_count > 0)) {
            diff.tables.push_back(std::move(delta));
        }
    }

    if (tx_blobs_.Size() > 0) tx_blobs_.Clear();
    active_overlay_ids_.clear();
    in_tx_ = false;
    return diff;
}

Result<RowPointer> Datastore::InsertRowMut(TableId table_id, std::span<uint8_t> wbin_mut) {
    if (IsSystemTableId(table_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied,
                          "Direct datastore mutation of system table '{}' is not allowed", kSystemModulesTableName);
    }
    Table* committed = GetTable(table_id);
    if (!committed) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }

    const TableSchema& schema = committed->Schema();
    auto val_res = ValidateWbinRow(schema, wbin_mut);
    if (!val_res) return std::unexpected(val_res.error());
    std::span<uint8_t> row_span = wbin_mut.subspan(0, *val_res);

    // Handle auto_inc column if non-null and value is 0
    if (schema.auto_inc_col) {
        const ColId ac = *schema.auto_inc_col;
        const bool is_null = schema.has_nullable && schema.null_bitmap_bytes > 0 &&
                             ((row_span[ac >> 3] & static_cast<uint8_t>(1U << (ac & 7))) != 0);
        if (!is_null) {
            size_t off = 0;
            if (!schema.has_varlen) {
                off = schema.col_wbin_offsets[ac];
            } else {
                off = schema.null_bitmap_bytes;
                for (ColId i = 0; i < ac; ++i) {
                    if (IsVarLenType(schema.columns[i].type)) {
                        uint32_t len = 0;
                        std::memcpy(&len, row_span.data() + off, 4);
                        off += 4 + len;
                    } else {
                        off += FixedTypeSize(schema.columns[i].type);
                    }
                }
            }
            const ColumnType t = schema.columns[ac].type;
            if (t == ColumnType::U64) {
                uint64_t cur = 0;
                std::memcpy(&cur, row_span.data() + off, 8);
                if (cur == 0) {
                    const uint64_t next_id = committed->NextAutoInc();
                    committed->SetNextAutoInc(next_id + 1);
                    std::memcpy(row_span.data() + off, &next_id, 8);
                } else if (cur >= committed->NextAutoInc() && cur < std::numeric_limits<uint64_t>::max()) {
                    committed->SetNextAutoInc(cur + 1);
                }
            } else if (t == ColumnType::I64) {
                int64_t cur = 0;
                std::memcpy(&cur, row_span.data() + off, 8);
                if (cur == 0) {
                    const int64_t next_id = static_cast<int64_t>(committed->NextAutoInc());
                    committed->SetNextAutoInc(static_cast<uint64_t>(next_id) + 1);
                    std::memcpy(row_span.data() + off, &next_id, 8);
                } else if (cur > 0 && static_cast<uint64_t>(cur) >= committed->NextAutoInc()) {
                    committed->SetNextAutoInc(static_cast<uint64_t>(cur) + 1);
                }
            } else if (t == ColumnType::U32) {
                uint32_t cur = 0;
                std::memcpy(&cur, row_span.data() + off, 4);
                if (cur == 0) {
                    const uint32_t next_id = static_cast<uint32_t>(committed->NextAutoInc());
                    committed->SetNextAutoInc(static_cast<uint64_t>(next_id) + 1);
                    std::memcpy(row_span.data() + off, &next_id, 4);
                } else if (static_cast<uint64_t>(cur) >= committed->NextAutoInc()) {
                    committed->SetNextAutoInc(static_cast<uint64_t>(cur) + 1);
                }
            } else if (t == ColumnType::I32) {
                int32_t cur = 0;
                std::memcpy(&cur, row_span.data() + off, 4);
                if (cur == 0) {
                    const int32_t next_id = static_cast<int32_t>(committed->NextAutoInc());
                    committed->SetNextAutoInc(static_cast<uint64_t>(next_id) + 1);
                    std::memcpy(row_span.data() + off, &next_id, 4);
                } else if (cur > 0 && static_cast<uint64_t>(cur) >= committed->NextAutoInc()) {
                    committed->SetNextAutoInc(static_cast<uint64_t>(cur) + 1);
                }
            }
        }
    }

    if (!in_tx_) {
        return committed->InsertWbin(row_span, blobs_, true);
    }

    TxTableOverlay& ov = GetOrCreateOverlay(table_id);
    ov.pure_inplace_updates = false;
    if (!ov.inserts) {
        ov.inserts = std::make_unique<Table>(schema, SquashedOffset::TxState, &page_pool_, true);
    }

    // Check unique constraints against BOTH committed (non-deleted) and tx-local inserts
    const uint16_t stride = schema.fixed_row_size;
    if (!ov.truncated) {
        for (const auto& idx : committed->Indexes()) {
            if (!idx.IsUnique()) continue;
            const KeyView k = ExtractKeyFromWbin(schema, idx.Def().col_id, row_span);
            if (k.is_null) continue;
            const RowPointer cptr = idx.FindUnique(k);
            if (cptr && !ov.deletes.IsDeleted(cptr.GetPageIndex(), cptr.GetPageOffset(), stride)) {
                return MAKE_ERROR(ErrorCode::AlreadyExists,
                                  "Unique constraint violation on table '{}' index '{}'",
                                  schema.name, idx.Def().name);
            }
        }
    }

    return ov.inserts->InsertWbin(row_span, tx_blobs_, true);
}

Result<RowPointer> Datastore::InsertRow(TableId table_id, std::span<const uint8_t> wbin) {
    Table* committed = GetTable(table_id);
    if (!committed) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    const TableSchema& schema = committed->Schema();
    auto val_res = ValidateWbinRow(schema, wbin);
    if (!val_res) return std::unexpected(val_res.error());
    std::span<const uint8_t> row_span = wbin.subspan(0, *val_res);

    if (schema.auto_inc_col) {
        std::vector<uint8_t> copy(row_span.begin(), row_span.end());
        return InsertRowMut(table_id, std::span<uint8_t>(copy));
    }

    if (!in_tx_) {
        return committed->InsertWbin(row_span, blobs_, true);
    }

    TxTableOverlay& ov = GetOrCreateOverlay(table_id);
    ov.pure_inplace_updates = false;
    if (!ov.inserts) {
        ov.inserts = std::make_unique<Table>(schema, SquashedOffset::TxState, &page_pool_, true);
    }

    const uint16_t stride = schema.fixed_row_size;
    if (!ov.truncated) {
        for (const auto& idx : committed->Indexes()) {
            if (!idx.IsUnique()) continue;
            const KeyView k = ExtractKeyFromWbin(schema, idx.Def().col_id, row_span);
            if (k.is_null) continue;
            const RowPointer cptr = idx.FindUnique(k);
            if (cptr && !ov.deletes.IsDeleted(cptr.GetPageIndex(), cptr.GetPageOffset(), stride)) {
                return MAKE_ERROR(ErrorCode::AlreadyExists,
                                  "Unique constraint violation on table '{}' index '{}'",
                                  schema.name, idx.Def().name);
            }
        }
    }

    return ov.inserts->InsertWbin(row_span, tx_blobs_, true);
}

Result<uint32_t> Datastore::InsertBatch(TableId table_id, std::span<const uint8_t> packed_wbin) {
    if (IsSystemTableId(table_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied,
                          "Direct datastore mutation of system table '{}' is not allowed", kSystemModulesTableName);
    }
    Table* committed = GetTable(table_id);
    if (!committed) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    if (packed_wbin.empty()) return 0;
    const TableSchema& schema = committed->Schema();
    size_t pos = 0;
    uint32_t count = 0;

    // Fast path for fixed-width tables without auto_inc inside or outside tx
    if (schema.static_layout.has_value() && !schema.auto_inc_col.has_value()) {
        const size_t wlen = schema.static_layout->wbin_size;
        if (packed_wbin.size() % wlen != 0) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Packed batch size not a multiple of row size {}", wlen);
        }
        const uint32_t n = static_cast<uint32_t>(packed_wbin.size() / wlen);
        if (!in_tx_) {
            for (uint32_t i = 0; i < n; ++i) {
                auto r = committed->InsertWbin(packed_wbin.subspan(i * wlen, wlen), blobs_, true);
                if (!r) return std::unexpected(r.error());
            }
            return n;
        }
        TxTableOverlay& ov = GetOrCreateOverlay(table_id);
        ov.pure_inplace_updates = false;
        if (!ov.inserts) {
            ov.inserts = std::make_unique<Table>(schema, SquashedOffset::TxState, &page_pool_, true);
        }
        const uint16_t stride = schema.fixed_row_size;
        const bool has_committed_rows = (!ov.truncated && committed->RowCount() > 0);
        for (uint32_t i = 0; i < n; ++i) {
            auto row = packed_wbin.subspan(i * wlen, wlen);
            if (has_committed_rows) {
                for (const auto& idx : committed->Indexes()) {
                    if (!idx.IsUnique()) continue;
                    const KeyView k = ExtractKeyFromWbin(schema, idx.Def().col_id, row);
                    if (k.is_null) continue;
                    const RowPointer cptr = idx.FindUnique(k);
                    if (cptr && !ov.deletes.IsDeleted(cptr.GetPageIndex(), cptr.GetPageOffset(), stride)) {
                        return MAKE_ERROR(ErrorCode::AlreadyExists, "Unique constraint violation in InsertBatch");
                    }
                }
            }
            auto r = ov.inserts->InsertWbin(row, tx_blobs_, true);
            if (!r) return std::unexpected(r.error());
        }
        return n;
    }

    while (pos < packed_wbin.size()) {
        auto rem = packed_wbin.subspan(pos);
        auto len_res = ValidateWbinRow(schema, rem);
        if (!len_res) return std::unexpected(len_res.error());
        auto ins_res = InsertRow(table_id, rem.subspan(0, *len_res));
        if (!ins_res) return std::unexpected(ins_res.error());
        pos += *len_res;
        ++count;
    }
    return count;
}

Result<bool> Datastore::UpdateByUniqueIndex(TableId table_id, IndexId index_id,
                                            std::span<const uint8_t> wbin_row) {
    if (IsSystemTableId(table_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied,
                          "Direct datastore mutation of system table '{}' is not allowed", kSystemModulesTableName);
    }
    Table* committed = GetTable(table_id);
    if (!committed) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    const TypedIndex* idx = committed->GetIndexById(index_id);
    if (!idx || !idx->IsUnique()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Index {} is not a unique index on table '{}'",
                          index_id, committed->Name());
    }
    const TableSchema& schema = committed->Schema();
    auto val_res = ValidateWbinRow(schema, wbin_row);
    if (!val_res) return std::unexpected(val_res.error());
    auto row = wbin_row.subspan(0, *val_res);

    const KeyView key = ExtractKeyFromWbin(schema, idx->Def().col_id, row);
    if (key.is_null) return false;

    if (!in_tx_) {
        const RowPointer ptr = idx->FindUnique(key);
        if (ptr.IsNull()) return false;
        if (committed->TryUpdateFixedInPlace(ptr, row, blobs_)) {
            return true;
        }
        // Validate all unique constraints before mutating committed state
        if (committed->IndexCount() > 1) {
            if (auto chk = CheckUniqueConstraintsCommitted(*committed, ptr, row); !chk) {
                return std::unexpected(chk.error());
            }
        }
        committed->DeleteByPtr(ptr, blobs_, true);
        auto r = committed->InsertWbin(row, blobs_, true);
        if (!r) return std::unexpected(r.error());
        return true;
    }

    TxTableOverlay& ov = GetOrCreateOverlay(table_id);
    const uint16_t stride = schema.fixed_row_size;
    const bool can_track_inplace = schema.static_layout.has_value() && (committed->IndexCount() == 1);

    // 1. Check tx-local inserts first
    if (ov.inserts) {
        const TypedIndex* tx_idx = ov.inserts->GetIndexById(index_id);
        if (tx_idx) {
            const RowPointer tx_ptr = tx_idx->FindUnique(key);
            if (!tx_ptr.IsNull()) {
                if (ov.inserts->TryUpdateFixedInPlace(tx_ptr, row, tx_blobs_)) {
                    if (!can_track_inplace) ov.pure_inplace_updates = false;
                    return true;
                }
                // Validate ALL unique indexes against BOTH committed (non-deleted) and tx-local inserts
                // BEFORE mutating ov.inserts!
                for (const auto& uidx : committed->Indexes()) {
                    if (!uidx.IsUnique()) continue;
                    const KeyView uk = ExtractKeyFromWbin(schema, uidx.Def().col_id, row);
                    if (uk.is_null) continue;
                    if (!ov.truncated) {
                        const RowPointer c_other = uidx.FindUnique(uk);
                        if (!c_other.IsNull() &&
                            !ov.deletes.IsDeleted(c_other.GetPageIndex(), c_other.GetPageOffset(), stride)) {
                            return MAKE_ERROR(ErrorCode::AlreadyExists,
                                              "Unique constraint violation on table '{}' index '{}'",
                                              schema.name, uidx.Def().name);
                        }
                    }
                    if (const TypedIndex* tx_uidx = ov.inserts->GetIndexById(uidx.Def().id)) {
                        const RowPointer tx_other = tx_uidx->FindUnique(uk);
                        if (!tx_other.IsNull() && tx_other != tx_ptr) {
                            return MAKE_ERROR(ErrorCode::AlreadyExists,
                                              "Unique constraint violation on table '{}' index '{}'",
                                              schema.name, uidx.Def().name);
                        }
                    }
                }
                ov.pure_inplace_updates = false;
                ov.inserts->DeleteByPtr(tx_ptr, tx_blobs_, true);
                auto r = ov.inserts->InsertWbin(row, tx_blobs_, true);
                if (!r) return std::unexpected(r.error());
                return true;
            }
        }
    }

    // 2. Check committed state
    if (ov.truncated) return false;
    const RowPointer cptr = idx->FindUnique(key);
    if (cptr.IsNull() || ov.deletes.IsDeleted(cptr.GetPageIndex(), cptr.GetPageOffset(), stride)) {
        return false;
    }

    // Validate ALL secondary unique indexes against BOTH committed (non-deleted, ignoring cptr)
    // and tx-local inserts BEFORE touching ov.deletes!
    if (committed->IndexCount() > 1) {
        for (const auto& uidx : committed->Indexes()) {
            if (!uidx.IsUnique()) continue;
            if (uidx.Def().id == index_id) continue;
            const KeyView uk = ExtractKeyFromWbin(schema, uidx.Def().col_id, row);
            if (uk.is_null) continue;
            const RowPointer other = uidx.FindUnique(uk);
            if (!other.IsNull() && other != cptr &&
                !ov.deletes.IsDeleted(other.GetPageIndex(), other.GetPageOffset(), stride)) {
                return MAKE_ERROR(ErrorCode::AlreadyExists,
                                  "Unique constraint violation on table '{}' index '{}'",
                                  schema.name, uidx.Def().name);
            }
            if (ov.inserts && ov.inserts->RowCount() > 0) {
                if (const TypedIndex* tx_uidx = ov.inserts->GetIndexById(uidx.Def().id)) {
                    if (!tx_uidx->FindUnique(uk).IsNull()) {
                        return MAKE_ERROR(ErrorCode::AlreadyExists,
                                          "Unique constraint violation on table '{}' index '{}'",
                                          schema.name, uidx.Def().name);
                    }
                }
            }
        }
    }

    if (!ov.inserts) {
        ov.inserts = std::make_unique<Table>(schema, SquashedOffset::TxState, &page_pool_, true);
    }
    auto r = ov.inserts->InsertWbin(row, tx_blobs_, true);
    if (!r) return std::unexpected(r.error());
    ov.deletes.MarkDeleted(cptr.GetPageIndex(), cptr.GetPageOffset(), stride);
    if (can_track_inplace) {
        ov.inplace_pairs.push_back(InPlacePair{cptr, *r});
    } else {
        ov.pure_inplace_updates = false;
    }
    return true;
}

Result<uint32_t> Datastore::UpdateBatchByUniqueIndex(TableId table_id, IndexId index_id,
                                                     std::span<const uint8_t> packed_wbin) {
    if (IsSystemTableId(table_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied,
                          "Direct datastore mutation of system table '{}' is not allowed", kSystemModulesTableName);
    }
    Table* committed = GetTable(table_id);
    if (!committed) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    if (packed_wbin.empty()) return 0;
    const TableSchema& schema = committed->Schema();
    const TypedIndex* idx = committed->GetIndexById(index_id);
    if (!idx || !idx->IsUnique()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Index {} is not unique", index_id);
    }

    uint32_t updated = 0;
    if (schema.static_layout.has_value()) {
        const size_t wlen = schema.static_layout->wbin_size;
        if (packed_wbin.size() % wlen != 0) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "UpdateBatch size not multiple of row size");
        }
        const uint32_t n = static_cast<uint32_t>(packed_wbin.size() / wlen);
        const ColId key_col = idx->Def().col_id;
        const bool multi_index = (committed->IndexCount() > 1);

        // Direct non-tx ultra-fast path
        if (!in_tx_) {
            for (uint32_t i = 0; i < n; ++i) {
                auto row = packed_wbin.subspan(i * wlen, wlen);
                const KeyView k = ExtractKeyFromWbin(schema, key_col, row);
                if (k.is_null) continue;
                const RowPointer ptr = idx->FindUnique(k);
                if (ptr.IsNull()) continue;
                if (!committed->TryUpdateFixedInPlace(ptr, row, blobs_)) {
                    if (multi_index) {
                        if (auto chk = CheckUniqueConstraintsCommitted(*committed, ptr, row); !chk) {
                            return std::unexpected(chk.error());
                        }
                    }
                    committed->DeleteByPtr(ptr, blobs_, true);
                    auto r = committed->InsertWbin(row, blobs_, true);
                    if (!r) return std::unexpected(r.error());
                }
                ++updated;
            }
            return updated;
        }

        // In-tx batched path (hoists overlay & index lookup out of loop!)
        TxTableOverlay& ov = GetOrCreateOverlay(table_id);
        if (!ov.inserts) {
            ov.inserts = std::make_unique<Table>(schema, SquashedOffset::TxState, &page_pool_, true);
        }
        const TypedIndex* tx_idx = ov.inserts->GetIndexById(index_id);
        const uint16_t stride = schema.fixed_row_size;
        const bool track_inplace = !multi_index;
        if (track_inplace) ov.inplace_pairs.reserve(ov.inplace_pairs.size() + n);
        else ov.pure_inplace_updates = false;

        for (uint32_t i = 0; i < n; ++i) {
            auto row = packed_wbin.subspan(i * wlen, wlen);
            const KeyView k = ExtractKeyFromWbin(schema, key_col, row);
            if (k.is_null) continue;
            const RowPointer tx_ptr = tx_idx ? tx_idx->FindUnique(k) : RowPointer::Null();
            if (!tx_ptr.IsNull()) {
                if (!ov.inserts->TryUpdateFixedInPlace(tx_ptr, row, tx_blobs_)) {
                    for (const auto& uidx : committed->Indexes()) {
                        if (!uidx.IsUnique()) continue;
                        const KeyView uk = ExtractKeyFromWbin(schema, uidx.Def().col_id, row);
                        if (uk.is_null) continue;
                        if (!ov.truncated) {
                            const RowPointer c_other = uidx.FindUnique(uk);
                            if (!c_other.IsNull() &&
                                !ov.deletes.IsDeleted(c_other.GetPageIndex(), c_other.GetPageOffset(), stride)) {
                                return MAKE_ERROR(ErrorCode::AlreadyExists,
                                                  "Unique constraint violation on table '{}' index '{}'",
                                                  schema.name, uidx.Def().name);
                            }
                        }
                        if (const TypedIndex* tx_uidx = ov.inserts->GetIndexById(uidx.Def().id)) {
                            const RowPointer tx_other = tx_uidx->FindUnique(uk);
                            if (!tx_other.IsNull() && tx_other != tx_ptr) {
                                return MAKE_ERROR(ErrorCode::AlreadyExists,
                                                  "Unique constraint violation on table '{}' index '{}'",
                                                  schema.name, uidx.Def().name);
                            }
                        }
                    }
                    ov.pure_inplace_updates = false;
                    ov.inserts->DeleteByPtr(tx_ptr, tx_blobs_, true);
                    auto r = ov.inserts->InsertWbin(row, tx_blobs_, true);
                    if (!r) return std::unexpected(r.error());
                }
                ++updated;
                continue;
            }
            if (ov.truncated) continue;
            const RowPointer cptr = idx->FindUnique(k);
            if (cptr.IsNull() || ov.deletes.IsDeleted(cptr.GetPageIndex(), cptr.GetPageOffset(), stride)) {
                continue;
            }
            if (multi_index) {
                for (const auto& uidx : committed->Indexes()) {
                    if (!uidx.IsUnique()) continue;
                    if (uidx.Def().id == index_id) continue;
                    const KeyView uk = ExtractKeyFromWbin(schema, uidx.Def().col_id, row);
                    if (uk.is_null) continue;
                    const RowPointer other = uidx.FindUnique(uk);
                    if (!other.IsNull() && other != cptr &&
                        !ov.deletes.IsDeleted(other.GetPageIndex(), other.GetPageOffset(), stride)) {
                        return MAKE_ERROR(ErrorCode::AlreadyExists,
                                          "Unique constraint violation on table '{}' index '{}'",
                                          schema.name, uidx.Def().name);
                    }
                    if (ov.inserts->RowCount() > 0) {
                        if (const TypedIndex* tx_uidx = ov.inserts->GetIndexById(uidx.Def().id)) {
                            if (!tx_uidx->FindUnique(uk).IsNull()) {
                                return MAKE_ERROR(ErrorCode::AlreadyExists,
                                                  "Unique constraint violation on table '{}' index '{}'",
                                                  schema.name, uidx.Def().name);
                            }
                        }
                    }
                }
            }
            auto r = ov.inserts->InsertWbin(row, tx_blobs_, true);
            if (!r) return std::unexpected(r.error());
            ov.deletes.MarkDeleted(cptr.GetPageIndex(), cptr.GetPageOffset(), stride);
            if (track_inplace) ov.inplace_pairs.push_back(InPlacePair{cptr, *r});
            ++updated;
        }
        return updated;
    }

    size_t pos = 0;
    while (pos < packed_wbin.size()) {
        auto rem = packed_wbin.subspan(pos);
        auto len_res = ValidateWbinRow(schema, rem);
        if (!len_res) return std::unexpected(len_res.error());
        auto u = UpdateByUniqueIndex(table_id, index_id, rem.subspan(0, *len_res));
        if (!u) return std::unexpected(u.error());
        if (*u) ++updated;
        pos += *len_res;
    }
    return updated;
}

Result<uint32_t> Datastore::DeleteByIndexPoint(TableId table_id, IndexId index_id, const KeyView& key) {
    if (IsSystemTableId(table_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied,
                          "Direct datastore mutation of system table '{}' is not allowed", kSystemModulesTableName);
    }
    Table* committed = GetTable(table_id);
    if (!committed) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    const TypedIndex* idx = committed->GetIndexById(index_id);
    if (!idx) {
        return MAKE_ERROR(ErrorCode::NotFound, "Index {} not found on table '{}'", index_id, committed->Name());
    }

    uint32_t count = 0;
    if (!in_tx_) {
        std::vector<RowPointer> to_del;
        idx->FindEq(key, [&](RowPointer p) { to_del.push_back(p); return true; });
        for (RowPointer p : to_del) {
            committed->DeleteByPtr(p, blobs_, true);
            ++count;
        }
        return count;
    }

    TxTableOverlay& ov = GetOrCreateOverlay(table_id);
    ov.pure_inplace_updates = false;
    const uint16_t stride = committed->Schema().fixed_row_size;
    if (!ov.truncated) {
        idx->FindEq(key, [&](RowPointer p) {
            if (ov.deletes.MarkDeleted(p.GetPageIndex(), p.GetPageOffset(), stride)) {
                ++count;
            }
            return true;
        });
    }
    if (ov.inserts && ov.inserts->RowCount() > 0) {
        if (!idx->IsUnique()) ov.inserts->EnsureAllIndexesBuilt(tx_blobs_);
        if (const TypedIndex* tx_idx = ov.inserts->GetIndexById(index_id)) {
            std::vector<RowPointer> tx_del;
            tx_idx->FindEq(key, [&](RowPointer p) { tx_del.push_back(p); return true; });
            for (RowPointer p : tx_del) {
                ov.inserts->DeleteByPtr(p, tx_blobs_, true);
                ++count;
            }
        }
    }
    return count;
}

Result<uint32_t> Datastore::DeleteByIndexRange(TableId table_id, IndexId index_id,
                                               const KeyView* lo, bool lo_inc,
                                               const KeyView* hi, bool hi_inc) {
    if (IsSystemTableId(table_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied,
                          "Direct datastore mutation of system table '{}' is not allowed", kSystemModulesTableName);
    }
    Table* committed = GetTable(table_id);
    if (!committed) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    const TypedIndex* idx = committed->GetIndexById(index_id);
    if (!idx || !SupportsRangeScan(idx->Def().kind)) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Index {} does not support range scan", index_id);
    }

    uint32_t count = 0;
    if (!in_tx_) {
        std::vector<RowPointer> to_del;
        idx->SeekRange(lo, lo_inc, hi, hi_inc, [&](RowPointer p) { to_del.push_back(p); return true; });
        for (RowPointer p : to_del) {
            committed->DeleteByPtr(p, blobs_, true);
            ++count;
        }
        return count;
    }

    TxTableOverlay& ov = GetOrCreateOverlay(table_id);
    ov.pure_inplace_updates = false;
    const uint16_t stride = committed->Schema().fixed_row_size;
    if (!ov.truncated) {
        idx->SeekRange(lo, lo_inc, hi, hi_inc, [&](RowPointer p) {
            if (ov.deletes.MarkDeleted(p.GetPageIndex(), p.GetPageOffset(), stride)) {
                ++count;
            }
            return true;
        });
    }
    if (ov.inserts && ov.inserts->RowCount() > 0) {
        if (!idx->IsUnique()) ov.inserts->EnsureAllIndexesBuilt(tx_blobs_);
        if (const TypedIndex* tx_idx = ov.inserts->GetIndexById(index_id)) {
            std::vector<RowPointer> tx_del;
            tx_idx->SeekRange(lo, lo_inc, hi, hi_inc, [&](RowPointer p) { tx_del.push_back(p); return true; });
            for (RowPointer p : tx_del) {
                ov.inserts->DeleteByPtr(p, tx_blobs_, true);
                ++count;
            }
        }
    }
    return count;
}

Result<void> Datastore::ClearTable(TableId table_id) {
    if (IsSystemTableId(table_id)) {
        return MAKE_ERROR(ErrorCode::AccessDenied, "Cannot clear system table '{}'", kSystemModulesTableName);
    }
    Table* committed = GetTable(table_id);
    if (!committed) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    if (!in_tx_) {
        committed->Clear(blobs_);
        return {};
    }
    TxTableOverlay& ov = GetOrCreateOverlay(table_id);
    ov.truncated = true;
    ov.pure_inplace_updates = false;
    ov.deletes.Clear();
    ov.inplace_pairs.clear();
    if (ov.inserts) ov.inserts->ClearRetainCapacity(tx_blobs_);
    return {};
}

size_t Datastore::GetRowByPkU64(TableId table_id, uint64_t pk, uint8_t* dst, size_t cap) const noexcept {
    const Table* committed = GetTable(table_id);
    if (!committed) return 0;
    const TypedIndex* pk_idx = committed->PrimaryKeyIndex();
    if (!pk_idx) return 0;

    if (in_tx_ && !active_overlay_ids_.empty()) {
        if (const TxTableOverlay* ov = FindOverlay(table_id)) {
            if (ov->inserts && ov->inserts->RowCount() > 0) {
                if (const TypedIndex* tx_pk = ov->inserts->PrimaryKeyIndex()) {
                    const RowPointer tx_ptr = tx_pk->FindDirectU64(pk);
                    if (!tx_ptr.IsNull()) {
                        return ov->inserts->ReadRowWbinInto(tx_ptr, tx_blobs_, dst, cap);
                    }
                }
            }
            if (ov->truncated) return 0;
            const RowPointer cptr = pk_idx->FindDirectU64(pk);
            if (cptr.IsNull()) return 0;
            if (ov->deletes.IsDeleted(cptr.GetPageIndex(), cptr.GetPageOffset(), committed->Schema().fixed_row_size)) {
                return 0;
            }
            return committed->ReadRowWbinInto(cptr, blobs_, dst, cap);
        }
    }

    const RowPointer cptr = pk_idx->FindDirectU64(pk);
    if (cptr.IsNull()) return 0;
    return committed->ReadRowWbinInto(cptr, blobs_, dst, cap);
}

bool Datastore::GetRowByPkU64Vec(TableId table_id, uint64_t pk, std::vector<uint8_t>& out) const {
    out.clear();
    const Table* committed = GetTable(table_id);
    if (!committed) return false;
    const TypedIndex* pk_idx = committed->PrimaryKeyIndex();
    if (!pk_idx) return false;

    if (in_tx_ && !active_overlay_ids_.empty()) {
        if (const TxTableOverlay* ov = FindOverlay(table_id)) {
            if (ov->inserts && ov->inserts->RowCount() > 0) {
                if (const TypedIndex* tx_pk = ov->inserts->PrimaryKeyIndex()) {
                    const RowPointer tx_ptr = tx_pk->FindDirectU64(pk);
                    if (!tx_ptr.IsNull()) {
                        ov->inserts->ReadRowWbinAppend(tx_ptr, tx_blobs_, out);
                        return true;
                    }
                }
            }
            if (ov->truncated) return false;
            const RowPointer cptr = pk_idx->FindDirectU64(pk);
            if (cptr.IsNull()) return false;
            if (ov->deletes.IsDeleted(cptr.GetPageIndex(), cptr.GetPageOffset(), committed->Schema().fixed_row_size)) {
                return false;
            }
            committed->ReadRowWbinAppend(cptr, blobs_, out);
            return true;
        }
    }

    const RowPointer cptr = pk_idx->FindDirectU64(pk);
    if (cptr.IsNull()) return false;
    committed->ReadRowWbinAppend(cptr, blobs_, out);
    return true;
}

Result<void> Datastore::ScanIndexPoint(TableId table_id, IndexId index_id, const KeyView& key,
                                       const std::function<bool(const Table&, RowPointer)>& fn) const {
    const Table* committed = GetTable(table_id);
    if (!committed) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    const TypedIndex* idx = committed->GetIndexById(index_id);
    if (!idx) {
        return MAKE_ERROR(ErrorCode::NotFound, "Index {} not found", index_id);
    }

    const TxTableOverlay* ov = (in_tx_ && !active_overlay_ids_.empty()) ? FindOverlay(table_id) : nullptr;
    const uint16_t stride = committed->Schema().fixed_row_size;
    bool keep_going = true;

    if (!ov || !ov->truncated) {
        idx->FindEq(key, [&](RowPointer p) {
            if (ov && ov->deletes.IsDeleted(p.GetPageIndex(), p.GetPageOffset(), stride)) return true;
            keep_going = fn(*committed, p);
            return keep_going;
        });
    }
    if (keep_going && ov && ov->inserts && ov->inserts->RowCount() > 0) {
        if (!idx->IsUnique()) const_cast<Table*>(ov->inserts.get())->EnsureAllIndexesBuilt(tx_blobs_);
        if (const TypedIndex* tx_idx = ov->inserts->GetIndexById(index_id)) {
            tx_idx->FindEq(key, [&](RowPointer p) {
                keep_going = fn(*ov->inserts, p);
                return keep_going;
            });
        }
    }
    return {};
}

Result<void> Datastore::ScanIndexRange(TableId table_id, IndexId index_id,
                                       const KeyView* lo, bool lo_inc,
                                       const KeyView* hi, bool hi_inc,
                                       const std::function<bool(const Table&, RowPointer)>& fn) const {
    const Table* committed = GetTable(table_id);
    if (!committed) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    const TypedIndex* idx = committed->GetIndexById(index_id);
    if (!idx || !SupportsRangeScan(idx->Def().kind)) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Index {} does not support range scan", index_id);
    }

    const TxTableOverlay* ov = (in_tx_ && !active_overlay_ids_.empty()) ? FindOverlay(table_id) : nullptr;
    const uint16_t stride = committed->Schema().fixed_row_size;
    bool keep_going = true;

    if (!ov || !ov->truncated) {
        idx->SeekRange(lo, lo_inc, hi, hi_inc, [&](RowPointer p) {
            if (ov && ov->deletes.IsDeleted(p.GetPageIndex(), p.GetPageOffset(), stride)) return true;
            keep_going = fn(*committed, p);
            return keep_going;
        });
    }
    if (keep_going && ov && ov->inserts && ov->inserts->RowCount() > 0) {
        if (!idx->IsUnique()) const_cast<Table*>(ov->inserts.get())->EnsureAllIndexesBuilt(tx_blobs_);
        if (const TypedIndex* tx_idx = ov->inserts->GetIndexById(index_id)) {
            tx_idx->SeekRange(lo, lo_inc, hi, hi_inc, [&](RowPointer p) {
                keep_going = fn(*ov->inserts, p);
                return keep_going;
            });
        }
    }
    return {};
}

Result<void> Datastore::ScanTable(TableId table_id,
                                  const std::function<bool(const Table&, RowPointer)>& fn) const {
    const Table* committed = GetTable(table_id);
    if (!committed) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }

    const TxTableOverlay* ov = (in_tx_ && !active_overlay_ids_.empty()) ? FindOverlay(table_id) : nullptr;
    const uint16_t stride = committed->Schema().fixed_row_size;
    bool stop = false;

    if (!ov || !ov->truncated) {
        const auto& pages = committed->Pages();
        for (PageIndex pi = 0; pi < static_cast<PageIndex>(pages.size()) && !stop; ++pi) {
            const Page* p = pages[pi].get();
            if (!p || p->IsEmpty()) continue;
            for (size_t wi = 0; wi < p->present_bits.size() && !stop; ++wi) {
                uint64_t word = p->present_bits[wi];
                if (ov && pi < ov->deletes.page_bits.size() && wi < ov->deletes.page_bits[pi].size()) {
                    word &= ~ov->deletes.page_bits[pi][wi];
                }
                while (word != 0) {
                    const unsigned b = static_cast<unsigned>(std::countr_zero(word));
                    const PageOffset off = static_cast<PageOffset>((wi * 64 + b) * stride);
                    if (!fn(*committed, RowPointer::Make(SquashedOffset::CommittedState, pi, off))) {
                        stop = true;
                        break;
                    }
                    word &= (word - 1);
                }
            }
        }
    }

    if (!stop && ov && ov->inserts) {
        const auto& pages = ov->inserts->Pages();
        for (PageIndex pi = 0; pi < static_cast<PageIndex>(pages.size()) && !stop; ++pi) {
            const Page* p = pages[pi].get();
            if (!p || p->IsEmpty()) continue;
            for (size_t wi = 0; wi < p->present_bits.size() && !stop; ++wi) {
                uint64_t word = p->present_bits[wi];
                while (word != 0) {
                    const unsigned b = static_cast<unsigned>(std::countr_zero(word));
                    const PageOffset off = static_cast<PageOffset>((wi * 64 + b) * stride);
                    if (!fn(*ov->inserts, RowPointer::Make(SquashedOffset::TxState, pi, off))) {
                        stop = true;
                        break;
                    }
                    word &= (word - 1);
                }
            }
        }
    }
    return {};
}

Result<uint32_t> Datastore::ScanTableToWbin(TableId table_id, std::vector<uint8_t>& out) const {
    const Table* committed = GetTable(table_id);
    if (!committed) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table id {} does not exist", table_id);
    }
    const TxTableOverlay* ov = (in_tx_ && !active_overlay_ids_.empty()) ? FindOverlay(table_id) : nullptr;
    if (!ov) {
        return committed->ScanAllToWbin(BlobsForTable(*committed), out);
    }

    uint32_t count = 0;
    const TableSchema& schema = committed->Schema();
    if (schema.static_layout.has_value()) {
        out.reserve(out.size() + static_cast<size_t>(TableRowCount(table_id)) * schema.static_layout->wbin_size);
    }

    auto res = ScanTable(table_id, [&](const Table& tbl, RowPointer ptr) {
        const BlobStore& bs = BlobsForTable(tbl);
        tbl.ReadRowWbinAppend(ptr, bs, out);
        ++count;
        return true;
    });
    if (!res) return std::unexpected(res.error());
    return count;
}

int64_t Datastore::ScanTableDirectInto(TableId table_id, uint8_t* dst, size_t dst_cap) const noexcept {
    const Table* committed = GetTable(table_id);
    if (!committed) return -static_cast<int64_t>(ErrorCode::TableDoesNotExist);
    const TxTableOverlay* ov = (in_tx_ && !active_overlay_ids_.empty()) ? FindOverlay(table_id) : nullptr;
    if (ov != nullptr) return -1; // fallback to general chunked iterator if overlay active

    const TableSchema& schema = committed->Schema();
    if (!schema.static_layout.has_value()) return -1;

    const StaticLayout& layout = *schema.static_layout;
    const size_t wlen = layout.wbin_size;
    const size_t total_bytes = static_cast<size_t>(committed->RowCount()) * wlen;
    if (total_bytes > dst_cap) return -1;
    if (total_bytes == 0) return 0;

    const uint16_t stride = schema.fixed_row_size;
    uint8_t* cur = dst;
    if (layout.is_identity) {
        for (const auto& p_ptr : committed->Pages()) {
            const Page* p = p_ptr.get();
            if (!p || p->IsEmpty()) continue;
            const uint8_t* pdata = p->data.data();
            if (p->header.fixed_free_head == Page::kPageEnd && stride == wlen) {
                const size_t bytes = static_cast<size_t>(p->header.row_count) * wlen;
                std::memcpy(cur, pdata, bytes);
                cur += bytes;
                continue;
            }
            for (size_t wi = 0; wi < p->present_bits.size(); ++wi) {
                uint64_t word = p->present_bits[wi];
                while (word != 0) {
                    const unsigned b = static_cast<unsigned>(std::countr_zero(word));
                    std::memcpy(cur, pdata + (wi * 64 + b) * stride, wlen);
                    cur += wlen;
                    word &= (word - 1);
                }
            }
        }
    } else {
        for (const auto& p_ptr : committed->Pages()) {
            const Page* p = p_ptr.get();
            if (!p || p->IsEmpty()) continue;
            const uint8_t* pdata = p->data.data();
            for (size_t wi = 0; wi < p->present_bits.size(); ++wi) {
                uint64_t word = p->present_bits[wi];
                while (word != 0) {
                    const unsigned b = static_cast<unsigned>(std::countr_zero(word));
                    layout.ReadPageToWbin(pdata + (wi * 64 + b) * stride, cur);
                    cur += wlen;
                    word &= (word - 1);
                }
            }
        }
    }
    return static_cast<int64_t>(cur - dst);
}

uint64_t Datastore::TableRowCount(TableId table_id) const noexcept {
    const Table* committed = GetTable(table_id);
    if (!committed) return 0;
    if (!in_tx_ || active_overlay_ids_.empty()) return committed->RowCount();
    const TxTableOverlay* ov = FindOverlay(table_id);
    if (!ov) return committed->RowCount();
    uint64_t base = ov->truncated ? 0 : (committed->RowCount() - ov->deletes.deleted_count);
    if (ov->inserts) base += ov->inserts->RowCount();
    return base;
}

Result<void> Datastore::ReplayTxDiff(const TxDiff& diff, bool update_indexes) {
    for (const auto& op : diff.ddl_ops) {
        switch (op.kind) {
            case DdlKind::CreateTable:
                if (op.schema) {
                    auto r = RestoreTableSchema(*op.schema);
                    if (!r) return std::unexpected(r.error());
                }
                break;
            case DdlKind::DropTable:
                (void)DropTable(op.table_id);
                break;
            case DdlKind::CreateIndex:
                if (op.index_def) {
                    if (Table* tbl = GetTable(op.table_id)) {
                        if (op.index_def->id >= next_index_id_) next_index_id_ = op.index_def->id + 1;
                        if (update_indexes) {
                            auto r = tbl->AddIndex(*op.index_def, blobs_);
                            if (!r) return std::unexpected(r.error());
                        } else {
                            if (!tbl->Schema().FindIndexSlot(op.index_def->id).has_value()) {
                                tbl->MutableSchema().indexes.push_back(*op.index_def);
                            }
                        }
                        BumpSchemaEpoch();
                    }
                }
                break;
            case DdlKind::DropIndex:
                if (Table* tbl = GetTable(op.table_id)) {
                    auto r = tbl->DropIndex(op.index_id);
                    if (!r && r.error().Code() != ErrorCode::NotFound) {
                        return std::unexpected(r.error());
                    }
                    if (op.table_id < overlay_pool_.size()) {
                        overlay_pool_[op.table_id].inserts.reset();
                    }
                    BumpSchemaEpoch();
                }
                break;
            case DdlKind::AlterTableAddCol:
                if (op.col_def) {
                    auto r = AlterTableAddColumnImpl(op.table_id, *op.col_def, op.default_val,
                                                     update_indexes, /*record_tx=*/false);
                    if (!r) return r;
                }
                break;
            case DdlKind::AlterTableDropCol: {
                auto r = AlterTableDropColumnImpl(op.table_id, op.col_id,
                                                  update_indexes, /*record_tx=*/false);
                if (!r) return r;
                break;
            }
            case DdlKind::AlterTableRenameTable: {
                auto r = AlterTableRenameTableImpl(op.table_id, op.new_name, /*record_tx=*/false);
                if (!r) return r;
                break;
            }
            case DdlKind::AlterTableRenameCol: {
                auto r = AlterTableRenameColumnImpl(op.table_id, op.col_id, op.new_name, /*record_tx=*/false);
                if (!r) return r;
                break;
            }
        }
    }

    std::vector<uint8_t> tmp;
    for (const auto& td : diff.tables) {
        Table* tbl = GetTable(td.table_id);
        if (!tbl) continue;

        if (td.truncated) {
            tbl->Clear(blobs_);
        } else if (td.deleted_count > 0 && !td.deleted_rows.empty()) {
            // Replay physical deletes in O(M): lazily build PK index once if deferred
            const TableSchema& schema = tbl->Schema();
            if (!update_indexes && tbl->PrimaryKeyIndex() != nullptr && !tbl->IsReplayPkSynced()) {
                if (auto rb = tbl->RebuildPrimaryKeyIndex(blobs_); !rb) return rb;
            }
            const bool use_pk = (tbl->PrimaryKeyIndex() != nullptr) &&
                                (update_indexes || tbl->IsReplayPkSynced());

            size_t pos = 0;
            for (uint32_t i = 0; i < td.deleted_count && pos < td.deleted_rows.size(); ++i) {
                auto rem = std::span<const uint8_t>(td.deleted_rows).subspan(pos);
                auto len_res = ValidateWbinRow(schema, rem);
                if (!len_res) return std::unexpected(len_res.error());
                auto del_row = rem.subspan(0, *len_res);
                pos += *len_res;

                RowPointer target = RowPointer::Null();
                if (use_pk) {
                    const KeyView k = ExtractKeyFromWbin(schema, tbl->PrimaryKeyIndex()->Def().col_id, del_row);
                    target = tbl->PrimaryKeyIndex()->FindUnique(k);
                } else {
                    // Exact-match scan only for tables without a primary key
                    tbl->ForEachRow([&](RowPointer p) {
                        if (!target.IsNull()) return;
                        tmp.clear();
                        tbl->ReadRowWbinAppend(p, blobs_, tmp);
                        if (tmp.size() == del_row.size() &&
                            std::memcmp(tmp.data(), del_row.data(), del_row.size()) == 0) {
                            target = p;
                        }
                    });
                }
                if (!target.IsNull()) {
                    if (update_indexes) {
                        tbl->DeleteByPtr(target, blobs_, true);
                    } else if (tbl->IsReplayPkSynced()) {
                        tbl->DeleteByPtrPkOnly(target, blobs_);
                    } else {
                        tbl->DeleteByPtr(target, blobs_, false);
                    }
                }
            }
        }

        if (td.inserted_count > 0 && !td.inserted_rows.empty()) {
            const TableSchema& schema = tbl->Schema();
            size_t pos = 0;
            for (uint32_t i = 0; i < td.inserted_count && pos < td.inserted_rows.size(); ++i) {
                auto rem = std::span<const uint8_t>(td.inserted_rows).subspan(pos);
                auto len_res = ValidateWbinRow(schema, rem);
                if (!len_res) return std::unexpected(len_res.error());
                auto ins_row = rem.subspan(0, *len_res);
                pos += *len_res;

                AdvanceAutoIncFromWbin(*tbl, ins_row);

                Result<RowPointer> r =
                    update_indexes
                        ? tbl->InsertWbin(ins_row, blobs_, true)
                        : (tbl->IsReplayPkSynced()
                               ? tbl->InsertWbinPkOnly(ins_row, blobs_)
                               : tbl->InsertWbin(ins_row, blobs_, false));
                if (!r) return std::unexpected(r.error());
            }
        }
    }

    if (diff.lsn > current_lsn_) current_lsn_ = diff.lsn;
    return {};
}

Result<void> Datastore::RebuildAllIndexes() {
    for (auto& tbl : tables_) {
        if (!tbl) continue;
        if (auto r = tbl->RebuildAllIndexes(blobs_); !r) return r;
    }
    return {};
}

void Datastore::ResetAll() {
    RollbackTx();
    for (auto& tbl : tables_) {
        if (tbl) tbl->Clear(blobs_);
    }
    tables_.clear();
    overlay_pool_.clear();
    active_overlay_ids_.clear();
    tx_ddl_ops_.clear();
    tx_ddl_undo_.clear();
    name_to_table_.Clear();
    blobs_.Clear();
    live_table_count_ = 0;
    next_table_id_ = 0;
    next_index_id_ = 1;
    current_lsn_ = 0;
    ClearSystemModuleRows();
    BumpSchemaEpoch();
}

Result<Table*> Datastore::RestoreTableSchema(TableSchema schema) {
    const TableId tid = schema.id;
    if (tid >= next_table_id_) next_table_id_ = tid + 1;
    for (const auto& idx : schema.indexes) {
        if (idx.id >= next_index_id_) next_index_id_ = idx.id + 1;
    }
    if (tid >= tables_.size()) {
        tables_.resize(tid + 1);
    }
    if (tid >= overlay_pool_.size()) {
        overlay_pool_.resize(tid + 1);
    }
    overlay_pool_[tid].inserts.reset();
    if (tables_[tid]) {
        name_to_table_.Erase(std::string_view(tables_[tid]->Name()));
        tables_[tid]->Clear(blobs_);
        --live_table_count_;
    }
    name_to_table_.Emplace(schema.name, tid);
    tables_[tid] = std::make_unique<Table>(std::move(schema), SquashedOffset::CommittedState, &page_pool_);
    ++live_table_count_;
    BumpSchemaEpoch();
    return tables_[tid].get();
}

uint64_t Datastore::AllocatedPageCount() const noexcept {
    uint64_t count = page_pool_.CachedCount();
    for (const auto& tbl : tables_) {
        if (!tbl) continue;
        for (const auto& p : tbl->Pages()) {
            if (p) ++count;
        }
    }
    for (const auto& ov : overlay_pool_) {
        if (!ov.inserts) continue;
        for (const auto& p : ov.inserts->Pages()) {
            if (p) ++count;
        }
    }
    return count;
}

} // namespace database
