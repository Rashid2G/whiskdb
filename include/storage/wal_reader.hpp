#ifndef WHISKDB_STORAGE_WAL_READER_HPP
#define WHISKDB_STORAGE_WAL_READER_HPP

#include "common/types.hpp"
#include "errors.hpp"
#include "storage/durability.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <vector>

namespace database {

struct WalRecord {
    lsn_t lsn{0};
    WalRecordType type{WalRecordType::TxDiff};
    std::vector<uint8_t> payload;
};

struct WalScanStats {
    uint64_t records_read{0};
    lsn_t max_lsn{0};
    bool truncated_tail{false};
};

/**
 * @brief Multi-segment physical WAL reader with CRC32C verification and torn-tail truncation.
 */
class WalReader {
public:
    /// Lists all `*.wlog` segments in `wal_dir` sorted by ascending start LSN.
    static std::vector<std::pair<lsn_t, std::filesystem::path>> ListSegments(const std::filesystem::path& wal_dir);

    /// Streams all valid records with `record.lsn > after_lsn`, truncating any torn tail on the final segment.
    static Result<WalScanStats> ReplayAfter(
        const std::filesystem::path& data_dir,
        lsn_t after_lsn,
        const std::function<Result<void>(const WalRecord&)>& on_record);
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_STORAGE_WAL_READER_HPP
