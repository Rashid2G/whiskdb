#ifndef WHISKDB_STORE_DATASTORE_HPP
#define WHISKDB_STORE_DATASTORE_HPP

#include "errors.hpp"
#include "store/blob_store.hpp"
#include "store/page.hpp"
#include "store/schema.hpp"
#include "store/table.hpp"
#include "store/types.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace database {

/// DDL operations captured in TxDiff for physical WAL replay.
enum class DdlKind : uint8_t {
    CreateTable           = 1,
    DropTable             = 2,
    CreateIndex           = 3,
    DropIndex             = 4,
    AlterTableAddCol      = 5,
    AlterTableDropCol     = 6,
    AlterTableRenameTable = 7,
    AlterTableRenameCol   = 8,
};

struct DdlOp {
    DdlKind kind{DdlKind::CreateTable};
    TableId table_id{kInvalidTableId};
    std::optional<TableSchema> schema;  // for CreateTable
    std::optional<IndexDef> index_def;  // for CreateIndex
    IndexId index_id{kInvalidIndexId};  // for DropIndex
    std::optional<ColumnDef> col_def;   // for AlterTableAddCol
    Value default_val{};                // for AlterTableAddCol
    ColId col_id{kInvalidColId};        // for AlterTableDropCol, AlterTableRenameCol
    std::string new_name;               // for AlterTableRenameTable, AlterTableRenameCol
};

/// Net per-table physical row delta produced by a committed transaction.
struct TableDelta {
    TableId table_id{kInvalidTableId};
    bool truncated{false};
    uint32_t inserted_count{0};
    uint32_t deleted_count{0};
    // Concatenated packed WBIN rows (exact byte format used by WAL and wire push)
    std::vector<uint8_t> inserted_rows;
    std::vector<uint8_t> deleted_rows;
};

/// Immutable commit output shared by Physical WAL and SubscriptionHub.
struct TxDiff {
    lsn_t lsn{0};
    std::vector<TableDelta> tables;
    std::vector<DdlOp> ddl_ops;

    bool IsEmpty() const noexcept { return tables.empty() && ddl_ops.empty(); }

    void Encode(std::vector<uint8_t>& out) const;
    static Result<TxDiff> Decode(std::span<const uint8_t> bytes);
};

/// Bitset overlay marking committed rows deleted during an uncommitted transaction.
struct DeleteTable {
    std::vector<std::vector<uint64_t>> page_bits;
    std::vector<uint8_t> page_touched;
    std::vector<PageIndex> touched_pages;
    uint32_t deleted_count{0};

    bool IsDeleted(PageIndex pi, PageOffset off, uint16_t stride) const noexcept {
        if (pi >= page_touched.size() || !page_touched[pi]) return false;
        const size_t slot = off / stride;
        const size_t w = slot >> 6;
        if (w >= page_bits[pi].size()) return false;
        return (page_bits[pi][w] & (uint64_t{1} << (slot & 63))) != 0;
    }

    bool MarkDeleted(PageIndex pi, PageOffset off, uint16_t stride) {
        if (pi >= page_bits.size()) {
            page_bits.resize(pi + 1);
            page_touched.resize(pi + 1, 0);
        }
        const size_t slot = off / stride;
        const size_t w = slot >> 6;
        if (page_bits[pi].empty()) {
            const size_t max_slots = Page::kDataSize / stride;
            page_bits[pi].assign((max_slots + 63) / 64, 0ULL);
        }
        if (!page_touched[pi]) {
            page_touched[pi] = 1;
            touched_pages.push_back(pi);
        }
        const uint64_t mask = uint64_t{1} << (slot & 63);
        if ((page_bits[pi][w] & mask) != 0) return false;
        page_bits[pi][w] |= mask;
        ++deleted_count;
        return true;
    }

    void Clear() noexcept {
        for (PageIndex pi : touched_pages) {
            std::fill(page_bits[pi].begin(), page_bits[pi].end(), 0ULL);
            page_touched[pi] = 0;
        }
        touched_pages.clear();
        deleted_count = 0;
    }
};

/**
 * @brief Single-writer in-memory relational datastore (modeled on SpacetimeDB Locking/CommittedState).
 *
 * Designed to run on a dedicated Engine Actor thread with zero internal locking overhead.
 * Supports atomic transactions (BeginTx / CommitTx / RollbackTx), zero-copy PK lookups,
 * batched scans, bulk updates, physical TxDiff generation, and fast recovery replay.
 */
class Datastore {
public:
    Datastore();
    ~Datastore();

    Datastore(const Datastore&) = delete;
    Datastore& operator=(const Datastore&) = delete;

    // -------------------------------------------------------------------------
    // Schema / Catalog Management
    // -------------------------------------------------------------------------
    Result<TableId> CreateTable(std::string name,
                                std::vector<ColumnDef> columns,
                                std::vector<IndexDef> extra_indexes = {},
                                std::optional<TableId> explicit_id = std::nullopt);

    Result<void> DropTable(TableId table_id);
    Result<IndexId> CreateIndex(TableId table_id, std::string name, ColId col_id, IndexKind kind);
    Result<void> DropIndex(TableId table_id, IndexId index_id);

    Result<void> AlterTableAddColumn(TableId table_id, ColumnDef col, Value default_val = std::monostate{});
    Result<void> AlterTableDropColumn(TableId table_id, ColId col_id);
    Result<void> AlterTableRenameTable(TableId table_id, std::string new_name);
    Result<void> AlterTableRenameColumn(TableId table_id, ColId col_id, std::string new_name);

    uint32_t SchemaEpoch() const noexcept { return schema_epoch_; }

    std::optional<TableId> FindTableId(std::string_view name) const noexcept;
    std::optional<IndexId> FindIndexId(TableId table_id, std::string_view name) const noexcept;

    const Table* GetTable(TableId id) const noexcept {
        if (id < tables_.size()) return tables_[id].get();
        if (id == kSystemModulesTableId) return system_modules_table_.get();
        return nullptr;
    }
    Table* GetTable(TableId id) noexcept {
        if (id < tables_.size()) return tables_[id].get();
        if (id == kSystemModulesTableId) return system_modules_table_.get();
        return nullptr;
    }

    std::vector<const TableSchema*> ListSchemas(bool include_system = false) const;
    std::vector<const TableSchema*> ListSystemSchemas() const;
    size_t TableCount() const noexcept { return live_table_count_; }
    lsn_t CurrentLsn() const noexcept { return current_lsn_; }
    void SetCurrentLsn(lsn_t lsn) noexcept { current_lsn_ = lsn; }

    // -------------------------------------------------------------------------
    // Transaction Lifecycle (Single-Writer, Zero-Alloc Fast Path)
    // -------------------------------------------------------------------------
    void BeginTx();

    /// Commits active transaction. If `emit_diff == false` (e.g. ephemeral mode with no
    /// subscribers on modified tables), skips copying WBIN bytes into TxDiff for max speed.
    /// `need_table_diff` optional predicate lets commit emit diffs ONLY for subscribed tables.
    Result<TxDiff> CommitTx(bool emit_all_diffs = true,
                            const std::function<bool(TableId)>& need_table_diff = nullptr);

    void RollbackTx() noexcept;
    bool InTransaction() const noexcept { return in_tx_; }
    bool HasUncommittedOverlayWrites(TableId table_id) const noexcept;

    // -------------------------------------------------------------------------
    // Direct Zero-SQL Data Operations (work inside active tx or auto-commit)
    // -------------------------------------------------------------------------
    /// Inserts one WBIN row; if table has auto_inc col and value is 0, fills it and writes back into `wbin_mut`.
    Result<RowPointer> InsertRowMut(TableId table_id, std::span<uint8_t> wbin_mut);
    Result<RowPointer> InsertRow(TableId table_id, std::span<const uint8_t> wbin);

    /// Bulk-inserts concatenated packed WBIN rows in one call. Returns rows inserted.
    Result<uint32_t> InsertBatch(TableId table_id, std::span<const uint8_t> packed_wbin);

    /// Updates a row matching the unique key in `index_id` (derived directly from `wbin_row`).
    Result<bool> UpdateByUniqueIndex(TableId table_id, IndexId index_id, std::span<const uint8_t> wbin_row);

    /// Bulk-updates concatenated packed WBIN rows by unique `index_id` (hot path for 60Hz ticks).
    Result<uint32_t> UpdateBatchByUniqueIndex(TableId table_id, IndexId index_id,
                                              std::span<const uint8_t> packed_wbin);

    /// Deletes all rows matching `key` on `index_id`. Returns deleted count.
    Result<uint32_t> DeleteByIndexPoint(TableId table_id, IndexId index_id, const KeyView& key);

    /// Deletes all rows in `[lo, hi]` on `index_id`. Returns deleted count.
    Result<uint32_t> DeleteByIndexRange(TableId table_id, IndexId index_id,
                                        const KeyView* lo, bool lo_inc,
                                        const KeyView* hi, bool hi_inc);

    /// Truncates a table.
    Result<void> ClearTable(TableId table_id);

    /// Ultra-fast single-row PK lookup directly into `dst` (returns bytes written, 0 = not found).
    /// Bypasses iterator allocation completely.
    size_t GetRowByPkU64(TableId table_id, uint64_t pk, uint8_t* dst, size_t cap) const noexcept;

    /// Unbounded single-row PK lookup; assigns full WBIN row bytes into `out` (>4 KiB safe).
    /// Returns true if found, false otherwise (leaving `out` empty).
    bool GetRowByPkU64Vec(TableId table_id, uint64_t pk, std::vector<uint8_t>& out) const;

    /// Point lookup by arbitrary index, invoking `fn(RowPointer, bool is_tx_row) -> bool`.
    Result<void> ScanIndexPoint(TableId table_id, IndexId index_id, const KeyView& key,
                                const std::function<bool(const Table&, RowPointer)>& fn) const;

    /// Range scan by ordered index (`UniqueDirect`, `BTree`, `UniqueBTree`).
    Result<void> ScanIndexRange(TableId table_id, IndexId index_id,
                                const KeyView* lo, bool lo_inc,
                                const KeyView* hi, bool hi_inc,
                                const std::function<bool(const Table&, RowPointer)>& fn) const;

    /// Full table scan (respects active tx overlay: skips deleted committed rows, yields tx-inserted rows).
    Result<void> ScanTable(TableId table_id,
                           const std::function<bool(const Table&, RowPointer)>& fn) const;

    /// Fast bulk scan appending all visible rows of `table_id` as packed WBIN into `out`.
    Result<uint32_t> ScanTableToWbin(TableId table_id, std::vector<uint8_t>& out) const;

    /// Zero-copy bulk scan directly into `dst` (for WASM linear memory!). Returns bytes written, or
    /// -1 if `dst_cap` is insufficient (caller falls back to chunked iterator).
    int64_t ScanTableDirectInto(TableId table_id, uint8_t* dst, size_t dst_cap) const noexcept;

    /// Returns effective visible row count (including uncommitted tx changes if inside tx).
    uint64_t TableRowCount(TableId table_id) const noexcept;

    // -------------------------------------------------------------------------
    // Recovery & Snapshot Support
    // -------------------------------------------------------------------------
    /// Applies a decoded physical TxDiff directly to CommittedState (for WAL replay).
    /// If `update_indexes == false`, skips index updates so caller can run RebuildAllIndexes() once at end!
    Result<void> ReplayTxDiff(const TxDiff& diff, bool update_indexes = false);

    /// Bulk-rebuilds all indexes across all tables (called once after snapshot + WAL replay).
    Result<void> RebuildAllIndexes();

    /// Resets entire datastore to empty state.
    void ResetAll();

    const BlobStore& Blobs() const noexcept { return blobs_; }
    const BlobStore& TxBlobs() const noexcept { return tx_blobs_; }
    const BlobStore& SystemBlobs() const noexcept { return sys_blobs_; }
    const BlobStore& BlobsForTable(const Table& t) const noexcept {
        if (IsSystemTableId(t.Id())) return sys_blobs_;
        return (t.StateTag() == SquashedOffset::TxState) ? tx_blobs_ : blobs_;
    }
    BlobStore& MutableBlobs() noexcept { return blobs_; }

    // -------------------------------------------------------------------------
    // Engine-Managed System Table (`_whisk_modules`) Synchronization
    // -------------------------------------------------------------------------
    const Table* SystemModulesTable() const noexcept { return system_modules_table_.get(); }
    Result<void> UpsertSystemModuleRow(std::span<const uint8_t> row_wbin,
                                       std::vector<uint8_t>* out_old_row_wbin = nullptr);
    Result<std::optional<std::vector<uint8_t>>> DeleteSystemModuleRow(std::string_view module_name);
    std::optional<std::vector<uint8_t>> GetSystemModuleRow(std::string_view module_name) const;
    void ClearSystemModuleRows();
    PagePool& Pool() noexcept { return page_pool_; }
    const PagePool& Pool() const noexcept { return page_pool_; }
    uint64_t AllocatedPageCount() const noexcept;
    const std::vector<std::unique_ptr<Table>>& RawTables() const noexcept { return tables_; }

    /// Installs a restored table schema + pages during snapshot load.
    Result<Table*> RestoreTableSchema(TableSchema schema);

private:
    struct InPlacePair {
        RowPointer committed_ptr;
        RowPointer tx_ptr;
    };

    struct TxTableOverlay {
        TableId table_id{kInvalidTableId};
        bool active{false};
        bool truncated{false};
        bool pure_inplace_updates{true};
        DeleteTable deletes;
        std::unique_ptr<Table> inserts; // pooled & reused across transactions!
        std::vector<InPlacePair> inplace_pairs; // fixed-size same-index-key updates -> O(1) memcpy on commit!
    };

    struct DdlUndoEntry {
        DdlKind kind{DdlKind::CreateTable};
        TableId table_id{kInvalidTableId};
        std::unique_ptr<Table> old_table;
        IndexId index_id{kInvalidIndexId};
        std::optional<IndexDef> old_index;
        ColId col_id{kInvalidColId};
        std::string old_name;
    };

    void BumpSchemaEpoch() noexcept {
        if (++schema_epoch_ == 0) schema_epoch_ = 1;
    }

    Result<void> AlterTableAddColumnImpl(TableId table_id, ColumnDef col, Value default_val,
                                         bool update_indexes, bool record_tx);
    Result<void> AlterTableDropColumnImpl(TableId table_id, ColId col_id,
                                          bool update_indexes, bool record_tx);
    Result<void> AlterTableRenameTableImpl(TableId table_id, std::string new_name, bool record_tx);
    Result<void> AlterTableRenameColumnImpl(TableId table_id, ColId col_id, std::string new_name, bool record_tx);

    TxTableOverlay& GetOrCreateOverlay(TableId table_id);
    const TxTableOverlay* FindOverlay(TableId table_id) const noexcept;
    bool IsCommittedRowDeleted(TableId table_id, RowPointer ptr, uint16_t stride) const noexcept;

    void InitSystemTables();

    PagePool page_pool_;
    BlobStore blobs_;
    PagePool sys_page_pool_;
    BlobStore sys_blobs_;
    std::unique_ptr<Table> system_modules_table_;

    std::vector<std::unique_ptr<Table>> tables_;
    FlatHashMap<std::string, TableId> name_to_table_;
    size_t live_table_count_{0};
    TableId next_table_id_{0};
    IndexId next_index_id_{1};
    uint32_t schema_epoch_{1};
    lsn_t current_lsn_{0};

    // Active transaction overlay pool (indexed by TableId -> 0 heap allocs per tx!)
    bool in_tx_{false};
    BlobStore tx_blobs_;
    std::vector<TxTableOverlay> overlay_pool_;
    std::vector<TableId> active_overlay_ids_;
    std::vector<DdlOp> tx_ddl_ops_;
    std::vector<DdlUndoEntry> tx_ddl_undo_;
    std::vector<uint8_t> commit_row_buf_;
    mutable std::string key_scratch_;
};

} // namespace database

#endif // WHISKDB_STORE_DATASTORE_HPP
