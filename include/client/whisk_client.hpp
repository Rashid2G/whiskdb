#ifndef WHISKDB_CLIENT_WHISK_CLIENT_HPP
#define WHISKDB_CLIENT_WHISK_CLIENT_HPP

#include "engine.hpp"
#include "errors.hpp"
#include "network/protocol.hpp"
#include "network/tcp_client.hpp"
#include "store/schema.hpp"
#include "store/types.hpp"
#include "wasm/module_registry.hpp"

#ifndef WHISKDB_DISABLE_SQL
#include "sql/sql_frontend.hpp"
#endif

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace database {

struct ScanResult {
    uint32_t row_count{0};
    std::vector<uint8_t> packed_wbin;
};

struct SubscribeResult {
    TableId table_id{kInvalidTableId};
    lsn_t snapshot_lsn{0};
};

struct RunLogsReply {
    bool enabled{false};
    uint64_t total_recorded{0};
    uint64_t dropped_count{0};
    std::vector<RunLogEntry> entries;
};

/**
 * @brief High-level WhiskDB v2 binary TCP client.
 */
class WhiskClient {
public:
    WhiskClient() = default;
    ~WhiskClient() = default;

    Result<void> Connect(const std::string& host, uint16_t port);
    void Close();
    bool IsConnected() const;
    void SetTimeout(std::chrono::milliseconds timeout);
    uint32_t LastExecUs() const noexcept { return last_exec_us_; }

    Result<void> Ping();
    Result<void> Authenticate(std::string_view token);
    Result<EngineStats> Stats();
    Result<std::vector<TableSchema>> ListSchema(bool include_system = false);
    Result<TableSchema> CreateTable(std::string_view name,
                                    const std::vector<ColumnDef>& cols,
                                    const std::vector<IndexDef>& extra_indexes = {});
    Result<void> DropTable(TableId tid);
    Result<IndexId> CreateIndex(TableId tid, std::string_view name, ColId col_id, IndexKind kind);
    Result<void> DropIndex(TableId tid, IndexId iid);
    Result<TableSchema> AlterTableAddColumn(TableId tid, const ColumnDef& col,
                                            const Value& default_val = std::monostate{});
    Result<TableSchema> AlterTableDropColumn(TableId tid, ColId col_id);
    Result<TableSchema> AlterTableRenameTable(TableId tid, std::string_view new_name);
    Result<TableSchema> AlterTableRenameColumn(TableId tid, ColId col_id, std::string_view new_name);
    Result<lsn_t> Snapshot();

#ifndef WHISKDB_DISABLE_SQL
    Result<SqlResult> ExecuteSql(std::string_view sql);
#endif

    Result<ScanResult> TableScan(TableId tid);
    Result<std::optional<std::vector<uint8_t>>> RowGet(TableId tid, uint64_t pk);
    Result<std::vector<uint8_t>> RowInsert(TableId tid, std::span<const uint8_t> wbin);
    Result<bool> RowUpdate(TableId tid, IndexId iid, std::span<const uint8_t> wbin);
    Result<uint32_t> RowDelete(TableId tid, IndexId iid, std::span<const uint8_t> key_wbin);
    Result<uint32_t> RowsInsertBatch(TableId tid, std::span<const uint8_t> packed_wbin);
    Result<uint32_t> RowsUpdateBatch(TableId tid, IndexId iid, std::span<const uint8_t> packed_wbin);
    Result<void> TableClear(TableId tid);

    Result<ModuleInfo> PublishModule(std::string_view name, std::span<const uint8_t> wasm_bytes);
    Result<ModuleDetails> GetModule(std::string_view name, bool include_wasm = true);
    Result<ModuleDetails> PutModule(std::string_view name,
                                    std::span<const uint8_t> wasm_bytes,
                                    ModulePutOptions opts = {});
    Result<std::vector<uint8_t>> CallWhisk(std::string_view module_name,
                                           std::string_view func_name,
                                           std::span<const uint8_t> args = {});
    Result<std::vector<ModuleInfo>> ListModules();
    Result<void> DeleteModule(std::string_view name);
    Result<std::vector<FuncMeta>> GetModuleMeta(std::string_view module_name);
    Result<std::vector<ModuleLogEntry>> GetModuleLogs(std::string_view module_name, uint32_t limit = 0);
    Result<RunLogsReply> GetRunLogs(std::string_view module_name = {}, uint32_t limit = 0);

    Result<SubscribeResult> Subscribe(TableId tid, bool send_initial_snapshot = true);
    Result<SubscribeResult> SubscribeByName(std::string_view table_name, bool send_initial_snapshot = true);
    Result<void> Unsubscribe(TableId tid);
    Result<PushFrame> ReadPush();

private:
    Result<Response> SendChecked(Opcode op, std::vector<uint8_t> payload = {});
    TcpClient tcp_;
    uint32_t last_exec_us_{0};
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_CLIENT_WHISK_CLIENT_HPP
