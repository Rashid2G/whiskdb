#ifndef WHISKDB_ENGINE_HPP
#define WHISKDB_ENGINE_HPP

#include "common/types.hpp"
#include "config.hpp"
#include "errors.hpp"
#include "network/protocol.hpp"
#include "storage/durability.hpp"
#include "storage/snapshot_manager.hpp"
#include "storage/wal_manager.hpp"
#include "store/datastore.hpp"
#include "subscription_hub.hpp"
#include "wasm/module_registry.hpp"
#include "wasm/run_log_service.hpp"
#include "wasm/wasm_runtime.hpp"

#ifndef WHISKDB_DISABLE_SQL
#include "sql/sql_frontend.hpp"
#endif

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace database {

struct EngineOptions {
    std::filesystem::path data_dir{"./data"};
    DurabilityMode durability{DurabilityMode::Ephemeral};
    idx_t checkpoint_wal_records{100'000}; // 0 disables auto-checkpoint
    WasmConfig wasm_config{};
    std::string admin_token{};
    bool run_log_enabled{false};
    uint32_t run_log_ring_capacity{4096};
    std::string run_log_file{};
};

struct EngineStats {
    lsn_t current_lsn{0};
    lsn_t durable_lsn{0};
    uint32_t table_count{0};
    uint32_t module_count{0};
    uint32_t active_subscriptions{0};
    DurabilityMode durability{DurabilityMode::Ephemeral};
    uint64_t wal_records_since_checkpoint{0};
    uint64_t allocated_pages{0};
    uint64_t page_bytes{0};
    uint64_t blob_bytes{0};
    uint64_t wasm_memory_bytes{0};
    uint64_t wasm_code_bytes{0};
};

struct HandledResult {
    Response response;
    lsn_t wait_lsn{0}; // non-zero if reply/pushes must wait for durable_lsn >= wait_lsn (Strict mode)
    std::vector<SubscriptionHub::PendingPush> post_reply_pushes; // delivered immediately after reply_body
    std::vector<SubscriptionHub::PendingPush> pending_pushes;    // commit TableDelta fan-out to subscribers
};

/**
 * @brief WhiskDB v2 Core Engine — embeddable C++23 library AND single-writer server actor core.
 *
 * Zero internal locks: designed to run synchronously on the caller's thread when embedded,
 * or on a single dedicated Engine Actor thread when hosted by `Server`.
 *
 * Boot path:
 *  - Ephemeral: < 1 ms (zero disk I/O, lazy WasmRuntime init).
 *  - Durable:   load latest snapshot pages -> replay physical WAL tail -> single bulk index rebuild
 *               -> restore cached .cwasm modules.
 */
class Engine {
public:
    static Result<std::unique_ptr<Engine>> Open(EngineOptions opts = {});
    static Result<std::unique_ptr<Engine>> Open(const Config& cfg);

    ~Engine();

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // -------------------------------------------------------------------------
    // Direct Zero-Overhead Embedded C++ API
    // -------------------------------------------------------------------------
    Datastore& Store() noexcept { return store_; }
    const Datastore& Store() const noexcept { return store_; }
    SubscriptionHub& Subscriptions() noexcept { return sub_hub_; }
    WalManager* Wal() noexcept { return wal_.get(); }
    DurabilityMode Durability() const noexcept { return opts_.durability; }

    /// Thread-safe lazy initialization of WasmRuntime (safe to call off the Engine Actor thread).
    Result<WasmRuntime*> EnsureWasmRuntime();

    /// Lazily initializes WasmRuntime + ModuleRegistry on first WASM use (0 ms boot cost otherwise).
    Result<ModuleRegistry*> EnsureWasm();

    Result<TableId> CreateTable(std::string name,
                                std::vector<ColumnDef> columns,
                                std::vector<IndexDef> extra_indexes = {});
    Result<void> DropTable(TableId table_id);
    Result<IndexId> CreateIndex(TableId table_id, std::string name, ColId col_id, IndexKind kind);
    Result<void> DropIndex(TableId table_id, IndexId index_id);

    Result<void> AlterTableAddColumn(TableId table_id, ColumnDef col, Value default_val = std::monostate{});
    Result<void> AlterTableDropColumn(TableId table_id, ColId col_id);
    Result<void> AlterTableRenameTable(TableId table_id, std::string new_name);
    Result<void> AlterTableRenameColumn(TableId table_id, ColId col_id, std::string new_name);

#ifndef WHISKDB_DISABLE_SQL
    Result<SqlResult> ExecuteSql(std::string_view sql);
#endif

    Result<RowPointer> InsertRow(TableId table_id, std::span<const uint8_t> wbin);
    Result<uint32_t> InsertBatch(TableId table_id, std::span<const uint8_t> packed_wbin);
    Result<bool> UpdateByUniqueIndex(TableId table_id, IndexId index_id, std::span<const uint8_t> wbin);
    Result<uint32_t> UpdateBatchByUniqueIndex(TableId table_id, IndexId index_id,
                                              std::span<const uint8_t> packed_wbin);
    Result<uint32_t> DeleteByIndexPoint(TableId table_id, IndexId index_id, const KeyView& key);
    Result<void> ClearTable(TableId table_id);

    /// Thread-safe off-actor compilation step (SHA-256 + Cranelift JIT / .cwasm load).
    /// Never touches Datastore or ModuleRegistry.
    Result<PreparedModule> PreparePublishOffActor(std::string_view name, std::span<const uint8_t> wasm_bytes);

    /// Actor-thread installation of a PreparedModule (instantiates, runs __init__/__update__, commits, appends WAL).
    Result<ModuleInfo> InstallPreparedModule(PreparedModule prepared,
                                             bool defer_strict_push = false,
                                             std::vector<SubscriptionHub::PendingPush>* deferred_pushes = nullptr,
                                             lsn_t* out_wait_lsn = nullptr,
                                             SessionId session_id = 0);

    /// Actor-thread direct write/upsert of a PreparedModule with optional preconditions (`WhiskPut` / `_whisk_modules`).
    Result<ModuleDetails> PutPreparedModule(PreparedModule prepared,
                                            const ModulePutOptions& opts = {},
                                            bool defer_strict_push = false,
                                            std::vector<SubscriptionHub::PendingPush>* deferred_pushes = nullptr,
                                            lsn_t* out_wait_lsn = nullptr,
                                            SessionId session_id = 0);

    Result<ModuleInfo> PublishModule(std::string_view name, std::span<const uint8_t> wasm_bytes);
    Result<ModuleDetails> PutModule(std::string_view name,
                                    std::span<const uint8_t> wasm_bytes,
                                    ModulePutOptions opts = {});
    Result<ModuleDetails> GetModuleDetails(std::string_view name, bool include_wasm = true) const;
    Result<std::vector<uint8_t>> CallWhisk(std::string_view module_name,
                                           std::string_view func_name,
                                           std::span<const uint8_t> args = {},
                                           SessionId session_id = 0);
    Result<std::vector<uint8_t>> CallWhiskTest(std::string_view module_name,
                                               std::string_view test_func_name);
    std::vector<std::string> ListModuleTestFuncs(std::string_view module_name) const;
    Result<std::vector<FuncMeta>> GetModuleFuncMeta(std::string_view module_name) const;
    Result<std::vector<ModuleLogEntry>> GetModuleLogs(std::string_view module_name, uint32_t limit = 0) const;
    bool RunLogEnabled() const noexcept { return run_log_ != nullptr; }
    std::vector<RunLogEntry> GetRunLogs(std::string_view module_name = {}, uint32_t limit = 0);
    RunLogStats GetRunLogStats() const noexcept;
    uint64_t RunLogDroppedCount() const noexcept;
    void FlushRunLogs();
    Result<void> DeleteModule(std::string_view name);
    std::vector<ModuleInfo> ListModules() const;

    bool HasAdminToken() const noexcept { return !opts_.admin_token.empty(); }
    bool IsSessionAdmin(SessionId session_id) const noexcept;

    using TickScheduleCallback = std::function<void(std::string module_name, uint64_t interval_ms)>;
    void SetTickScheduleCallback(TickScheduleCallback cb);
    std::vector<std::pair<std::string, uint64_t>> ListTickSchedules() const;
    uint64_t ModuleTickIntervalMs(std::string_view module_name) const;
    Result<void> RunScheduledTick(std::string_view module_name, uint64_t dt_ms = 0);

    /// Takes an incremental page snapshot and prunes older WAL segments.
    Result<lsn_t> Checkpoint();

    EngineStats Stats() const noexcept;

    // -------------------------------------------------------------------------
    // Wire Protocol v2 Request Dispatcher (called on Engine Actor thread)
    // -------------------------------------------------------------------------
    HandledResult HandleRequest(SessionId session_id, const Request& req, const PushSink& session_sink);

    /// Completes an off-actor WhiskPublish compilation on the Engine Actor thread and encodes the wire reply.
    HandledResult HandleInstallPreparedModule(SessionId session_id,
                                              uint32_t req_id,
                                              Result<PreparedModule> prepared_res,
                                              std::chrono::steady_clock::time_point started_at);

    /// Completes an off-actor WhiskPut compilation on the Engine Actor thread and encodes the wire reply.
    HandledResult HandlePutPreparedModule(SessionId session_id,
                                          uint32_t req_id,
                                          Result<PreparedModule> prepared_res,
                                          ModulePutOptions opts,
                                          std::chrono::steady_clock::time_point started_at);

    HandledResult HandleSessionOpened(SessionId session_id);
    HandledResult HandleSessionClosed(SessionId session_id);
    HandledResult HandleScheduledTick(std::string_view module_name, uint64_t dt_ms);

    void OnSessionOpened(SessionId session_id);
    void OnSessionClosed(SessionId session_id);

private:
    explicit Engine(EngineOptions opts);
    Result<void> Recover();
    void NotifyTickSchedule(std::string module_name, uint64_t interval_ms);
    void ApplyPendingTickSchedule(std::string_view module_name);
    void FlushEmbeddedLifecycleResult(HandledResult& res);

    /// Commits active transaction, appends to WAL (if durable), broadcasts or queues pushes, and auto-checkpoints.
    Result<lsn_t> FinishCommit(bool defer_strict_push,
                               std::vector<SubscriptionHub::PendingPush>* deferred_pushes);

    /// Commits active transaction for embedded C++ calls (waits for WAL durability before delivering Strict pushes).
    Result<lsn_t> CommitEmbeddedTx();

    /// Sets `out.wait_lsn = store_.CurrentLsn()` in Strict mode when unflushed writes are still in flight.
    void ApplyStrictReadWait(HandledResult& out) const noexcept;

    std::vector<PersistedModuleRecord> CollectPersistedModules() const;
    bool NeedDiffForAnyTable() const noexcept;

    /// Synchronizes `_whisk_modules` system table row and emits/collects `TableDelta` push.
    void SyncSystemModuleRow(const PersistentModule& mod,
                             lsn_t lsn,
                             bool defer_strict_push,
                             std::vector<SubscriptionHub::PendingPush>* deferred_pushes);
    void RemoveSystemModuleRow(std::string_view name,
                               lsn_t lsn,
                               bool defer_strict_push,
                               std::vector<SubscriptionHub::PendingPush>* deferred_pushes);
    Result<bool> DeleteModuleInternal(std::string_view name,
                                      bool defer_strict_push,
                                      std::vector<SubscriptionHub::PendingPush>* deferred_pushes,
                                      lsn_t* out_wait_lsn);

    EngineOptions opts_;
    Datastore store_;
    SubscriptionHub sub_hub_;
    std::unique_ptr<WalManager> wal_;
    std::unique_ptr<SnapshotManager> snapshots_;

    // Lazy WASM runtime (0 ms boot cost if unused; wasm_init_mu_ guards thread-safe off-actor init)
    std::mutex wasm_init_mu_;
    std::unique_ptr<WasmRuntime> wasm_runtime_;
    std::unique_ptr<ModuleRegistry> module_registry_;
    std::vector<PersistedModuleRecord> deferred_restored_modules_;

    // Opt-in module/function run log service (nullptr when disabled -> zero thread / zero alloc)
    std::unique_ptr<RunLogService> run_log_;

    std::unordered_set<SessionId> admin_sessions_;
    mutable std::mutex tick_cb_mu_;
    TickScheduleCallback tick_cb_;
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_ENGINE_HPP
