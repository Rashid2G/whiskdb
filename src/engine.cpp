#include "engine.hpp"
#include "common/sha256.hpp"
#include "logger.hpp"
#include "storage/wal_reader.hpp"
#include "store/wbin.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace database {

namespace {

bool ConstantTimeEquals(std::string_view a, std::string_view b) noexcept {
    const size_t max_len = std::max(a.size(), b.size());
    uint8_t diff = static_cast<uint8_t>(a.size() ^ b.size());
    for (size_t i = 0; i < max_len; ++i) {
        const uint8_t ca = (i < a.size()) ? static_cast<uint8_t>(a[i]) : 0;
        const uint8_t cb = (i < b.size()) ? static_cast<uint8_t>(b[i]) : 0;
        diff = static_cast<uint8_t>(diff | (ca ^ cb));
    }
    return diff == 0;
}

inline uint32_t ElapsedUs(std::chrono::steady_clock::time_point t0) noexcept {
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    return static_cast<uint32_t>(us > 0 ? us : 0);
}

inline uint64_t ElapsedUsU64(std::chrono::steady_clock::time_point t0) noexcept {
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    return static_cast<uint64_t>(us > 0 ? us : 0);
}

inline int64_t NowEpochUs() noexcept {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void EncodeErrorPayload(std::vector<uint8_t>& out, const Error& err) {
    WbinWriter w(out);
    w.WriteString(err.Message());
}

void EncodePublishReply(const ModuleInfo& info, std::vector<uint8_t>& out) {
    WbinWriter w(out);
    w.WriteString(info.name);
    w.WriteI64(info.version);
    w.WriteString(info.sha256);
    w.WriteU32(static_cast<uint32_t>(info.exported_funcs.size()));
    for (const auto& fn : info.exported_funcs) {
        w.WriteString(fn);
    }
}

void EncodeModuleDetails(const ModuleDetails& d, std::vector<uint8_t>& out) {
    WbinWriter w(out);
    w.WriteString(d.name);
    w.WriteI64(d.version);
    w.WriteString(d.sha256);
    w.WriteI64(d.updated_at_us);
    w.WriteU64(d.wasm_size);
    w.WriteU64(d.linear_memory_bytes);
    w.WriteU64(d.tick_interval_ms);
    w.WriteU8(d.hook_flags);
    w.WriteU32(static_cast<uint32_t>(d.exported_funcs.size()));
    for (const auto& fn : d.exported_funcs) {
        w.WriteString(fn);
    }
    w.WriteU32(static_cast<uint32_t>(d.test_funcs.size()));
    for (const auto& fn : d.test_funcs) {
        w.WriteString(fn);
    }
    w.WriteU32(static_cast<uint32_t>(d.func_metas.size()));
    for (const auto& fm : d.func_metas) {
        w.WriteString(fm.name);
        w.WriteU8(static_cast<uint8_t>(fm.args.size()));
        for (const auto& a : fm.args) {
            w.WriteString(a.name);
            w.WriteU8(static_cast<uint8_t>(a.type));
        }
        if (fm.return_type.has_value()) {
            w.WriteU8(1);
            w.WriteU8(static_cast<uint8_t>(*fm.return_type));
        } else {
            w.WriteU8(0);
        }
    }
    w.WriteBytes(d.wasm_bytes);
}

std::string JsonQuoteCompact(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += std::format("\\u{:04x}", static_cast<unsigned>(c));
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

std::string EncodeStringArrayJson(const std::vector<std::string>& items) {
    std::string out = "[";
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.push_back(',');
        out += JsonQuoteCompact(items[i]);
    }
    out.push_back(']');
    return out;
}

std::string EncodeFuncMetasJson(const std::vector<FuncMeta>& metas) {
    std::string out = "[";
    for (size_t i = 0; i < metas.size(); ++i) {
        if (i > 0) out.push_back(',');
        const auto& fm = metas[i];
        out += "{\"name\":";
        out += JsonQuoteCompact(fm.name);
        out += ",\"args\":[";
        for (size_t a = 0; a < fm.args.size(); ++a) {
            if (a > 0) out.push_back(',');
            out += "{\"name\":";
            out += JsonQuoteCompact(fm.args[a].name);
            out += ",\"type\":";
            out += JsonQuoteCompact(ColumnTypeName(fm.args[a].type));
            out.push_back('}');
        }
        out += "],\"return_type\":";
        out += fm.return_type ? JsonQuoteCompact(ColumnTypeName(*fm.return_type)) : "null";
        out.push_back('}');
    }
    out.push_back(']');
    return out;
}

void EncodeSystemModuleRow(const ModuleDetails& d, std::vector<uint8_t>& out) {
    WbinWriter w(out);
    w.WriteString(d.name);
    w.WriteI64(d.version);
    w.WriteString(d.sha256);
    w.WriteI64(d.updated_at_us);
    w.WriteU64(d.wasm_size);
    w.WriteU64(d.linear_memory_bytes);
    w.WriteU64(d.tick_interval_ms);
    w.WriteU32(static_cast<uint32_t>(d.hook_flags));
    w.WriteString(EncodeStringArrayJson(d.exported_funcs));
    w.WriteString(EncodeStringArrayJson(d.test_funcs));
    w.WriteString(EncodeFuncMetasJson(d.func_metas));
    w.WriteBytes(d.wasm_bytes);
}

struct DecodedModuleWriteRow {
    std::string name;
    std::vector<uint8_t> wasm_bytes;
    size_t consumed_bytes{0};
};

Result<DecodedModuleWriteRow> DecodeSystemModuleWriteRow(std::span<const uint8_t> bytes) {
    WbinReader r(bytes);
    std::string_view name, sha, exports_j, tests_j, metas_j;
    int64_t version = 0, updated_at = 0;
    uint64_t wasm_sz = 0, mem_bytes = 0, tick_ms = 0;
    uint32_t hook_flags = 0;
    std::span<const uint8_t> wasm;
    if (!r.ReadStringView(name) || !r.ReadI64(version) || !r.ReadStringView(sha) ||
        !r.ReadI64(updated_at) || !r.ReadU64(wasm_sz) || !r.ReadU64(mem_bytes) ||
        !r.ReadU64(tick_ms) || !r.ReadU32(hook_flags) || !r.ReadStringView(exports_j) ||
        !r.ReadStringView(tests_j) || !r.ReadStringView(metas_j) || !r.ReadBytesSpan(wasm)) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Malformed WBIN row for system table '{}'", kSystemModulesTableName);
    }
    if (name.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Module name cannot be empty");
    }
    if (wasm.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Module '{}' wasm_bytes cannot be empty", name);
    }
    return DecodedModuleWriteRow{
        .name = std::string(name),
        .wasm_bytes = std::vector<uint8_t>(wasm.begin(), wasm.end()),
        .consumed_bytes = r.Offset(),
    };
}

bool IsValidColumnTypeU8(uint8_t v) noexcept {
    return v >= static_cast<uint8_t>(ColumnType::Bool) &&
           v <= static_cast<uint8_t>(ColumnType::Bytes);
}

Result<Value> ReadTypedWbinValue(WbinReader& r, ColumnType type) {
    switch (type) {
        case ColumnType::Bool: {
            bool v = false;
            if (!r.ReadBool(v)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated Bool value");
            return Value{v};
        }
        case ColumnType::I32: {
            int32_t v = 0;
            if (!r.ReadI32(v)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated I32 value");
            return Value{v};
        }
        case ColumnType::I64: {
            int64_t v = 0;
            if (!r.ReadI64(v)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated I64 value");
            return Value{v};
        }
        case ColumnType::U32: {
            uint32_t v = 0;
            if (!r.ReadU32(v)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated U32 value");
            return Value{v};
        }
        case ColumnType::U64: {
            uint64_t v = 0;
            if (!r.ReadU64(v)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated U64 value");
            return Value{v};
        }
        case ColumnType::F32: {
            float v = 0;
            if (!r.ReadF32(v)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated F32 value");
            return Value{v};
        }
        case ColumnType::F64: {
            double v = 0;
            if (!r.ReadF64(v)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated F64 value");
            return Value{v};
        }
        case ColumnType::String: {
            std::string_view sv;
            if (!r.ReadStringView(sv)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated String value");
            return Value{std::string(sv)};
        }
        case ColumnType::Bytes: {
            std::span<const uint8_t> sp;
            if (!r.ReadBytesSpan(sp)) return MAKE_ERROR(ErrorCode::ProtocolError, "Truncated Bytes value");
            return Value{Blob(sp.begin(), sp.end())};
        }
    }
    return MAKE_ERROR(ErrorCode::ProtocolError, "Invalid ColumnType");
}

void EncodeModulePublishWal(const PersistedModuleRecord& rec, std::vector<uint8_t>& out) {
    WbinWriter w(out);
    w.WriteString(rec.name);
    w.WriteI64(rec.version);
    w.WriteString(rec.sha256);
    w.WriteI64(rec.updated_at_us);
    w.WriteBytes(rec.wasm_bytes);
}

Result<PersistedModuleRecord> DecodeModulePublishWal(std::span<const uint8_t> bytes) {
    WbinReader r(bytes);
    PersistedModuleRecord rec;
    std::string_view name, sha;
    std::span<const uint8_t> wb;
    if (!r.ReadStringView(name) || !r.ReadI64(rec.version) ||
        !r.ReadStringView(sha) || !r.ReadI64(rec.updated_at_us) ||
        !r.ReadBytesSpan(wb)) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated ModulePublish WAL record");
    }
    rec.name = std::string(name);
    rec.sha256 = std::string(sha);
    rec.wasm_bytes.assign(wb.begin(), wb.end());
    return rec;
}

} // namespace

Engine::Engine(EngineOptions opts) : opts_(std::move(opts)) {
    if (opts_.wasm_config.cache_dir.empty() && opts_.durability != DurabilityMode::Ephemeral) {
        opts_.wasm_config.cache_dir = (opts_.data_dir / "wasm_cache").string();
    }
}

Engine::~Engine() {
    if (run_log_) {
        run_log_->Stop();
    }
    if (wal_) {
        (void)wal_->FlushAndSync();
    }
}

Result<std::unique_ptr<Engine>> Engine::Open(EngineOptions opts) {
    auto eng = std::unique_ptr<Engine>(new Engine(std::move(opts)));
    if (eng->opts_.run_log_enabled) {
        auto rl = RunLogService::Create(RunLogServiceOptions{
            .ring_capacity = eng->opts_.run_log_ring_capacity,
            .file_path = eng->opts_.run_log_file,
        });
        if (!rl) return std::unexpected(rl.error());
        eng->run_log_ = std::move(*rl);
    }
    if (auto r = eng->Recover(); !r) {
        return std::unexpected(r.error());
    }
    return eng;
}

Result<std::unique_ptr<Engine>> Engine::Open(const Config& cfg) {
    EngineOptions opts;
    opts.data_dir = cfg.DataDir();
    opts.durability = cfg.Durability();
    opts.checkpoint_wal_records = cfg.CheckpointWalRecords();
    opts.wasm_config.max_memory_mb = cfg.WasmMaxMemoryMb();
    opts.wasm_config.max_exec_ms = cfg.WasmMaxExecMs();
    opts.wasm_config.enable_fuel = cfg.WasmEnableFuel();
    opts.wasm_config.max_fuel = cfg.WasmMaxFuel();
    opts.admin_token = cfg.AdminToken();
    opts.run_log_enabled = cfg.RunLogEnabled();
    opts.run_log_ring_capacity = cfg.RunLogRingCapacity();
    opts.run_log_file = cfg.RunLogFile();
    return Open(std::move(opts));
}

Result<void> Engine::Recover() {
    if (opts_.durability == DurabilityMode::Ephemeral) {
        auto w = WalManager::Open(opts_.data_dir, 0, WalOptions{.mode = DurabilityMode::Ephemeral});
        if (!w) return std::unexpected(w.error());
        wal_ = std::move(*w);
        return {};
    }

    snapshots_ = std::make_unique<SnapshotManager>(opts_.data_dir);

    // 1. Restore latest snapshot (pages + blobs + schemas; skip index updates!)
    lsn_t recovered_lsn = 0;
    std::unordered_map<std::string, PersistedModuleRecord> recovered_mods;
    auto snap_res = snapshots_->LoadLatestSnapshot(store_);
    if (!snap_res) return std::unexpected(snap_res.error());
    if (snap_res->has_value()) {
        recovered_lsn = (*snap_res)->lsn;
        for (auto& m : (*snap_res)->modules) {
            recovered_mods[m.name] = std::move(m);
        }
    }

    // 2. Replay physical WAL tail after snapshot_lsn (skip index updates!)
    auto scan_res = WalReader::ReplayAfter(opts_.data_dir, recovered_lsn,
        [&](const WalRecord& rec) -> Result<void> {
            if (rec.lsn > recovered_lsn) recovered_lsn = rec.lsn;
            switch (rec.type) {
                case WalRecordType::TxDiff: {
                    auto diff = TxDiff::Decode(rec.payload);
                    if (!diff) return std::unexpected(diff.error());
                    return store_.ReplayTxDiff(*diff, false);
                }
                case WalRecordType::ModulePublish: {
                    auto mod = DecodeModulePublishWal(rec.payload);
                    if (!mod) return std::unexpected(mod.error());
                    recovered_mods[mod->name] = std::move(*mod);
                    return {};
                }
                case WalRecordType::ModuleDelete: {
                    WbinReader r(rec.payload);
                    std::string_view mname;
                    if (r.ReadStringView(mname)) {
                        recovered_mods.erase(std::string(mname));
                    }
                    return {};
                }
                case WalRecordType::Checkpoint:
                    return {};
            }
            return {};
        });
    if (!scan_res) return std::unexpected(scan_res.error());
    if (scan_res->max_lsn > recovered_lsn) recovered_lsn = scan_res->max_lsn;
    store_.SetCurrentLsn(recovered_lsn);

    // 3. Single bulk index rebuild across all restored tables!
    if (auto rb = store_.RebuildAllIndexes(); !rb) return rb;

    // 4. Defer WASM module restoration until first WASM call (or eager if modules exist -> <1ms via .cwasm!)
    if (!recovered_mods.empty()) {
        auto reg_res = EnsureWasm();
        if (!reg_res) return std::unexpected(reg_res.error());
        for (auto& [_, rec] : recovered_mods) {
            const std::string mname = rec.name;
            if (auto rr = (*reg_res)->RestoreModule(rec.name, rec.version, rec.sha256,
                                                    std::move(rec.wasm_bytes), rec.updated_at_us);
                !rr) {
                return rr;
            }
            if (const PersistentModule* restored = (*reg_res)->Find(mname)) {
                SyncSystemModuleRow(*restored, recovered_lsn, false, nullptr);
            }
        }
    }

    // 5. Open WAL writer at recovered_lsn
    auto w = WalManager::Open(opts_.data_dir, recovered_lsn, WalOptions{.mode = opts_.durability});
    if (!w) return std::unexpected(w.error());
    wal_ = std::move(*w);
    return {};
}

Result<WasmRuntime*> Engine::EnsureWasmRuntime() {
    std::lock_guard<std::mutex> lk(wasm_init_mu_);
    if (wasm_runtime_) return wasm_runtime_.get();
    auto rt = WasmRuntime::Create(opts_.wasm_config);
    if (!rt) return std::unexpected(rt.error());
    wasm_runtime_ = std::move(*rt);
    return wasm_runtime_.get();
}

Result<ModuleRegistry*> Engine::EnsureWasm() {
    if (module_registry_) return module_registry_.get();
    auto rt = EnsureWasmRuntime();
    if (!rt) return std::unexpected(rt.error());
    module_registry_ = std::make_unique<ModuleRegistry>(**rt);
    return module_registry_.get();
}

bool Engine::NeedDiffForAnyTable() const noexcept {
    return opts_.durability != DurabilityMode::Ephemeral || sub_hub_.HasAnySubscribers();
}

void Engine::ApplyStrictReadWait(HandledResult& out) const noexcept {
    if (opts_.durability == DurabilityMode::Strict && wal_) {
        const lsn_t cur = store_.CurrentLsn();
        if (cur > wal_->DurableLsn()) {
            out.wait_lsn = cur;
        }
    }
}

Result<lsn_t> Engine::FinishCommit(bool defer_strict_push,
                                   std::vector<SubscriptionHub::PendingPush>* deferred_pushes) {
    const bool durable = (opts_.durability != DurabilityMode::Ephemeral);
    const bool has_subs = sub_hub_.HasAnySubscribers();

    Result<TxDiff> diff_res =
        durable
            ? store_.CommitTx(true)
            : (has_subs
                   ? store_.CommitTx(false, [this](TableId tid) { return sub_hub_.HasSubscribers(tid); })
                   : store_.CommitTx(false));

    if (!diff_res) return std::unexpected(diff_res.error());
    const TxDiff& diff = *diff_res;
    if (diff.lsn == 0) return 0;

    // Clean up any subscriptions belonging to tables dropped in this transaction.
    for (const auto& op : diff.ddl_ops) {
        if (op.kind == DdlKind::DropTable) {
            sub_hub_.RemoveTable(op.table_id);
        }
    }

    if (durable && wal_) {
        if (auto wr = wal_->AppendTxDiff(diff); !wr) return std::unexpected(wr.error());
    }

    if (has_subs) {
        if (defer_strict_push && opts_.durability == DurabilityMode::Strict && deferred_pushes) {
            sub_hub_.CollectDiffPushes(diff, *deferred_pushes);
        } else {
            sub_hub_.BroadcastDiff(diff);
        }
    }

    if (durable && opts_.checkpoint_wal_records > 0 && wal_ &&
        wal_->RecordsSinceCheckpoint() >= opts_.checkpoint_wal_records) {
        (void)Checkpoint();
    }

    return diff.lsn;
}

Result<lsn_t> Engine::CommitEmbeddedTx() {
    std::vector<SubscriptionHub::PendingPush> deferred;
    const bool strict = (opts_.durability == DurabilityMode::Strict && wal_ != nullptr);
    auto lsn_res = FinishCommit(strict, strict ? &deferred : nullptr);
    if (!lsn_res) return std::unexpected(lsn_res.error());
    if (strict && *lsn_res > 0) {
        if (auto wr = wal_->WaitDurable(*lsn_res); !wr) {
            return std::unexpected(wr.error());
        }
        for (auto& p : deferred) {
            if (p.sink) p.sink(std::move(p.body));
        }
    }
    return *lsn_res;
}

Result<TableId> Engine::CreateTable(std::string name,
                                    std::vector<ColumnDef> columns,
                                    std::vector<IndexDef> extra_indexes) {
    store_.BeginTx();
    auto res = store_.CreateTable(std::move(name), std::move(columns), std::move(extra_indexes));
    if (!res) {
        store_.RollbackTx();
        return res;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) return std::unexpected(lsn_res.error());
    return *res;
}

Result<void> Engine::DropTable(TableId table_id) {
    store_.BeginTx();
    auto res = store_.DropTable(table_id);
    if (!res) {
        store_.RollbackTx();
        return res;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) return std::unexpected(lsn_res.error());
    sub_hub_.RemoveTable(table_id);
    return {};
}

Result<IndexId> Engine::CreateIndex(TableId table_id, std::string name, ColId col_id, IndexKind kind) {
    store_.BeginTx();
    auto res = store_.CreateIndex(table_id, std::move(name), col_id, kind);
    if (!res) {
        store_.RollbackTx();
        return res;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) return std::unexpected(lsn_res.error());
    return *res;
}

Result<void> Engine::DropIndex(TableId table_id, IndexId index_id) {
    store_.BeginTx();
    auto res = store_.DropIndex(table_id, index_id);
    if (!res) {
        store_.RollbackTx();
        return res;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) return std::unexpected(lsn_res.error());
    return {};
}

Result<void> Engine::AlterTableAddColumn(TableId table_id, ColumnDef col, Value default_val) {
    store_.BeginTx();
    auto res = store_.AlterTableAddColumn(table_id, std::move(col), std::move(default_val));
    if (!res) {
        store_.RollbackTx();
        return res;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) return std::unexpected(lsn_res.error());
    return {};
}

Result<void> Engine::AlterTableDropColumn(TableId table_id, ColId col_id) {
    store_.BeginTx();
    auto res = store_.AlterTableDropColumn(table_id, col_id);
    if (!res) {
        store_.RollbackTx();
        return res;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) return std::unexpected(lsn_res.error());
    return {};
}

Result<void> Engine::AlterTableRenameTable(TableId table_id, std::string new_name) {
    store_.BeginTx();
    auto res = store_.AlterTableRenameTable(table_id, std::move(new_name));
    if (!res) {
        store_.RollbackTx();
        return res;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) return std::unexpected(lsn_res.error());
    return {};
}

Result<void> Engine::AlterTableRenameColumn(TableId table_id, ColId col_id, std::string new_name) {
    store_.BeginTx();
    auto res = store_.AlterTableRenameColumn(table_id, col_id, std::move(new_name));
    if (!res) {
        store_.RollbackTx();
        return res;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) return std::unexpected(lsn_res.error());
    return {};
}

#ifndef WHISKDB_DISABLE_SQL
Result<SqlResult> Engine::ExecuteSql(std::string_view sql) {
    struct PendingModWal {
        bool is_delete{false};
        std::string name;
        std::optional<std::vector<uint8_t>> old_row;
    };
    std::vector<PendingModWal> pending_mods;

    SqlSystemModuleHooks hooks;
    hooks.write_module = [&](std::string_view name, std::span<const uint8_t> wasm_bytes, bool is_update) -> Result<void> {
        auto prep = PreparePublishOffActor(name, wasm_bytes);
        if (!prep) return std::unexpected(prep.error());
        auto reg_res = EnsureWasm();
        if (!reg_res) return std::unexpected(reg_res.error());
        std::optional<std::vector<uint8_t>> old_row = store_.GetSystemModuleRow(name);
        ModulePutOptions opts{};
        opts.create_only = !is_update;
        opts.update_only = is_update;
        auto det = (*reg_res)->InstallPreparedWithOptions(store_, std::move(*prep), opts);
        if (!det) return std::unexpected(det.error());
        if (const PersistentModule* installed = (*reg_res)->Find(det->name)) {
            std::vector<uint8_t> row_wbin;
            EncodeSystemModuleRow(ModuleRegistry::BuildDetails(*installed, true), row_wbin);
            (void)store_.UpsertSystemModuleRow(row_wbin);
        }
        pending_mods.push_back(PendingModWal{false, det->name, std::move(old_row)});
        return {};
    };
    hooks.delete_module = [&](std::string_view name) -> Result<bool> {
        if (!module_registry_ || !module_registry_->Remove(name)) {
            return false;
        }
        NotifyTickSchedule(std::string(name), 0);
        auto old_res = store_.DeleteSystemModuleRow(name);
        std::optional<std::vector<uint8_t>> old_row = old_res ? std::move(*old_res) : std::nullopt;
        pending_mods.push_back(PendingModWal{true, std::string(name), std::move(old_row)});
        return true;
    };

    store_.BeginTx();
    auto res = SqlFrontend::Execute(store_, sql, SqlExecuteOptions{true, true, &hooks});
    if (!res) {
        store_.RollbackTx();
        return res;
    }

    std::vector<SubscriptionHub::PendingPush> deferred;
    const bool strict = (opts_.durability == DurabilityMode::Strict && wal_ != nullptr);
    auto lsn_res = FinishCommit(strict, strict ? &deferred : nullptr);
    if (!lsn_res) return std::unexpected(lsn_res.error());
    lsn_t final_lsn = *lsn_res;

    for (auto& pm : pending_mods) {
        if (!pm.is_delete) {
            ApplyPendingTickSchedule(pm.name);
            const PersistentModule* installed = module_registry_ ? module_registry_->Find(pm.name) : nullptr;
            if (installed) {
                std::vector<uint8_t> new_row;
                EncodeSystemModuleRow(ModuleRegistry::BuildDetails(*installed, true), new_row);
                (void)store_.UpsertSystemModuleRow(new_row);
                if (opts_.durability != DurabilityMode::Ephemeral && wal_) {
                    const lsn_t mod_lsn = store_.CurrentLsn() + 1;
                    store_.SetCurrentLsn(mod_lsn);
                    PersistedModuleRecord rec{
                        .name = installed->name,
                        .version = installed->version,
                        .sha256 = installed->sha256,
                        .wasm_bytes = installed->wasm_bytes,
                        .updated_at_us = installed->updated_at_us,
                    };
                    std::vector<uint8_t> payload;
                    EncodeModulePublishWal(rec, payload);
                    if (auto wr = wal_->AppendRaw(mod_lsn, WalRecordType::ModulePublish, std::move(payload)); !wr) {
                        return std::unexpected(wr.error());
                    }
                    final_lsn = mod_lsn;
                }
                if (sub_hub_.HasSubscribers(kSystemModulesTableId)) {
                    TableDelta td;
                    td.table_id = kSystemModulesTableId;
                    td.inserted_count = 1;
                    td.inserted_rows = std::move(new_row);
                    if (pm.old_row && !pm.old_row->empty()) {
                        td.deleted_count = 1;
                        td.deleted_rows = std::move(*pm.old_row);
                    }
                    if (strict) sub_hub_.CollectTableDeltaPushes(final_lsn, td, deferred);
                    else sub_hub_.BroadcastTableDelta(final_lsn, td);
                }
            }
        } else {
            if (opts_.durability != DurabilityMode::Ephemeral && wal_) {
                const lsn_t del_lsn = store_.CurrentLsn() + 1;
                store_.SetCurrentLsn(del_lsn);
                std::vector<uint8_t> payload;
                WbinWriter w(payload);
                w.WriteString(pm.name);
                if (auto wr = wal_->AppendRaw(del_lsn, WalRecordType::ModuleDelete, std::move(payload)); !wr) {
                    return std::unexpected(wr.error());
                }
                final_lsn = del_lsn;
            }
            if (sub_hub_.HasSubscribers(kSystemModulesTableId) && pm.old_row && !pm.old_row->empty()) {
                TableDelta td;
                td.table_id = kSystemModulesTableId;
                td.deleted_count = 1;
                td.deleted_rows = std::move(*pm.old_row);
                if (strict) sub_hub_.CollectTableDeltaPushes(final_lsn, td, deferred);
                else sub_hub_.BroadcastTableDelta(final_lsn, td);
            }
        }
    }

    if (strict && final_lsn > 0) {
        if (auto wr = wal_->WaitDurable(final_lsn); !wr) {
            return std::unexpected(wr.error());
        }
        for (auto& p : deferred) {
            if (p.sink) p.sink(std::move(p.body));
        }
    }
    return *res;
}
#endif

Result<RowPointer> Engine::InsertRow(TableId table_id, std::span<const uint8_t> wbin) {
    store_.BeginTx();
    auto res = store_.InsertRow(table_id, wbin);
    if (!res) {
        store_.RollbackTx();
        return res;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) return std::unexpected(lsn_res.error());
    return *res;
}

Result<uint32_t> Engine::InsertBatch(TableId table_id, std::span<const uint8_t> packed_wbin) {
    store_.BeginTx();
    auto res = store_.InsertBatch(table_id, packed_wbin);
    if (!res) {
        store_.RollbackTx();
        return res;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) return std::unexpected(lsn_res.error());
    return *res;
}

Result<bool> Engine::UpdateByUniqueIndex(TableId table_id, IndexId index_id, std::span<const uint8_t> wbin) {
    store_.BeginTx();
    auto res = store_.UpdateByUniqueIndex(table_id, index_id, wbin);
    if (!res) {
        store_.RollbackTx();
        return res;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) return std::unexpected(lsn_res.error());
    return *res;
}

Result<uint32_t> Engine::UpdateBatchByUniqueIndex(TableId table_id, IndexId index_id,
                                                  std::span<const uint8_t> packed_wbin) {
    store_.BeginTx();
    auto res = store_.UpdateBatchByUniqueIndex(table_id, index_id, packed_wbin);
    if (!res) {
        store_.RollbackTx();
        return res;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) return std::unexpected(lsn_res.error());
    return *res;
}

Result<uint32_t> Engine::DeleteByIndexPoint(TableId table_id, IndexId index_id, const KeyView& key) {
    store_.BeginTx();
    auto res = store_.DeleteByIndexPoint(table_id, index_id, key);
    if (!res) {
        store_.RollbackTx();
        return res;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) return std::unexpected(lsn_res.error());
    return *res;
}

Result<void> Engine::ClearTable(TableId table_id) {
    store_.BeginTx();
    auto res = store_.ClearTable(table_id);
    if (!res) {
        store_.RollbackTx();
        return res;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) return std::unexpected(lsn_res.error());
    return {};
}

Result<PreparedModule> Engine::PreparePublishOffActor(std::string_view name,
                                                      std::span<const uint8_t> wasm_bytes) {
    if (name.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Module name cannot be empty");
    }
    auto rt_res = EnsureWasmRuntime();
    if (!rt_res) return std::unexpected(rt_res.error());

    std::string sha = Sha256Hex(wasm_bytes);
    auto compiled_res = (*rt_res)->CompileModule(wasm_bytes, sha);
    if (!compiled_res) return std::unexpected(compiled_res.error());

    return PreparedModule{
        .name = std::string(name),
        .sha256 = std::move(sha),
        .wasm_bytes = std::vector<uint8_t>(wasm_bytes.begin(), wasm_bytes.end()),
        .compiled = std::move(*compiled_res),
    };
}

void Engine::SyncSystemModuleRow(const PersistentModule& mod,
                                 lsn_t lsn,
                                 bool defer_strict_push,
                                 std::vector<SubscriptionHub::PendingPush>* deferred_pushes) {
    std::vector<uint8_t> new_row;
    EncodeSystemModuleRow(ModuleRegistry::BuildDetails(mod, true), new_row);
    std::vector<uint8_t> old_row;
    if (auto r = store_.UpsertSystemModuleRow(new_row, &old_row); !r) {
        LOG_WARN("Failed to sync _whisk_modules row for '{}': {}", mod.name, r.error().Message());
        return;
    }
    if (sub_hub_.HasSubscribers(kSystemModulesTableId)) {
        TableDelta td;
        td.table_id = kSystemModulesTableId;
        td.inserted_count = 1;
        td.inserted_rows = std::move(new_row);
        if (!old_row.empty()) {
            td.deleted_count = 1;
            td.deleted_rows = std::move(old_row);
        }
        if (defer_strict_push && opts_.durability == DurabilityMode::Strict && deferred_pushes) {
            sub_hub_.CollectTableDeltaPushes(lsn, td, *deferred_pushes);
        } else {
            sub_hub_.BroadcastTableDelta(lsn, td);
        }
    }
}

void Engine::RemoveSystemModuleRow(std::string_view name,
                                   lsn_t lsn,
                                   bool defer_strict_push,
                                   std::vector<SubscriptionHub::PendingPush>* deferred_pushes) {
    auto old_res = store_.DeleteSystemModuleRow(name);
    if (!old_res || !old_res->has_value() || (*old_res)->empty()) return;
    if (sub_hub_.HasSubscribers(kSystemModulesTableId)) {
        TableDelta td;
        td.table_id = kSystemModulesTableId;
        td.deleted_count = 1;
        td.deleted_rows = std::move(**old_res);
        if (defer_strict_push && opts_.durability == DurabilityMode::Strict && deferred_pushes) {
            sub_hub_.CollectTableDeltaPushes(lsn, td, *deferred_pushes);
        } else {
            sub_hub_.BroadcastTableDelta(lsn, td);
        }
    }
}

Result<ModuleDetails> Engine::PutPreparedModule(
    PreparedModule prepared,
    const ModulePutOptions& opts,
    bool defer_strict_push,
    std::vector<SubscriptionHub::PendingPush>* deferred_pushes,
    lsn_t* out_wait_lsn,
    SessionId session_id) {
    if (out_wait_lsn) *out_wait_lsn = 0;

    auto reg_res = EnsureWasm();
    if (!reg_res) return std::unexpected(reg_res.error());

    const bool strict = (opts_.durability == DurabilityMode::Strict && wal_ != nullptr);
    std::vector<SubscriptionHub::PendingPush> local_deferred;
    auto* push_target = defer_strict_push ? deferred_pushes : (strict ? &local_deferred : nullptr);

    const std::string mod_name = prepared.name;
    LifecycleHookRun hook_run{};
    store_.BeginTx();
    auto pub_res = (*reg_res)->InstallPreparedWithOptions(
        store_, std::move(prepared), opts, run_log_ ? &hook_run : nullptr);
    if (!pub_res) {
        store_.RollbackTx();
        (*reg_res)->DiscardPendingTickSchedule(mod_name);
        if (run_log_ && hook_run.ran) [[unlikely]] {
            const auto trigger = hook_run.is_update ? RunTriggerKind::Update : RunTriggerKind::Init;
            const std::string_view fname = hook_run.is_update ? "__update__" : "__init__";
            run_log_->Record(hook_run.timestamp_us, mod_name, fname, trigger,
                             hook_run.exec_us, hook_run.error_code, session_id, 0);
        }
        return pub_res;
    }

    auto lsn_res = FinishCommit(strict, push_target);
    if (!lsn_res) {
        (*reg_res)->DiscardPendingTickSchedule(mod_name);
        if (run_log_ && hook_run.ran) [[unlikely]] {
            const auto trigger = hook_run.is_update ? RunTriggerKind::Update : RunTriggerKind::Init;
            const std::string_view fname = hook_run.is_update ? "__update__" : "__init__";
            run_log_->Record(hook_run.timestamp_us, mod_name, fname, trigger,
                             hook_run.exec_us, lsn_res.error().Code(), session_id, 0);
        }
        return std::unexpected(lsn_res.error());
    }

    if (run_log_ && hook_run.ran) [[unlikely]] {
        const auto trigger = hook_run.is_update ? RunTriggerKind::Update : RunTriggerKind::Init;
        const std::string_view fname = hook_run.is_update ? "__update__" : "__init__";
        run_log_->Record(hook_run.timestamp_us, mod_name, fname, trigger,
                         hook_run.exec_us, ErrorCode::Ok, session_id, *lsn_res);
    }

    ApplyPendingTickSchedule(pub_res->name);

    lsn_t final_lsn = *lsn_res;
    const PersistentModule* installed = (*reg_res)->Find(pub_res->name);

    if (opts_.durability != DurabilityMode::Ephemeral && wal_) {
        const lsn_t mod_lsn = store_.CurrentLsn() + 1;
        store_.SetCurrentLsn(mod_lsn);
        PersistedModuleRecord rec{
            .name = pub_res->name,
            .version = pub_res->version,
            .sha256 = pub_res->sha256,
            .wasm_bytes = installed ? installed->wasm_bytes : std::vector<uint8_t>{},
            .updated_at_us = pub_res->updated_at_us,
        };
        std::vector<uint8_t> payload;
        EncodeModulePublishWal(rec, payload);
        if (auto wr = wal_->AppendRaw(mod_lsn, WalRecordType::ModulePublish, std::move(payload)); !wr) {
            return std::unexpected(wr.error());
        }
        final_lsn = mod_lsn;
    }

    if (installed) {
        SyncSystemModuleRow(*installed, final_lsn > 0 ? final_lsn : store_.CurrentLsn(), strict, push_target);
        pub_res = ModuleRegistry::BuildDetails(*installed, opts.return_wasm);
    }

    if (defer_strict_push) {
        if (out_wait_lsn) *out_wait_lsn = final_lsn;
    } else if (strict && final_lsn > 0) {
        if (auto dr = wal_->WaitDurable(final_lsn); !dr) {
            return std::unexpected(dr.error());
        }
        for (auto& p : local_deferred) {
            if (p.sink) p.sink(std::move(p.body));
        }
    }

    return *pub_res;
}

Result<ModuleInfo> Engine::InstallPreparedModule(
    PreparedModule prepared,
    bool defer_strict_push,
    std::vector<SubscriptionHub::PendingPush>* deferred_pushes,
    lsn_t* out_wait_lsn,
    SessionId session_id) {
    auto details = PutPreparedModule(std::move(prepared), ModulePutOptions{},
                                     defer_strict_push, deferred_pushes, out_wait_lsn, session_id);
    if (!details) return std::unexpected(details.error());
    return ModuleInfo{
        .name = std::move(details->name),
        .version = details->version,
        .sha256 = std::move(details->sha256),
        .exported_funcs = std::move(details->exported_funcs),
        .updated_at_us = details->updated_at_us,
        .test_funcs = std::move(details->test_funcs),
        .func_metas = std::move(details->func_metas),
    };
}

Result<ModuleInfo> Engine::PublishModule(std::string_view name, std::span<const uint8_t> wasm_bytes) {
    auto prep = PreparePublishOffActor(name, wasm_bytes);
    if (!prep) return std::unexpected(prep.error());
    return InstallPreparedModule(std::move(*prep), false, nullptr, nullptr);
}

Result<ModuleDetails> Engine::PutModule(std::string_view name,
                                        std::span<const uint8_t> wasm_bytes,
                                        ModulePutOptions opts) {
    auto prep = PreparePublishOffActor(name, wasm_bytes);
    if (!prep) return std::unexpected(prep.error());
    return PutPreparedModule(std::move(*prep), opts, false, nullptr, nullptr);
}

Result<ModuleDetails> Engine::GetModuleDetails(std::string_view name, bool include_wasm) const {
    if (!module_registry_) {
        return MAKE_ERROR(ErrorCode::NotFound, "Whisk module '{}' not found", name);
    }
    return module_registry_->GetDetails(name, include_wasm);
}

Result<std::vector<uint8_t>> Engine::CallWhisk(std::string_view module_name,
                                               std::string_view func_name,
                                               std::span<const uint8_t> args,
                                               SessionId session_id) {
    if (!run_log_) [[likely]] {
        if (!module_registry_) {
            return MAKE_ERROR(ErrorCode::NotFound, "Whisk module '{}' not found", module_name);
        }
        std::vector<uint8_t> out;
        store_.BeginTx();
        auto call_res = module_registry_->Call(store_, module_name, func_name, args, out, session_id);
        if (!call_res) {
            store_.RollbackTx();
            module_registry_->DiscardPendingTickSchedule(module_name);
            return std::unexpected(call_res.error());
        }
        auto lsn_res = CommitEmbeddedTx();
        if (!lsn_res) {
            module_registry_->DiscardPendingTickSchedule(module_name);
            return std::unexpected(lsn_res.error());
        }
        ApplyPendingTickSchedule(module_name);
        return out;
    }

    const int64_t ts_us = NowEpochUs();
    const auto t0 = std::chrono::steady_clock::now();
    if (!module_registry_) {
        run_log_->Record(ts_us, module_name, func_name, RunTriggerKind::Call,
                         ElapsedUsU64(t0), ErrorCode::NotFound, session_id, 0);
        return MAKE_ERROR(ErrorCode::NotFound, "Whisk module '{}' not found", module_name);
    }
    std::vector<uint8_t> out;
    store_.BeginTx();
    auto call_res = module_registry_->Call(store_, module_name, func_name, args, out, session_id);
    if (!call_res) {
        store_.RollbackTx();
        module_registry_->DiscardPendingTickSchedule(module_name);
        run_log_->Record(ts_us, module_name, func_name, RunTriggerKind::Call,
                         ElapsedUsU64(t0), call_res.error().Code(), session_id, 0);
        return std::unexpected(call_res.error());
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) {
        module_registry_->DiscardPendingTickSchedule(module_name);
        run_log_->Record(ts_us, module_name, func_name, RunTriggerKind::Call,
                         ElapsedUsU64(t0), lsn_res.error().Code(), session_id, 0);
        return std::unexpected(lsn_res.error());
    }
    ApplyPendingTickSchedule(module_name);
    run_log_->Record(ts_us, module_name, func_name, RunTriggerKind::Call,
                     ElapsedUsU64(t0), ErrorCode::Ok, session_id, *lsn_res);
    return out;
}

Result<std::vector<ModuleLogEntry>> Engine::GetModuleLogs(std::string_view module_name,
                                                          uint32_t limit) const {
    if (!module_registry_) {
        return MAKE_ERROR(ErrorCode::NotFound, "Whisk module '{}' not found", module_name);
    }
    return module_registry_->GetLogs(module_name, limit);
}

std::vector<RunLogEntry> Engine::GetRunLogs(std::string_view module_name, uint32_t limit) {
    if (!run_log_) return {};
    return run_log_->Recent(module_name, limit);
}

RunLogStats Engine::GetRunLogStats() const noexcept {
    if (!run_log_) return RunLogStats{};
    return run_log_->Stats();
}

uint64_t Engine::RunLogDroppedCount() const noexcept {
    return run_log_ ? run_log_->DroppedCount() : 0;
}

void Engine::FlushRunLogs() {
    if (run_log_) {
        run_log_->Flush();
    }
}

bool Engine::IsSessionAdmin(SessionId session_id) const noexcept {
    if (opts_.admin_token.empty()) return true;
    return admin_sessions_.contains(session_id);
}

void Engine::SetTickScheduleCallback(TickScheduleCallback cb) {
    std::lock_guard<std::mutex> lk(tick_cb_mu_);
    tick_cb_ = std::move(cb);
}

std::vector<std::pair<std::string, uint64_t>> Engine::ListTickSchedules() const {
    if (!module_registry_) return {};
    return module_registry_->ListTickSchedules();
}

uint64_t Engine::ModuleTickIntervalMs(std::string_view module_name) const {
    if (!module_registry_) return 0;
    const PersistentModule* mod = module_registry_->Find(module_name);
    return mod ? mod->tick_interval_ms : 0;
}

void Engine::NotifyTickSchedule(std::string module_name, uint64_t interval_ms) {
    TickScheduleCallback cb;
    {
        std::lock_guard<std::mutex> lk(tick_cb_mu_);
        cb = tick_cb_;
    }
    if (cb) {
        cb(std::move(module_name), interval_ms);
    }
}

void Engine::ApplyPendingTickSchedule(std::string_view module_name) {
    if (!module_registry_) return;
    if (auto next = module_registry_->CommitPendingTickSchedule(module_name)) {
        NotifyTickSchedule(std::string(module_name), *next);
        if (const PersistentModule* mod = module_registry_->Find(module_name)) {
            std::vector<uint8_t> row_wbin;
            EncodeSystemModuleRow(ModuleRegistry::BuildDetails(*mod, true), row_wbin);
            (void)store_.UpsertSystemModuleRow(row_wbin);
        }
    }
}

Result<void> Engine::RunScheduledTick(std::string_view module_name, uint64_t dt_ms) {
    const bool log_runs = (run_log_ != nullptr);
    const int64_t ts_us = log_runs ? NowEpochUs() : 0;
    const auto t0 = log_runs ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (!module_registry_) {
        if (log_runs) {
            run_log_->Record(ts_us, module_name, "__tick__", RunTriggerKind::Tick,
                             ElapsedUsU64(t0), ErrorCode::NotFound, 0, 0);
        }
        return MAKE_ERROR(ErrorCode::NotFound, "Whisk module '{}' not found", module_name);
    }
    store_.BeginTx();
    auto r = module_registry_->CallTick(store_, module_name, dt_ms);
    if (!r) {
        store_.RollbackTx();
        module_registry_->DiscardPendingTickSchedule(module_name);
        if (log_runs) {
            run_log_->Record(ts_us, module_name, "__tick__", RunTriggerKind::Tick,
                             ElapsedUsU64(t0), r.error().Code(), 0, 0);
        }
        return r;
    }
    auto lsn_res = CommitEmbeddedTx();
    if (!lsn_res) {
        module_registry_->DiscardPendingTickSchedule(module_name);
        if (log_runs) {
            run_log_->Record(ts_us, module_name, "__tick__", RunTriggerKind::Tick,
                             ElapsedUsU64(t0), lsn_res.error().Code(), 0, 0);
        }
        return std::unexpected(lsn_res.error());
    }
    ApplyPendingTickSchedule(module_name);
    if (log_runs) {
        run_log_->Record(ts_us, module_name, "__tick__", RunTriggerKind::Tick,
                         ElapsedUsU64(t0), ErrorCode::Ok, 0, *lsn_res);
    }
    return {};
}

Result<std::vector<uint8_t>> Engine::CallWhiskTest(std::string_view module_name,
                                                   std::string_view test_func_name) {
    const bool log_runs = (run_log_ != nullptr);
    const int64_t ts_us = log_runs ? NowEpochUs() : 0;
    const auto t0 = log_runs ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (!module_registry_) {
        if (log_runs) {
            run_log_->Record(ts_us, module_name, test_func_name, RunTriggerKind::Test,
                             ElapsedUsU64(t0), ErrorCode::NotFound, 0, 0);
        }
        return MAKE_ERROR(ErrorCode::NotFound, "Whisk module '{}' not found", module_name);
    }
    std::vector<uint8_t> out;
    store_.BeginTx();
    auto call_res = module_registry_->CallTest(store_, module_name, test_func_name, out);
    store_.RollbackTx();
    if (!call_res) {
        if (log_runs) {
            run_log_->Record(ts_us, module_name, test_func_name, RunTriggerKind::Test,
                             ElapsedUsU64(t0), call_res.error().Code(), 0, 0);
        }
        return std::unexpected(call_res.error());
    }
    if (log_runs) {
        run_log_->Record(ts_us, module_name, test_func_name, RunTriggerKind::Test,
                         ElapsedUsU64(t0), ErrorCode::Ok, 0, 0);
    }
    return out;
}

std::vector<std::string> Engine::ListModuleTestFuncs(std::string_view module_name) const {
    if (!module_registry_) return {};
    return module_registry_->ListTestFuncs(module_name);
}

Result<std::vector<FuncMeta>> Engine::GetModuleFuncMeta(std::string_view module_name) const {
    if (!module_registry_) {
        return MAKE_ERROR(ErrorCode::NotFound, "Whisk module '{}' not found", module_name);
    }
    const PersistentModule* mod = module_registry_->Find(module_name);
    if (!mod) {
        return MAKE_ERROR(ErrorCode::NotFound, "Whisk module '{}' not found", module_name);
    }
    return mod->func_metas;
}

Result<bool> Engine::DeleteModuleInternal(std::string_view name,
                                          bool defer_strict_push,
                                          std::vector<SubscriptionHub::PendingPush>* deferred_pushes,
                                          lsn_t* out_wait_lsn) {
    if (out_wait_lsn) *out_wait_lsn = 0;
    if (!module_registry_ || !module_registry_->Remove(name)) {
        return false;
    }
    NotifyTickSchedule(std::string(name), 0);

    const bool strict = (opts_.durability == DurabilityMode::Strict && wal_ != nullptr);
    std::vector<SubscriptionHub::PendingPush> local_deferred;
    auto* push_target = defer_strict_push ? deferred_pushes : (strict ? &local_deferred : nullptr);

    lsn_t del_lsn = store_.CurrentLsn();
    if (opts_.durability != DurabilityMode::Ephemeral && wal_) {
        del_lsn = store_.CurrentLsn() + 1;
        store_.SetCurrentLsn(del_lsn);
        std::vector<uint8_t> payload;
        WbinWriter w(payload);
        w.WriteString(name);
        if (auto wr = wal_->AppendRaw(del_lsn, WalRecordType::ModuleDelete, std::move(payload)); !wr) {
            return std::unexpected(wr.error());
        }
    }

    RemoveSystemModuleRow(name, del_lsn, strict, push_target);

    if (defer_strict_push) {
        if (out_wait_lsn) *out_wait_lsn = del_lsn;
    } else if (strict && del_lsn > 0) {
        if (auto dr = wal_->WaitDurable(del_lsn); !dr) {
            return std::unexpected(dr.error());
        }
        for (auto& p : local_deferred) {
            if (p.sink) p.sink(std::move(p.body));
        }
    }
    return true;
}

Result<void> Engine::DeleteModule(std::string_view name) {
    auto r = DeleteModuleInternal(name, false, nullptr, nullptr);
    if (!r) return std::unexpected(r.error());
    if (!*r) {
        return MAKE_ERROR(ErrorCode::NotFound, "Whisk module '{}' not found", name);
    }
    return {};
}

std::vector<ModuleInfo> Engine::ListModules() const {
    if (!module_registry_) return {};
    return module_registry_->List();
}

std::vector<PersistedModuleRecord> Engine::CollectPersistedModules() const {
    std::vector<PersistedModuleRecord> out;
    if (!module_registry_) return out;
    for (const auto& info : module_registry_->List()) {
        if (const PersistentModule* m = module_registry_->Find(info.name)) {
            out.push_back(PersistedModuleRecord{
                .name = m->name,
                .version = m->version,
                .sha256 = m->sha256,
                .wasm_bytes = m->wasm_bytes,
                .updated_at_us = m->updated_at_us,
            });
        }
    }
    return out;
}

Result<lsn_t> Engine::Checkpoint() {
    if (opts_.durability == DurabilityMode::Ephemeral || !snapshots_) {
        return store_.CurrentLsn();
    }
    if (wal_) {
        if (auto r = wal_->FlushAndSync(); !r) return std::unexpected(r.error());
    }
    auto snap_lsn = snapshots_->SaveSnapshot(store_, CollectPersistedModules());
    if (!snap_lsn) return snap_lsn;
    if (wal_) {
        if (auto r = wal_->PruneUpTo(*snap_lsn); !r) return std::unexpected(r.error());
    }
    (void)snapshots_->PruneOlderThan(*snap_lsn);
    return *snap_lsn;
}

EngineStats Engine::Stats() const noexcept {
    const uint64_t alloc_pages = store_.AllocatedPageCount();
    const uint64_t p_bytes = alloc_pages * Page::kPageSize;
    const uint64_t b_bytes = store_.Blobs().TotalBytes();
    const auto wasm_mem = module_registry_ ? module_registry_->MemoryStats()
                                           : ModuleRegistry::WasmMemoryStats{};
    return EngineStats{
        .current_lsn = store_.CurrentLsn(),
        .durable_lsn = wal_ ? wal_->DurableLsn() : store_.CurrentLsn(),
        .table_count = static_cast<uint32_t>(store_.TableCount()),
        .module_count = module_registry_ ? static_cast<uint32_t>(module_registry_->Size()) : 0,
        .active_subscriptions = static_cast<uint32_t>(sub_hub_.TotalSubscriptions()),
        .durability = opts_.durability,
        .wal_records_since_checkpoint = wal_ ? wal_->RecordsSinceCheckpoint() : 0,
        .allocated_pages = alloc_pages,
        .page_bytes = p_bytes,
        .blob_bytes = b_bytes,
        .wasm_memory_bytes = wasm_mem.linear_memory_bytes,
        .wasm_code_bytes = wasm_mem.code_bytes,
    };
}

void Engine::FlushEmbeddedLifecycleResult(HandledResult& res) {
    if (opts_.durability == DurabilityMode::Strict && wal_ && res.wait_lsn > 0) {
        (void)wal_->WaitDurable(res.wait_lsn);
    }
    for (auto& p : res.pending_pushes) {
        if (p.sink) p.sink(std::move(p.body));
    }
}

HandledResult Engine::HandleSessionOpened(SessionId session_id) {
    HandledResult out;
    if (!module_registry_) return out;

    const bool log_runs = (run_log_ != nullptr);
    for (const auto& mname : module_registry_->ModulesWithOnConnect()) {
        const int64_t ts_us = log_runs ? NowEpochUs() : 0;
        const auto t0 = log_runs ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        store_.BeginTx();
        auto r = module_registry_->CallOnConnect(store_, mname, session_id);
        if (!r) {
            store_.RollbackTx();
            module_registry_->DiscardPendingTickSchedule(mname);
            if (log_runs) {
                run_log_->Record(ts_us, mname, "__on_connect__", RunTriggerKind::OnConnect,
                                 ElapsedUsU64(t0), r.error().Code(), session_id, 0);
            }
            LOG_WARN("[whisk:{}] __on_connect__ failed: {}", mname, r.error().Message());
            continue;
        }
        auto lsn_res = FinishCommit(true, &out.pending_pushes);
        if (!lsn_res) {
            module_registry_->DiscardPendingTickSchedule(mname);
            if (log_runs) {
                run_log_->Record(ts_us, mname, "__on_connect__", RunTriggerKind::OnConnect,
                                 ElapsedUsU64(t0), lsn_res.error().Code(), session_id, 0);
            }
            LOG_WARN("[whisk:{}] __on_connect__ commit failed: {}", mname, lsn_res.error().Message());
            continue;
        }
        if (*lsn_res > out.wait_lsn) out.wait_lsn = *lsn_res;
        ApplyPendingTickSchedule(mname);
        if (log_runs) {
            run_log_->Record(ts_us, mname, "__on_connect__", RunTriggerKind::OnConnect,
                             ElapsedUsU64(t0), ErrorCode::Ok, session_id, *lsn_res);
        }
    }
    return out;
}

HandledResult Engine::HandleSessionClosed(SessionId session_id) {
    sub_hub_.UnsubscribeSession(session_id);
    admin_sessions_.erase(session_id);

    HandledResult out;
    if (!module_registry_) return out;

    const bool log_runs = (run_log_ != nullptr);
    for (const auto& mname : module_registry_->ModulesWithOnDisconnect()) {
        const int64_t ts_us = log_runs ? NowEpochUs() : 0;
        const auto t0 = log_runs ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        store_.BeginTx();
        auto r = module_registry_->CallOnDisconnect(store_, mname, session_id);
        if (!r) {
            store_.RollbackTx();
            module_registry_->DiscardPendingTickSchedule(mname);
            if (log_runs) {
                run_log_->Record(ts_us, mname, "__on_disconnect__", RunTriggerKind::OnDisconnect,
                                 ElapsedUsU64(t0), r.error().Code(), session_id, 0);
            }
            LOG_WARN("[whisk:{}] __on_disconnect__ failed: {}", mname, r.error().Message());
            continue;
        }
        auto lsn_res = FinishCommit(true, &out.pending_pushes);
        if (!lsn_res) {
            module_registry_->DiscardPendingTickSchedule(mname);
            if (log_runs) {
                run_log_->Record(ts_us, mname, "__on_disconnect__", RunTriggerKind::OnDisconnect,
                                 ElapsedUsU64(t0), lsn_res.error().Code(), session_id, 0);
            }
            LOG_WARN("[whisk:{}] __on_disconnect__ commit failed: {}", mname, lsn_res.error().Message());
            continue;
        }
        if (*lsn_res > out.wait_lsn) out.wait_lsn = *lsn_res;
        ApplyPendingTickSchedule(mname);
        if (log_runs) {
            run_log_->Record(ts_us, mname, "__on_disconnect__", RunTriggerKind::OnDisconnect,
                             ElapsedUsU64(t0), ErrorCode::Ok, session_id, *lsn_res);
        }
    }
    return out;
}

HandledResult Engine::HandleScheduledTick(std::string_view module_name, uint64_t dt_ms) {
    HandledResult out;
    if (!module_registry_) return out;

    const bool log_runs = (run_log_ != nullptr);
    const int64_t ts_us = log_runs ? NowEpochUs() : 0;
    const auto t0 = log_runs ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    store_.BeginTx();
    auto r = module_registry_->CallTick(store_, module_name, dt_ms);
    if (!r) {
        store_.RollbackTx();
        module_registry_->DiscardPendingTickSchedule(module_name);
        if (log_runs) {
            run_log_->Record(ts_us, module_name, "__tick__", RunTriggerKind::Tick,
                             ElapsedUsU64(t0), r.error().Code(), 0, 0);
        }
        LOG_WARN("[whisk:{}] __tick__ failed: {}", module_name, r.error().Message());
        return out;
    }
    auto lsn_res = FinishCommit(true, &out.pending_pushes);
    if (!lsn_res) {
        module_registry_->DiscardPendingTickSchedule(module_name);
        if (log_runs) {
            run_log_->Record(ts_us, module_name, "__tick__", RunTriggerKind::Tick,
                             ElapsedUsU64(t0), lsn_res.error().Code(), 0, 0);
        }
        LOG_WARN("[whisk:{}] __tick__ commit failed: {}", module_name, lsn_res.error().Message());
        return out;
    }
    out.wait_lsn = *lsn_res;
    ApplyPendingTickSchedule(module_name);
    if (log_runs) {
        run_log_->Record(ts_us, module_name, "__tick__", RunTriggerKind::Tick,
                         ElapsedUsU64(t0), ErrorCode::Ok, 0, *lsn_res);
    }
    return out;
}

void Engine::OnSessionOpened(SessionId session_id) {
    auto res = HandleSessionOpened(session_id);
    FlushEmbeddedLifecycleResult(res);
}

void Engine::OnSessionClosed(SessionId session_id) {
    auto res = HandleSessionClosed(session_id);
    FlushEmbeddedLifecycleResult(res);
}

// -----------------------------------------------------------------------------
// Wire Protocol v2 Dispatcher
// -----------------------------------------------------------------------------
HandledResult Engine::HandleInstallPreparedModule(
    SessionId session_id,
    uint32_t req_id,
    Result<PreparedModule> prepared_res,
    std::chrono::steady_clock::time_point started_at) {
    HandledResult out;
    out.response.req_id = req_id;
    out.response.status = ErrorCode::Ok;

    auto fail = [&](const Error& err) -> HandledResult {
        out.response.status = err.Code();
        out.response.exec_us = ElapsedUs(started_at);
        out.response.payload.clear();
        EncodeErrorPayload(out.response.payload, err);
        return out;
    };

    if (!IsSessionAdmin(session_id)) {
        return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
    }

    if (!prepared_res) {
        return fail(prepared_res.error());
    }

    lsn_t wait_lsn = 0;
    auto pub_res = InstallPreparedModule(std::move(*prepared_res), true, &out.pending_pushes, &wait_lsn, session_id);
    if (!pub_res) {
        return fail(pub_res.error());
    }
    if (wait_lsn > 0) {
        out.wait_lsn = wait_lsn;
    } else {
        ApplyStrictReadWait(out);
    }

    EncodePublishReply(*pub_res, out.response.payload);
    out.response.exec_us = ElapsedUs(started_at);
    return out;
}

HandledResult Engine::HandlePutPreparedModule(
    SessionId session_id,
    uint32_t req_id,
    Result<PreparedModule> prepared_res,
    ModulePutOptions opts,
    std::chrono::steady_clock::time_point started_at) {
    HandledResult out;
    out.response.req_id = req_id;
    out.response.status = ErrorCode::Ok;

    auto fail = [&](const Error& err) -> HandledResult {
        out.response.status = err.Code();
        out.response.exec_us = ElapsedUs(started_at);
        out.response.payload.clear();
        EncodeErrorPayload(out.response.payload, err);
        return out;
    };

    if (!IsSessionAdmin(session_id)) {
        return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
    }

    if (!prepared_res) {
        return fail(prepared_res.error());
    }

    lsn_t wait_lsn = 0;
    auto put_res = PutPreparedModule(std::move(*prepared_res), opts, true, &out.pending_pushes, &wait_lsn);
    if (!put_res) {
        return fail(put_res.error());
    }
    if (wait_lsn > 0) {
        out.wait_lsn = wait_lsn;
    } else {
        ApplyStrictReadWait(out);
    }

    EncodeModuleDetails(*put_res, out.response.payload);
    out.response.exec_us = ElapsedUs(started_at);
    return out;
}

HandledResult Engine::HandleRequest(SessionId session_id, const Request& req, const PushSink& session_sink) {
    const auto t0 = std::chrono::steady_clock::now();
    HandledResult out;
    out.response.req_id = req.req_id;
    out.response.status = ErrorCode::Ok;

    auto fail = [&](const Error& err) -> HandledResult {
        out.response.status = err.Code();
        out.response.exec_us = ElapsedUs(t0);
        out.response.payload.clear();
        EncodeErrorPayload(out.response.payload, err);
        return out;
    };

    WbinReader r(req.payload);

    switch (req.opcode) {
        case Opcode::Ping: {
            out.response.payload = {'P', 'O', 'N', 'G'};
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::Stats: {
            const EngineStats st = Stats();
            WbinWriter w(out.response.payload);
            w.WriteU64(st.current_lsn);
            w.WriteU64(st.durable_lsn);
            w.WriteU32(st.table_count);
            w.WriteU32(st.module_count);
            w.WriteU32(st.active_subscriptions);
            w.WriteU8(static_cast<uint8_t>(st.durability));
            w.WriteU64(st.wal_records_since_checkpoint);
            w.WriteU64(st.allocated_pages);
            w.WriteU64(st.page_bytes);
            w.WriteU64(st.blob_bytes);
            w.WriteU64(st.wasm_memory_bytes);
            w.WriteU64(st.wasm_code_bytes);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::ListSchema: {
            bool include_system = false;
            if (r.Remaining() >= 1) {
                uint8_t flags = 0;
                if (!r.ReadU8(flags)) {
                    return fail(Error(ErrorCode::ProtocolError, "Malformed ListSchema flags"));
                }
                include_system = (flags & 0x01) != 0;
            }
            auto schemas = store_.ListSchemas(include_system);
            WbinWriter w(out.response.payload);
            w.WriteU32(static_cast<uint32_t>(schemas.size()));
            for (const TableSchema* s : schemas) {
                s->Encode(out.response.payload);
            }
            ApplyStrictReadWait(out);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::CreateTable: {
            std::string_view tname;
            uint16_t col_count = 0;
            if (!r.ReadStringView(tname) || !r.ReadU16(col_count)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed CreateTable payload"));
            }
            std::vector<ColumnDef> cols;
            cols.reserve(col_count);
            for (uint16_t i = 0; i < col_count; ++i) {
                std::string_view cname;
                uint8_t ctype = 0, flags = 0;
                if (!r.ReadStringView(cname) || !r.ReadU8(ctype) || !r.ReadU8(flags)) {
                    return fail(Error(ErrorCode::ProtocolError, "Truncated ColumnDef"));
                }
                if (!IsValidColumnTypeU8(ctype)) {
                    return fail(Error(ErrorCode::ProtocolError, "Invalid ColumnType in CreateTable"));
                }
                cols.push_back(ColumnDef{
                    .name = std::string(cname),
                    .type = static_cast<ColumnType>(ctype),
                    .nullable = (flags & 0x01) != 0,
                    .primary_key = (flags & 0x02) != 0,
                    .auto_inc = (flags & 0x04) != 0,
                });
            }
            uint16_t extra_idx = 0;
            std::vector<IndexDef> idxs;
            if (r.Remaining() >= 2 && r.ReadU16(extra_idx)) {
                idxs.reserve(extra_idx);
                for (uint16_t i = 0; i < extra_idx; ++i) {
                    std::string_view iname;
                    ColId cid = 0;
                    uint8_t ikind = 0;
                    if (!r.ReadStringView(iname) || !r.ReadU16(cid) || !r.ReadU8(ikind)) {
                        return fail(Error(ErrorCode::ProtocolError, "Truncated IndexDef"));
                    }
                    idxs.push_back(IndexDef{kInvalidIndexId, std::string(iname), cid, static_cast<IndexKind>(ikind)});
                }
            }

            store_.BeginTx();
            auto tid_res = store_.CreateTable(std::string(tname), std::move(cols), std::move(idxs));
            if (!tid_res) {
                store_.RollbackTx();
                return fail(tid_res.error());
            }
            auto lsn_res = FinishCommit(true, &out.pending_pushes);
            if (!lsn_res) return fail(lsn_res.error());
            out.wait_lsn = *lsn_res;

            WbinWriter w(out.response.payload);
            w.WriteU32(*tid_res);
            store_.GetTable(*tid_res)->Schema().Encode(out.response.payload);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::DropTable: {
            if (!IsSessionAdmin(session_id)) {
                return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
            }
            TableId tid = 0;
            if (!r.ReadU32(tid)) return fail(Error(ErrorCode::ProtocolError, "Missing table_id"));
            store_.BeginTx();
            auto res = store_.DropTable(tid);
            if (!res) { store_.RollbackTx(); return fail(res.error()); }
            auto lsn_res = FinishCommit(true, &out.pending_pushes);
            if (!lsn_res) return fail(lsn_res.error());
            sub_hub_.RemoveTable(tid);
            out.wait_lsn = *lsn_res;
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::CreateIndex: {
            TableId tid = 0;
            std::string_view iname;
            ColId cid = 0;
            uint8_t ikind = 0;
            if (!r.ReadU32(tid) || !r.ReadStringView(iname) || !r.ReadU16(cid) || !r.ReadU8(ikind)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed CreateIndex payload"));
            }
            store_.BeginTx();
            auto res = store_.CreateIndex(tid, std::string(iname), cid, static_cast<IndexKind>(ikind));
            if (!res) { store_.RollbackTx(); return fail(res.error()); }
            auto lsn_res = FinishCommit(true, &out.pending_pushes);
            if (!lsn_res) return fail(lsn_res.error());
            out.wait_lsn = *lsn_res;
            WbinWriter w(out.response.payload);
            w.WriteU32(*res);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::DropIndex: {
            if (!IsSessionAdmin(session_id)) {
                return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
            }
            TableId tid = 0;
            IndexId iid = 0;
            if (!r.ReadU32(tid) || !r.ReadU32(iid)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed DropIndex payload"));
            }
            store_.BeginTx();
            auto res = store_.DropIndex(tid, iid);
            if (!res) { store_.RollbackTx(); return fail(res.error()); }
            auto lsn_res = FinishCommit(true, &out.pending_pushes);
            if (!lsn_res) return fail(lsn_res.error());
            out.wait_lsn = *lsn_res;
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::AlterTable: {
            if (!IsSessionAdmin(session_id)) {
                return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
            }
            TableId tid = 0;
            uint8_t op = 0;
            if (!r.ReadU32(tid) || !r.ReadU8(op)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed AlterTable payload"));
            }
            store_.BeginTx();
            Result<void> alter_res{};
            switch (op) {
                case 1: { // AddColumn
                    std::string_view cname;
                    uint8_t ctype_u8 = 0, flags = 0, has_default = 0;
                    if (!r.ReadStringView(cname) || !r.ReadU8(ctype_u8) ||
                        !r.ReadU8(flags) || !r.ReadU8(has_default)) {
                        store_.RollbackTx();
                        return fail(Error(ErrorCode::ProtocolError, "Truncated AlterTable AddColumn payload"));
                    }
                    if (!IsValidColumnTypeU8(ctype_u8)) {
                        store_.RollbackTx();
                        return fail(Error(ErrorCode::ProtocolError, "Invalid ColumnType in AlterTable AddColumn"));
                    }
                    const auto ctype = static_cast<ColumnType>(ctype_u8);
                    Value default_val{std::monostate{}};
                    if (has_default != 0) {
                        auto dv = ReadTypedWbinValue(r, ctype);
                        if (!dv) {
                            store_.RollbackTx();
                            return fail(dv.error());
                        }
                        default_val = std::move(*dv);
                    }
                    ColumnDef col{
                        .name = std::string(cname),
                        .type = ctype,
                        .nullable = (flags & 0x01) != 0,
                        .primary_key = (flags & 0x02) != 0,
                        .auto_inc = (flags & 0x04) != 0,
                    };
                    alter_res = store_.AlterTableAddColumn(tid, std::move(col), std::move(default_val));
                    break;
                }
                case 2: { // DropColumn
                    ColId col_id = 0;
                    if (!r.ReadU16(col_id)) {
                        store_.RollbackTx();
                        return fail(Error(ErrorCode::ProtocolError, "Truncated AlterTable DropColumn payload"));
                    }
                    alter_res = store_.AlterTableDropColumn(tid, col_id);
                    break;
                }
                case 3: { // RenameTable
                    std::string_view new_name;
                    if (!r.ReadStringView(new_name)) {
                        store_.RollbackTx();
                        return fail(Error(ErrorCode::ProtocolError, "Truncated AlterTable RenameTable payload"));
                    }
                    alter_res = store_.AlterTableRenameTable(tid, std::string(new_name));
                    break;
                }
                case 4: { // RenameColumn
                    ColId col_id = 0;
                    std::string_view new_name;
                    if (!r.ReadU16(col_id) || !r.ReadStringView(new_name)) {
                        store_.RollbackTx();
                        return fail(Error(ErrorCode::ProtocolError, "Truncated AlterTable RenameColumn payload"));
                    }
                    alter_res = store_.AlterTableRenameColumn(tid, col_id, std::string(new_name));
                    break;
                }
                default:
                    store_.RollbackTx();
                    return fail(Error(ErrorCode::ProtocolError, "Unknown AlterTable operation"));
            }
            if (!alter_res) {
                store_.RollbackTx();
                return fail(alter_res.error());
            }
            auto lsn_res = FinishCommit(true, &out.pending_pushes);
            if (!lsn_res) return fail(lsn_res.error());
            if (*lsn_res > 0) {
                out.wait_lsn = *lsn_res;
            } else {
                ApplyStrictReadWait(out);
            }
            const Table* tbl = store_.GetTable(tid);
            if (!tbl) return fail(Error(ErrorCode::Internal, "Altered table missing after commit"));
            tbl->Schema().Encode(out.response.payload);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::Auth: {
            std::string_view token;
            if (!r.ReadStringView(token)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed Auth payload"));
            }
            if (!HasAdminToken()) {
                admin_sessions_.insert(session_id);
                out.response.exec_us = ElapsedUs(t0);
                return out;
            }
            if (!ConstantTimeEquals(token, opts_.admin_token)) {
                admin_sessions_.erase(session_id);
                return fail(Error(ErrorCode::AccessDenied, "Invalid admin token"));
            }
            admin_sessions_.insert(session_id);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::Snapshot: {
            if (!IsSessionAdmin(session_id)) {
                return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
            }
            auto res = Checkpoint();
            if (!res) return fail(res.error());
            WbinWriter w(out.response.payload);
            w.WriteU64(*res);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::SqlQuery: {
#ifndef WHISKDB_DISABLE_SQL
            std::string_view sql;
            if (!r.ReadStringView(sql)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed SqlQuery payload"));
            }

            struct PendingModWal {
                bool is_delete{false};
                std::string name;
                std::optional<std::vector<uint8_t>> old_row;
            };
            std::vector<PendingModWal> pending_mods;

            SqlSystemModuleHooks hooks;
            hooks.write_module = [&](std::string_view name, std::span<const uint8_t> wasm_bytes, bool is_update) -> Result<void> {
                auto prep = PreparePublishOffActor(name, wasm_bytes);
                if (!prep) return std::unexpected(prep.error());
                auto reg_res = EnsureWasm();
                if (!reg_res) return std::unexpected(reg_res.error());
                std::optional<std::vector<uint8_t>> old_row = store_.GetSystemModuleRow(name);
                ModulePutOptions opts{};
                opts.create_only = !is_update;
                opts.update_only = is_update;
                auto det = (*reg_res)->InstallPreparedWithOptions(store_, std::move(*prep), opts);
                if (!det) return std::unexpected(det.error());
                if (const PersistentModule* installed = (*reg_res)->Find(det->name)) {
                    std::vector<uint8_t> row_wbin;
                    EncodeSystemModuleRow(ModuleRegistry::BuildDetails(*installed, true), row_wbin);
                    (void)store_.UpsertSystemModuleRow(row_wbin);
                }
                pending_mods.push_back(PendingModWal{false, det->name, std::move(old_row)});
                return {};
            };
            hooks.delete_module = [&](std::string_view name) -> Result<bool> {
                if (!module_registry_ || !module_registry_->Remove(name)) {
                    return false;
                }
                NotifyTickSchedule(std::string(name), 0);
                auto old_res = store_.DeleteSystemModuleRow(name);
                std::optional<std::vector<uint8_t>> old_row = old_res ? std::move(*old_res) : std::nullopt;
                pending_mods.push_back(PendingModWal{true, std::string(name), std::move(old_row)});
                return true;
            };

            store_.BeginTx();
            auto res = SqlFrontend::Execute(
                store_, sql,
                SqlExecuteOptions{.allow_drop_table = IsSessionAdmin(session_id),
                                  .allow_admin_ddl = IsSessionAdmin(session_id),
                                  .module_hooks = &hooks});
            if (!res) {
                store_.RollbackTx();
                return fail(res.error());
            }
            auto lsn_res = FinishCommit(true, &out.pending_pushes);
            if (!lsn_res) return fail(lsn_res.error());
            lsn_t final_lsn = *lsn_res;

            const bool strict = (opts_.durability == DurabilityMode::Strict && wal_ != nullptr);
            for (auto& pm : pending_mods) {
                if (!pm.is_delete) {
                    ApplyPendingTickSchedule(pm.name);
                    const PersistentModule* installed = module_registry_ ? module_registry_->Find(pm.name) : nullptr;
                    if (installed) {
                        std::vector<uint8_t> new_row;
                        EncodeSystemModuleRow(ModuleRegistry::BuildDetails(*installed, true), new_row);
                        (void)store_.UpsertSystemModuleRow(new_row);
                        if (opts_.durability != DurabilityMode::Ephemeral && wal_) {
                            const lsn_t mod_lsn = store_.CurrentLsn() + 1;
                            store_.SetCurrentLsn(mod_lsn);
                            PersistedModuleRecord rec{
                                .name = installed->name,
                                .version = installed->version,
                                .sha256 = installed->sha256,
                                .wasm_bytes = installed->wasm_bytes,
                                .updated_at_us = installed->updated_at_us,
                            };
                            std::vector<uint8_t> payload;
                            EncodeModulePublishWal(rec, payload);
                            if (auto wr = wal_->AppendRaw(mod_lsn, WalRecordType::ModulePublish, std::move(payload)); !wr) {
                                return fail(wr.error());
                            }
                            final_lsn = mod_lsn;
                        }
                        if (sub_hub_.HasSubscribers(kSystemModulesTableId)) {
                            TableDelta td;
                            td.table_id = kSystemModulesTableId;
                            td.inserted_count = 1;
                            td.inserted_rows = std::move(new_row);
                            if (pm.old_row && !pm.old_row->empty()) {
                                td.deleted_count = 1;
                                td.deleted_rows = std::move(*pm.old_row);
                            }
                            const lsn_t push_lsn = final_lsn > 0 ? final_lsn : store_.CurrentLsn();
                            if (strict) sub_hub_.CollectTableDeltaPushes(push_lsn, td, out.pending_pushes);
                            else sub_hub_.BroadcastTableDelta(push_lsn, td);
                        }
                    }
                } else {
                    if (opts_.durability != DurabilityMode::Ephemeral && wal_) {
                        const lsn_t del_lsn = store_.CurrentLsn() + 1;
                        store_.SetCurrentLsn(del_lsn);
                        std::vector<uint8_t> payload;
                        WbinWriter w(payload);
                        w.WriteString(pm.name);
                        if (auto wr = wal_->AppendRaw(del_lsn, WalRecordType::ModuleDelete, std::move(payload)); !wr) {
                            return fail(wr.error());
                        }
                        final_lsn = del_lsn;
                    }
                    if (sub_hub_.HasSubscribers(kSystemModulesTableId) && pm.old_row && !pm.old_row->empty()) {
                        TableDelta td;
                        td.table_id = kSystemModulesTableId;
                        td.deleted_count = 1;
                        td.deleted_rows = std::move(*pm.old_row);
                        const lsn_t push_lsn = final_lsn > 0 ? final_lsn : store_.CurrentLsn();
                        if (strict) sub_hub_.CollectTableDeltaPushes(push_lsn, td, out.pending_pushes);
                        else sub_hub_.BroadcastTableDelta(push_lsn, td);
                    }
                }
            }

            if (final_lsn > 0) {
                out.wait_lsn = final_lsn;
            } else {
                ApplyStrictReadWait(out);
            }
            res->Encode(out.response.payload);
            out.response.exec_us = ElapsedUs(t0);
            return out;
#else
            return fail(Error(ErrorCode::NotImplemented, "SQL frontend is disabled in this build"));
#endif
        }

        case Opcode::TableScan: {
            TableId tid = 0;
            if (!r.ReadU32(tid)) return fail(Error(ErrorCode::ProtocolError, "Missing table_id"));
            out.response.payload.resize(4, 0);
            auto cnt = store_.ScanTableToWbin(tid, out.response.payload);
            if (!cnt) return fail(cnt.error());
            std::memcpy(out.response.payload.data(), &*cnt, 4);
            ApplyStrictReadWait(out);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::RowGet: {
            TableId tid = 0;
            uint64_t pk = 0;
            if (!r.ReadU32(tid) || !r.ReadU64(pk)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed RowGet payload"));
            }
            const Table* tbl = store_.GetTable(tid);
            if (!tbl) return fail(Error(ErrorCode::TableDoesNotExist, "Table not found"));
            std::vector<uint8_t> row_buf;
            const bool found = store_.GetRowByPkU64Vec(tid, pk, row_buf);
            WbinWriter w(out.response.payload);
            if (!found) {
                w.WriteBool(false);
            } else {
                w.WriteBool(true);
                w.WriteRaw(row_buf);
            }
            ApplyStrictReadWait(out);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::RowInsert: {
            TableId tid = 0;
            std::span<const uint8_t> row_bytes;
            if (!r.ReadU32(tid) || !r.ReadBytesSpan(row_bytes)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed RowInsert payload"));
            }
            if (tid == kSystemModulesTableId) {
                if (!IsSessionAdmin(session_id)) {
                    return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
                }
                auto dec = DecodeSystemModuleWriteRow(row_bytes);
                if (!dec) return fail(dec.error());
                auto prep = PreparePublishOffActor(dec->name, dec->wasm_bytes);
                if (!prep) return fail(prep.error());
                ModulePutOptions popts{};
                popts.create_only = true;
                popts.return_wasm = true;
                lsn_t wait_lsn = 0;
                auto put_res = PutPreparedModule(std::move(*prep), popts, true, &out.pending_pushes, &wait_lsn);
                if (!put_res) return fail(put_res.error());
                if (wait_lsn > 0) out.wait_lsn = wait_lsn;
                else ApplyStrictReadWait(out);
                std::vector<uint8_t> canonical_row;
                EncodeSystemModuleRow(*put_res, canonical_row);
                WbinWriter w(out.response.payload);
                w.WriteBytes(canonical_row);
                out.response.exec_us = ElapsedUs(t0);
                return out;
            }
            std::vector<uint8_t> row_mut(row_bytes.begin(), row_bytes.end());
            store_.BeginTx();
            auto res = store_.InsertRowMut(tid, row_mut);
            if (!res) { store_.RollbackTx(); return fail(res.error()); }
            auto lsn_res = FinishCommit(true, &out.pending_pushes);
            if (!lsn_res) return fail(lsn_res.error());
            out.wait_lsn = *lsn_res;
            WbinWriter w(out.response.payload);
            w.WriteBytes(row_mut);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::RowUpdate: {
            TableId tid = 0;
            IndexId iid = 0;
            std::span<const uint8_t> row_bytes;
            if (!r.ReadU32(tid) || !r.ReadU32(iid) || !r.ReadBytesSpan(row_bytes)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed RowUpdate payload"));
            }
            if (tid == kSystemModulesTableId) {
                if (!IsSessionAdmin(session_id)) {
                    return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
                }
                if (iid != kSystemModulesPkIndexId) {
                    return fail(Error(ErrorCode::NotFound, "Index not found on system table '_whisk_modules'"));
                }
                auto dec = DecodeSystemModuleWriteRow(row_bytes);
                if (!dec) return fail(dec.error());
                if (!module_registry_ || !module_registry_->Find(dec->name)) {
                    ApplyStrictReadWait(out);
                    WbinWriter w(out.response.payload);
                    w.WriteBool(false);
                    out.response.exec_us = ElapsedUs(t0);
                    return out;
                }
                auto prep = PreparePublishOffActor(dec->name, dec->wasm_bytes);
                if (!prep) return fail(prep.error());
                ModulePutOptions popts{};
                popts.update_only = true;
                lsn_t wait_lsn = 0;
                auto put_res = PutPreparedModule(std::move(*prep), popts, true, &out.pending_pushes, &wait_lsn);
                if (!put_res) return fail(put_res.error());
                if (wait_lsn > 0) out.wait_lsn = wait_lsn;
                else ApplyStrictReadWait(out);
                WbinWriter w(out.response.payload);
                w.WriteBool(true);
                out.response.exec_us = ElapsedUs(t0);
                return out;
            }
            store_.BeginTx();
            auto res = store_.UpdateByUniqueIndex(tid, iid, row_bytes);
            if (!res) { store_.RollbackTx(); return fail(res.error()); }
            auto lsn_res = FinishCommit(true, &out.pending_pushes);
            if (!lsn_res) return fail(lsn_res.error());
            if (*lsn_res > 0) {
                out.wait_lsn = *lsn_res;
            } else {
                ApplyStrictReadWait(out);
            }
            WbinWriter w(out.response.payload);
            w.WriteBool(*res);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::RowDelete: {
            TableId tid = 0;
            IndexId iid = 0;
            std::span<const uint8_t> key_bytes;
            if (!r.ReadU32(tid) || !r.ReadU32(iid) || !r.ReadBytesSpan(key_bytes)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed RowDelete payload"));
            }
            if (tid == kSystemModulesTableId) {
                if (!IsSessionAdmin(session_id)) {
                    return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
                }
                if (iid != kSystemModulesPkIndexId) {
                    return fail(Error(ErrorCode::NotFound, "Index not found on system table '_whisk_modules'"));
                }
                auto kr = DecodeWbinKey(ColumnType::String, key_bytes);
                if (!kr) return fail(kr.error());
                lsn_t wait_lsn = 0;
                auto del_res = DeleteModuleInternal(kr->bytes, true, &out.pending_pushes, &wait_lsn);
                if (!del_res) return fail(del_res.error());
                if (wait_lsn > 0) out.wait_lsn = wait_lsn;
                else ApplyStrictReadWait(out);
                WbinWriter w(out.response.payload);
                w.WriteU32(*del_res ? 1U : 0U);
                out.response.exec_us = ElapsedUs(t0);
                return out;
            }
            const Table* tbl = store_.GetTable(tid);
            if (!tbl) return fail(Error(ErrorCode::TableDoesNotExist, "Table not found"));
            const TypedIndex* idx = tbl->GetIndexById(iid);
            if (!idx) return fail(Error(ErrorCode::NotFound, "Index not found"));
            auto kr = DecodeWbinKey(idx->ColType(), key_bytes);
            if (!kr) return fail(kr.error());
            store_.BeginTx();
            auto res = store_.DeleteByIndexPoint(tid, iid, *kr);
            if (!res) { store_.RollbackTx(); return fail(res.error()); }
            auto lsn_res = FinishCommit(true, &out.pending_pushes);
            if (!lsn_res) return fail(lsn_res.error());
            if (*lsn_res > 0) {
                out.wait_lsn = *lsn_res;
            } else {
                ApplyStrictReadWait(out);
            }
            WbinWriter w(out.response.payload);
            w.WriteU32(*res);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::RowsInsertBatch: {
            TableId tid = 0;
            std::span<const uint8_t> batch;
            if (!r.ReadU32(tid) || !r.ReadBytesSpan(batch)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed RowsInsertBatch payload"));
            }
            if (tid == kSystemModulesTableId) {
                if (!IsSessionAdmin(session_id)) {
                    return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
                }
                uint32_t inserted = 0;
                size_t pos = 0;
                lsn_t max_lsn = 0;
                while (pos < batch.size()) {
                    auto dec = DecodeSystemModuleWriteRow(batch.subspan(pos));
                    if (!dec) return fail(dec.error());
                    auto prep = PreparePublishOffActor(dec->name, dec->wasm_bytes);
                    if (!prep) return fail(prep.error());
                    ModulePutOptions popts{};
                    popts.create_only = true;
                    lsn_t wait_lsn = 0;
                    auto put_res = PutPreparedModule(std::move(*prep), popts, true, &out.pending_pushes, &wait_lsn);
                    if (!put_res) return fail(put_res.error());
                    if (wait_lsn > max_lsn) max_lsn = wait_lsn;
                    pos += dec->consumed_bytes;
                    ++inserted;
                }
                if (max_lsn > 0) out.wait_lsn = max_lsn;
                else ApplyStrictReadWait(out);
                WbinWriter w(out.response.payload);
                w.WriteU32(inserted);
                out.response.exec_us = ElapsedUs(t0);
                return out;
            }
            store_.BeginTx();
            auto res = store_.InsertBatch(tid, batch);
            if (!res) { store_.RollbackTx(); return fail(res.error()); }
            auto lsn_res = FinishCommit(true, &out.pending_pushes);
            if (!lsn_res) return fail(lsn_res.error());
            if (*lsn_res > 0) {
                out.wait_lsn = *lsn_res;
            } else {
                ApplyStrictReadWait(out);
            }
            WbinWriter w(out.response.payload);
            w.WriteU32(*res);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::RowsUpdateBatch: {
            TableId tid = 0;
            IndexId iid = 0;
            std::span<const uint8_t> batch;
            if (!r.ReadU32(tid) || !r.ReadU32(iid) || !r.ReadBytesSpan(batch)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed RowsUpdateBatch payload"));
            }
            if (tid == kSystemModulesTableId) {
                if (!IsSessionAdmin(session_id)) {
                    return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
                }
                if (iid != kSystemModulesPkIndexId) {
                    return fail(Error(ErrorCode::NotFound, "Index not found on system table '_whisk_modules'"));
                }
                uint32_t updated = 0;
                size_t pos = 0;
                lsn_t max_lsn = 0;
                while (pos < batch.size()) {
                    auto dec = DecodeSystemModuleWriteRow(batch.subspan(pos));
                    if (!dec) return fail(dec.error());
                    pos += dec->consumed_bytes;
                    if (!module_registry_ || !module_registry_->Find(dec->name)) {
                        continue;
                    }
                    auto prep = PreparePublishOffActor(dec->name, dec->wasm_bytes);
                    if (!prep) return fail(prep.error());
                    ModulePutOptions popts{};
                    popts.update_only = true;
                    lsn_t wait_lsn = 0;
                    auto put_res = PutPreparedModule(std::move(*prep), popts, true, &out.pending_pushes, &wait_lsn);
                    if (!put_res) return fail(put_res.error());
                    if (wait_lsn > max_lsn) max_lsn = wait_lsn;
                    ++updated;
                }
                if (max_lsn > 0) out.wait_lsn = max_lsn;
                else ApplyStrictReadWait(out);
                WbinWriter w(out.response.payload);
                w.WriteU32(updated);
                out.response.exec_us = ElapsedUs(t0);
                return out;
            }
            store_.BeginTx();
            auto res = store_.UpdateBatchByUniqueIndex(tid, iid, batch);
            if (!res) { store_.RollbackTx(); return fail(res.error()); }
            auto lsn_res = FinishCommit(true, &out.pending_pushes);
            if (!lsn_res) return fail(lsn_res.error());
            if (*lsn_res > 0) {
                out.wait_lsn = *lsn_res;
            } else {
                ApplyStrictReadWait(out);
            }
            WbinWriter w(out.response.payload);
            w.WriteU32(*res);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::TableClear: {
            if (!IsSessionAdmin(session_id)) {
                return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
            }
            TableId tid = 0;
            if (!r.ReadU32(tid)) return fail(Error(ErrorCode::ProtocolError, "Missing table_id"));
            store_.BeginTx();
            auto res = store_.ClearTable(tid);
            if (!res) { store_.RollbackTx(); return fail(res.error()); }
            auto lsn_res = FinishCommit(true, &out.pending_pushes);
            if (!lsn_res) return fail(lsn_res.error());
            if (*lsn_res > 0) {
                out.wait_lsn = *lsn_res;
            } else {
                ApplyStrictReadWait(out);
            }
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::WhiskPublish: {
            if (!IsSessionAdmin(session_id)) {
                return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
            }
            std::string_view mname;
            std::span<const uint8_t> wbytes;
            if (!r.ReadStringView(mname) || !r.ReadBytesSpan(wbytes)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed WhiskPublish payload"));
            }
            auto prep = PreparePublishOffActor(mname, wbytes);
            return HandleInstallPreparedModule(session_id, req.req_id, std::move(prep), t0);
        }

        case Opcode::WhiskCall: {
            std::string_view mname, fname;
            std::span<const uint8_t> args;
            if (!r.ReadStringView(mname) || !r.ReadStringView(fname) || !r.ReadBytesSpan(args)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed WhiskCall payload"));
            }
            const int64_t ts_us = run_log_ ? NowEpochUs() : 0;
            if (!module_registry_) {
                if (run_log_) [[unlikely]] {
                    run_log_->Record(ts_us, mname, fname, RunTriggerKind::Call,
                                     ElapsedUsU64(t0), ErrorCode::NotFound, session_id, 0);
                }
                return fail(Error(ErrorCode::NotFound, "Module not found"));
            }
            store_.BeginTx();
            auto call_res = module_registry_->Call(store_, mname, fname, args, out.response.payload, session_id);
            if (!call_res) {
                store_.RollbackTx();
                module_registry_->DiscardPendingTickSchedule(mname);
                if (run_log_) [[unlikely]] {
                    run_log_->Record(ts_us, mname, fname, RunTriggerKind::Call,
                                     ElapsedUsU64(t0), call_res.error().Code(), session_id, 0);
                }
                return fail(call_res.error());
            }
            auto lsn_res = FinishCommit(true, &out.pending_pushes);
            if (!lsn_res) {
                module_registry_->DiscardPendingTickSchedule(mname);
                if (run_log_) [[unlikely]] {
                    run_log_->Record(ts_us, mname, fname, RunTriggerKind::Call,
                                     ElapsedUsU64(t0), lsn_res.error().Code(), session_id, 0);
                }
                return fail(lsn_res.error());
            }
            ApplyPendingTickSchedule(mname);
            if (*lsn_res > 0) {
                out.wait_lsn = *lsn_res;
            } else {
                ApplyStrictReadWait(out);
            }
            out.response.exec_us = ElapsedUs(t0);
            if (run_log_) [[unlikely]] {
                run_log_->Record(ts_us, mname, fname, RunTriggerKind::Call,
                                 out.response.exec_us, ErrorCode::Ok, session_id, *lsn_res);
            }
            return out;
        }

        case Opcode::WhiskList: {
            auto mods = ListModules();
            WbinWriter w(out.response.payload);
            w.WriteU32(static_cast<uint32_t>(mods.size()));
            for (const auto& m : mods) {
                w.WriteString(m.name);
                w.WriteI64(m.version);
                w.WriteString(m.sha256);
                w.WriteI64(m.updated_at_us);
                w.WriteU32(static_cast<uint32_t>(m.exported_funcs.size()));
                for (const auto& fn : m.exported_funcs) w.WriteString(fn);
            }
            ApplyStrictReadWait(out);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::WhiskDelete: {
            if (!IsSessionAdmin(session_id)) {
                return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
            }
            std::string_view mname;
            if (!r.ReadStringView(mname)) return fail(Error(ErrorCode::ProtocolError, "Missing module name"));
            lsn_t wait_lsn = 0;
            auto del_res = DeleteModuleInternal(mname, true, &out.pending_pushes, &wait_lsn);
            if (!del_res) return fail(del_res.error());
            if (!*del_res) {
                return fail(Error(ErrorCode::NotFound, std::format("Whisk module '{}' not found", mname)));
            }
            if (wait_lsn > 0) out.wait_lsn = wait_lsn;
            else ApplyStrictReadWait(out);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::WhiskMeta: {
            std::string_view mname;
            if (!r.ReadStringView(mname)) {
                return fail(Error(ErrorCode::ProtocolError, "Missing module name"));
            }
            auto meta_res = GetModuleFuncMeta(mname);
            if (!meta_res) return fail(meta_res.error());
            WbinWriter w(out.response.payload);
            w.WriteU32(static_cast<uint32_t>(meta_res->size()));
            for (const auto& fm : *meta_res) {
                w.WriteString(fm.name);
                w.WriteU8(static_cast<uint8_t>(fm.args.size()));
                for (const auto& a : fm.args) {
                    w.WriteString(a.name);
                    w.WriteU8(static_cast<uint8_t>(a.type));
                }
                if (fm.return_type.has_value()) {
                    w.WriteU8(1);
                    w.WriteU8(static_cast<uint8_t>(*fm.return_type));
                } else {
                    w.WriteU8(0);
                }
            }
            ApplyStrictReadWait(out);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::WhiskLogs: {
            std::string_view mname;
            uint32_t limit = 0;
            if (!r.ReadStringView(mname)) {
                return fail(Error(ErrorCode::ProtocolError, "Missing module name"));
            }
            if (r.Remaining() >= 4) {
                if (!r.ReadU32(limit)) {
                    return fail(Error(ErrorCode::ProtocolError, "Malformed WhiskLogs limit"));
                }
            }
            auto logs_res = GetModuleLogs(mname, limit);
            if (!logs_res) return fail(logs_res.error());
            WbinWriter w(out.response.payload);
            w.WriteU32(static_cast<uint32_t>(logs_res->size()));
            for (const auto& entry : *logs_res) {
                w.WriteI64(entry.timestamp_ms);
                w.WriteU8(entry.level);
                w.WriteString(entry.message);
            }
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::WhiskRunLogs: {
            std::string_view mname;
            uint32_t limit = 0;
            if (!r.ReadStringView(mname)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed WhiskRunLogs payload"));
            }
            if (r.Remaining() >= 4) {
                if (!r.ReadU32(limit)) {
                    return fail(Error(ErrorCode::ProtocolError, "Malformed WhiskRunLogs limit"));
                }
            }
            auto entries = GetRunLogs(mname, limit);
            const RunLogStats st = GetRunLogStats();
            WbinWriter w(out.response.payload);
            w.WriteU8(st.enabled ? 1 : 0);
            w.WriteU64(st.total_recorded);
            w.WriteU64(st.dropped_count);
            w.WriteU32(static_cast<uint32_t>(entries.size()));
            for (const auto& e : entries) {
                w.WriteI64(e.timestamp_us);
                w.WriteString(e.module_name);
                w.WriteString(e.func_name);
                w.WriteU8(static_cast<uint8_t>(e.trigger));
                w.WriteU64(e.exec_us);
                w.WriteU8(static_cast<uint8_t>(e.outcome));
                w.WriteU16(static_cast<uint16_t>(e.error_code));
                w.WriteU64(e.session_id);
                w.WriteU64(e.committed_lsn);
            }
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::WhiskGet: {
            std::string_view mname;
            if (!r.ReadStringView(mname)) {
                return fail(Error(ErrorCode::ProtocolError, "Missing module name"));
            }
            uint8_t flags = 0x01; // default: include wasm_bytes
            if (r.Remaining() >= 1) {
                if (!r.ReadU8(flags)) {
                    return fail(Error(ErrorCode::ProtocolError, "Malformed WhiskGet flags"));
                }
            }
            const bool include_wasm = (flags & 0x01) != 0;
            auto det_res = GetModuleDetails(mname, include_wasm);
            if (!det_res) return fail(det_res.error());
            EncodeModuleDetails(*det_res, out.response.payload);
            ApplyStrictReadWait(out);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::WhiskPut: {
            if (!IsSessionAdmin(session_id)) {
                return fail(Error(ErrorCode::AccessDenied, "Admin authentication required"));
            }
            std::string_view mname;
            std::span<const uint8_t> wbytes;
            if (!r.ReadStringView(mname) || !r.ReadBytesSpan(wbytes)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed WhiskPut payload"));
            }
            ModulePutOptions popts{};
            if (r.Remaining() >= 1) {
                uint8_t flags = 0;
                if (!r.ReadU8(flags)) {
                    return fail(Error(ErrorCode::ProtocolError, "Malformed WhiskPut flags"));
                }
                popts.create_only = (flags & kPutCreateOnly) != 0;
                popts.update_only = (flags & kPutUpdateOnly) != 0;
                popts.return_wasm = (flags & kPutReturnWasm) != 0;
                if ((flags & kPutCheckVersion) != 0) {
                    int64_t exp_ver = 0;
                    if (!r.ReadI64(exp_ver)) {
                        return fail(Error(ErrorCode::ProtocolError, "Missing expected_version in WhiskPut"));
                    }
                    popts.expected_version = exp_ver;
                }
            }
            auto prep = PreparePublishOffActor(mname, wbytes);
            return HandlePutPreparedModule(session_id, req.req_id, std::move(prep), popts, t0);
        }
        case Opcode::Subscribe: {
            uint8_t flags = 0, by_name = 0;
            if (!r.ReadU8(flags) || !r.ReadU8(by_name)) {
                return fail(Error(ErrorCode::ProtocolError, "Malformed Subscribe payload"));
            }
            TableId tid = kInvalidTableId;
            if (by_name) {
                std::string_view tname;
                if (!r.ReadStringView(tname)) return fail(Error(ErrorCode::ProtocolError, "Missing table name"));
                auto found = store_.FindTableId(tname);
                if (!found) return fail(Error(ErrorCode::TableDoesNotExist, std::format("Table '{}' not found", tname)));
                tid = *found;
            } else {
                if (!r.ReadU32(tid)) return fail(Error(ErrorCode::ProtocolError, "Missing table_id"));
                if (!store_.GetTable(tid)) return fail(Error(ErrorCode::TableDoesNotExist, "Table not found"));
            }

            const lsn_t snap_lsn = store_.CurrentLsn();
            sub_hub_.Subscribe(session_id, tid, session_sink);

            // Queue atomic initial snapshot at exact `snap_lsn` right AFTER the Subscribe reply,
            // strictly before any subsequent delta at LSN + 1!
            if ((flags & 0x01) != 0 && session_sink) {
                std::vector<uint8_t> rows_buf;
                auto cnt = store_.ScanTableToWbin(tid, rows_buf);
                if (cnt) {
                    auto snap_body = SubscriptionHub::BuildSnapshotPushBody(snap_lsn, tid, *cnt, rows_buf);
                    out.post_reply_pushes.push_back(SubscriptionHub::PendingPush{session_sink, std::move(snap_body)});
                }
            }

            WbinWriter w(out.response.payload);
            w.WriteU32(tid);
            w.WriteU64(snap_lsn);
            ApplyStrictReadWait(out);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }

        case Opcode::Unsubscribe: {
            TableId tid = 0;
            if (!r.ReadU32(tid)) return fail(Error(ErrorCode::ProtocolError, "Missing table_id"));
            sub_hub_.Unsubscribe(session_id, tid);
            out.response.exec_us = ElapsedUs(t0);
            return out;
        }
    }

    return fail(Error(ErrorCode::UnknownOpcode, "Unknown opcode"));
}

} // namespace database
