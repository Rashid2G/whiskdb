#ifndef WHISKDB_STORAGE_SNAPSHOT_MANAGER_HPP
#define WHISKDB_STORAGE_SNAPSHOT_MANAGER_HPP

#include "common/types.hpp"
#include "errors.hpp"
#include "store/datastore.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace database {

struct PersistedModuleRecord {
    std::string name;
    int64_t version{1};
    std::string sha256;
    std::vector<uint8_t> wasm_bytes;
    int64_t updated_at_us{0};
};

struct RestoredSnapshot {
    lsn_t lsn{0};
    std::vector<PersistedModuleRecord> modules;
};

/**
 * @brief Content-addressed incremental 64 KiB page snapshot manager (modeled on SpacetimeDB crates/snapshot).
 *
 * Layout inside `<data_dir>/snapshots/`:
 *   - `pages/<sha256_hex>`       : shared content-addressed 64 KiB serialized pages (hardlinked/deduped)
 *   - `blobs/<sha256_hex>`       : shared content-addressed large blobs (> 992 B)
 *   - `<lsn>.snap`               : atomic manifest listing schemas, page hashes, blob hashes, and WASM modules
 *
 * Unmodified pages reuse `Page::header.unmodified_hash` and skip both hashing AND disk writes!
 */
class SnapshotManager {
public:
    explicit SnapshotManager(std::filesystem::path data_dir) noexcept
        : snap_dir_(std::move(data_dir) / "snapshots") {}

    /// Takes an incremental snapshot of `ds` and `modules` at `ds.CurrentLsn()`.
    Result<lsn_t> SaveSnapshot(Datastore& ds, const std::vector<PersistedModuleRecord>& modules);

    /// Finds the newest valid snapshot manifest LSN (nullopt if none exist).
    std::optional<lsn_t> LatestSnapshotLsn() const;

    /// Loads the newest snapshot directly into `ds` (pages + blobs + schemas, skipping index updates
    /// so caller can replay WAL tail and call `ds.RebuildAllIndexes()` ONCE!).
    Result<std::optional<RestoredSnapshot>> LoadLatestSnapshot(Datastore& ds);

    /// Removes snapshots older than `keep_lsn` and garbage-collects unreferenced page/blob files.
    Result<void> PruneOlderThan(lsn_t keep_lsn);

private:
    std::filesystem::path snap_dir_;
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_STORAGE_SNAPSHOT_MANAGER_HPP
