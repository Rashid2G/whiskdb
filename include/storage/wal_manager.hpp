#ifndef WHISKDB_STORAGE_WAL_MANAGER_HPP
#define WHISKDB_STORAGE_WAL_MANAGER_HPP

#include "common/types.hpp"
#include "errors.hpp"
#include "storage/durability.hpp"
#include "store/datastore.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace database {

inline constexpr uint8_t  kWalMagic[8] = {'W', 'H', 'S', 'K', 'L', 'O', 'G', '2'};
inline constexpr uint16_t kWalVersion  = 2;
inline constexpr size_t   kWalSegmentHeaderSize = 16; // [magic 8B][version u16][flags u16][reserved u32]
inline constexpr size_t   kWalFrameHeaderSize   = 13; // [lsn u64][type u8][payload_len u32]
inline constexpr size_t   kWalFrameTrailerSize  = 4;  // [crc32c u32]

struct WalOptions {
    DurabilityMode mode{DurabilityMode::Relaxed};
    size_t max_segment_bytes{256ULL * 1024ULL * 1024ULL}; // 256 MiB
    size_t write_buffer_bytes{128ULL * 1024ULL};          // 128 KiB
};

/**
 * @brief Non-blocking physical WAL manager (modeled on SpacetimeDB commitlog + durability::Local).
 *
 * - Ephemeral: zero files opened, zero background threads, all appends are no-ops.
 * - Relaxed:   background durability thread batches & writes to OS page cache; replies don't block.
 * - Strict:    background durability thread drains all queued records, writes + fdatasync()s once,
 *              and advances `durable_lsn_`, waking clients waiting on `WaitDurable(lsn)` without
 *              stalling the single-writer Engine Actor.
 */
class WalManager {
public:
    static Result<std::unique_ptr<WalManager>> Open(const std::filesystem::path& data_dir,
                                                    lsn_t start_lsn,
                                                    WalOptions opts = {});

    ~WalManager();

    WalManager(const WalManager&) = delete;
    WalManager& operator=(const WalManager&) = delete;

    DurabilityMode Mode() const noexcept { return opts_.mode; }
    lsn_t DurableLsn() const noexcept { return durable_lsn_.load(std::memory_order_acquire); }
    uint64_t RecordsSinceCheckpoint() const noexcept { return records_since_checkpoint_.load(std::memory_order_relaxed); }

    /// Enqueues a physical TxDiff record (non-blocking for Engine Actor).
    Result<void> AppendTxDiff(const TxDiff& diff);

    /// Enqueues a raw WAL record (ModulePublish / ModuleDelete / Checkpoint).
    Result<void> AppendRaw(lsn_t lsn, WalRecordType type, std::vector<uint8_t> payload);

    /// Blocks until `durable_lsn >= target_lsn` (instant return in Ephemeral/Relaxed modes).
    Result<void> WaitDurable(lsn_t target_lsn);

    /// Forces flush + fdatasync of all pending records (used before checkpoint / clean shutdown).
    Result<void> FlushAndSync();

    /// Prunes old WAL segments strictly older than `checkpoint_lsn` and starts a fresh segment.
    Result<void> PruneUpTo(lsn_t checkpoint_lsn);

    /// Callback invoked on the durability thread whenever `durable_lsn` advances (for async Strict acks).
    void SetDurableCallback(std::function<void(lsn_t)> cb);

    static std::filesystem::path SegmentPath(const std::filesystem::path& wal_dir, lsn_t start_lsn);

private:
    struct PendingRecord {
        lsn_t lsn{0};
        WalRecordType type{WalRecordType::TxDiff};
        std::vector<uint8_t> payload;
    };

    WalManager(std::filesystem::path wal_dir, lsn_t start_lsn, WalOptions opts);

    /// Caller must hold `io_mu_` (or be inside `Open()` before `worker_` starts).
    Result<void> OpenOrCreateActiveSegmentLocked(lsn_t segment_lsn);
    Result<void> OpenOrCreateActiveSegmentLocked(lsn_t segment_lsn, const std::filesystem::path& path);
    void WorkerLoop();
    Result<void> WriteBatchLocked(const std::vector<PendingRecord>& batch, bool force_sync);

    std::filesystem::path wal_dir_;
    WalOptions opts_;

    // Protects active segment I/O state below; never acquired while holding `queue_mu_`.
    std::mutex io_mu_;
    int active_fd_{-1};
    std::filesystem::path active_path_;
    lsn_t active_segment_start_lsn_{0};
    size_t active_segment_bytes_{0};
    std::vector<uint8_t> encode_buf_;

    std::atomic<lsn_t> durable_lsn_{0};
    std::atomic<uint64_t> records_since_checkpoint_{0};

    std::mutex queue_mu_;
    std::condition_variable queue_cv_;
    std::condition_variable durable_cv_;
    std::deque<PendingRecord> queue_;
    bool stop_{false};
    bool flush_requested_{false};
    std::optional<Error> worker_error_;
    std::function<void(lsn_t)> durable_cb_;

    std::thread worker_;
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_STORAGE_WAL_MANAGER_HPP
