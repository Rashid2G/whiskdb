#ifndef WHISKDB_STORE_TABLE_HPP
#define WHISKDB_STORE_TABLE_HPP

#include "errors.hpp"
#include "store/blob_store.hpp"
#include "store/index.hpp"
#include "store/page.hpp"
#include "store/schema.hpp"
#include "store/types.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace database {

/**
 * @brief In-memory paged relational table owning 64 KiB Pages + TypedIndexes.
 *
 * Uses a fast non-full page list (avoiding O(N) page scans on insert) and
 * returns freed pages to the shared PagePool.
 */
class Table {
public:
    Table(TableSchema schema, SquashedOffset state_tag, PagePool* pool, bool unique_indexes_only = false);
    ~Table();

    Table(const Table&) = delete;
    Table& operator=(const Table&) = delete;
    Table(Table&&) noexcept = default;
    Table& operator=(Table&&) noexcept = default;

    const TableSchema& Schema() const noexcept { return schema_; }
    TableSchema& MutableSchema() noexcept { return schema_; }
    TableId Id() const noexcept { return schema_.id; }
    const std::string& Name() const noexcept { return schema_.name; }
    uint64_t RowCount() const noexcept { return row_count_; }
    uint64_t NextAutoInc() const noexcept { return next_auto_inc_; }
    void SetNextAutoInc(uint64_t v) noexcept { next_auto_inc_ = v; }
    SquashedOffset StateTag() const noexcept { return state_tag_; }

    /// Allocates and populates a new row from validated WBIN bytes; updates all indexes.
    Result<RowPointer> InsertWbin(std::span<const uint8_t> wbin, BlobStore& blobs,
                                  bool update_indexes = true, bool skip_unique_precheck = false);

    /// Inserts without checking/updating indexes (used during snapshot/WAL recovery before bulk rebuild).
    Result<RowPointer> InsertWbinRaw(std::span<const uint8_t> wbin, BlobStore& blobs);

    /// Overwrites a fixed-size row slot in place (for ultra-fast same-key updates when no indexed column changed).
    bool TryUpdateFixedInPlace(RowPointer ptr, std::span<const uint8_t> wbin, BlobStore& blobs) noexcept;

    /// Deletes a row by physical pointer; updates all indexes and recycles empty pages.
    void DeleteByPtr(RowPointer ptr, BlobStore& blobs, bool update_indexes = true);

    /// Clears all rows, returns pages to pool, and resets all indexes.
    void Clear(BlobStore& blobs);

    /// Fast index lookups.
    const TypedIndex* GetIndexById(IndexId id) const noexcept;
    TypedIndex* GetIndexById(IndexId id) noexcept;
    const TypedIndex* PrimaryKeyIndex() const noexcept { return pk_index_; }
    size_t IndexCount() const noexcept { return indexes_.size(); }
    const std::vector<TypedIndex>& Indexes() const noexcept { return indexes_; }

    /// Adds a new index dynamically and populates it from existing rows.
    Result<IndexId> AddIndex(IndexDef def, const BlobStore& blobs);

    /// Drops a non-primary-key index by ID and returns its removed IndexDef.
    Result<IndexDef> DropIndex(IndexId index_id);

    /// Rebuilds all indexes from scratch in bulk (used after snapshot + WAL replay).
    Result<void> RebuildAllIndexes(const BlobStore& blobs);

    /// Lazy PK-only maintenance helpers for O(M) WAL replay when secondary index updates are deferred.
    bool IsReplayPkSynced() const noexcept { return replay_pk_synced_; }
    void SetReplayPkSynced(bool v) noexcept { replay_pk_synced_ = v; }
    Result<void> RebuildPrimaryKeyIndex(const BlobStore& blobs);
    Result<RowPointer> InsertWbinPkOnly(std::span<const uint8_t> wbin, BlobStore& blobs);
    void DeleteByPtrPkOnly(RowPointer ptr, BlobStore& blobs);

    /// Reads a row's WBIN bytes into `out` (appends) or directly into `dst`.
    void ReadRowWbinAppend(RowPointer ptr, const BlobStore& blobs, std::vector<uint8_t>& out) const;
    size_t ReadRowWbinInto(RowPointer ptr, const BlobStore& blobs, uint8_t* dst, size_t cap) const noexcept;
    size_t RowWbinByteSize(RowPointer ptr, const BlobStore& blobs) const noexcept;

    /// Fast bulk-copy of all present rows as packed WBIN into `out` (hoists StaticLayout & page loop).
    uint32_t ScanAllToWbin(const BlobStore& blobs, std::vector<uint8_t>& out) const;

    /// Clears rows while retaining allocated index/page capacity (zero-alloc reuse for tx overlays).
    void ClearRetainCapacity(BlobStore& blobs);

    /// Ensures non-unique indexes are populated (for tx overlay tables constructed with unique_indexes_only=true).
    void EnsureAllIndexesBuilt(const BlobStore& blobs);
    const std::vector<std::unique_ptr<Page>>& Pages() const noexcept { return pages_; }
    std::vector<std::unique_ptr<Page>>& MutablePages() noexcept { return pages_; }

    /// Restores a deserialized page directly at `page_idx` (used during snapshot recovery).
    void InstallRestoredPage(PageIndex page_idx, std::unique_ptr<Page> page);

    const Page* GetPage(PageIndex idx) const noexcept {
        return (idx < pages_.size()) ? pages_[idx].get() : nullptr;
    }

    /// Iterates every present RowPointer in the table.
    template <typename Fn>
    void ForEachRow(Fn&& fn) const {
        for (PageIndex pi = 0; pi < static_cast<PageIndex>(pages_.size()); ++pi) {
            const Page* p = pages_[pi].get();
            if (!p || p->IsEmpty()) continue;
            p->ForEachSlot([&](PageOffset off) {
                fn(RowPointer::Make(state_tag_, pi, off));
            });
        }
    }

private:
    PageIndex AcquirePageForRow(uint16_t needed_granules);
    void RefreshPrimaryKeyPtr() noexcept;
    uint16_t EstimateGranules(std::span<const uint8_t> wbin) const noexcept;

    TableSchema schema_;
    SquashedOffset state_tag_{SquashedOffset::CommittedState};
    PagePool* pool_{nullptr};

    std::vector<std::unique_ptr<Page>> pages_;
    std::vector<PageIndex> free_page_slots_;
    PageIndex active_insert_page_{std::numeric_limits<PageIndex>::max()};

    std::vector<TypedIndex> indexes_;
    TypedIndex* pk_index_{nullptr};

    uint64_t row_count_{0};
    uint64_t next_auto_inc_{1};
    bool unique_indexes_only_{false};
    bool non_unique_built_{true};
    bool replay_pk_synced_{false};
    mutable std::string key_scratch_;
};

} // namespace database

#endif // WHISKDB_STORE_TABLE_HPP
