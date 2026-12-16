#include "storage/wal_manager.hpp"
#include "common/crc32.hpp"
#include "posix_file.hpp"
#include "storage/wal_reader.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>

namespace database {

std::filesystem::path WalManager::SegmentPath(const std::filesystem::path& wal_dir, lsn_t start_lsn) {
    return wal_dir / std::format("{:020d}.wlog", start_lsn);
}

WalManager::WalManager(std::filesystem::path wal_dir, lsn_t start_lsn, WalOptions opts)
    : wal_dir_(std::move(wal_dir)),
      opts_(opts),
      active_segment_start_lsn_(start_lsn),
      durable_lsn_(start_lsn) {
    encode_buf_.reserve(opts_.write_buffer_bytes);
}

WalManager::~WalManager() {
    if (worker_.joinable()) {
        {
            std::lock_guard<std::mutex> lk(queue_mu_);
            stop_ = true;
            flush_requested_ = true;
            durable_cb_ = nullptr;
        }
        queue_cv_.notify_all();
        durable_cv_.notify_all();
        worker_.join();
    }
    std::lock_guard<std::mutex> io_lk(io_mu_);
    if (active_fd_ >= 0) {
        ::close(active_fd_);
        active_fd_ = -1;
    }
}

Result<std::unique_ptr<WalManager>> WalManager::Open(const std::filesystem::path& data_dir,
                                                     lsn_t start_lsn,
                                                     WalOptions opts) {
    auto wal_dir = data_dir / "wal";
    auto mgr = std::unique_ptr<WalManager>(new WalManager(wal_dir, start_lsn, opts));

    // Ephemeral mode: zero files, zero directories, zero background threads!
    if (opts.mode == DurabilityMode::Ephemeral) {
        return mgr;
    }

    std::error_code ec;
    std::filesystem::create_directories(wal_dir, ec);
    if (ec) {
        return MAKE_ERROR(ErrorCode::IoError, "Failed to create WAL directory '{}': {}",
                          wal_dir.string(), ec.message());
    }

    // Open latest existing segment (if any) for append, or create a new one.
    // Handles empty (0-byte) segments by writing the header and validates existing headers.
    auto segments = WalReader::ListSegments(wal_dir);
    if (!segments.empty()) {
        const auto& [seg_lsn, seg_path] = segments.back();
        if (auto r = mgr->OpenOrCreateActiveSegmentLocked(seg_lsn, seg_path); !r) {
            return std::unexpected(r.error());
        }
    } else {
        if (auto r = mgr->OpenOrCreateActiveSegmentLocked(start_lsn); !r) {
            return std::unexpected(r.error());
        }
    }

    mgr->worker_ = std::thread(&WalManager::WorkerLoop, mgr.get());
    return mgr;
}

Result<void> WalManager::OpenOrCreateActiveSegmentLocked(lsn_t segment_lsn) {
    return OpenOrCreateActiveSegmentLocked(segment_lsn, SegmentPath(wal_dir_, segment_lsn));
}

Result<void> WalManager::OpenOrCreateActiveSegmentLocked(lsn_t segment_lsn,
                                                         const std::filesystem::path& path) {
    if (active_fd_ >= 0 && active_path_ == path) {
        return {};
    }

    const int fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return posix::IoError("open", path, errno);
    posix::UniqueFd new_fd(fd);

    struct stat st{};
    if (::fstat(new_fd.Get(), &st) < 0) {
        return posix::IoError("fstat", path, errno);
    }
    if (st.st_size < 0) {
        return MAKE_ERROR(ErrorCode::IoError, "Negative size for WAL segment '{}'", path.string());
    }

    size_t new_bytes = 0;
    if (st.st_size == 0) {
        uint8_t hdr[kWalSegmentHeaderSize]{};
        std::memcpy(hdr, kWalMagic, 8);
        std::memcpy(hdr + 8, &kWalVersion, 2);
        if (auto wr = posix::WriteAll(new_fd.Get(), hdr, path); !wr) {
            return wr;
        }
        if (opts_.mode == DurabilityMode::Strict) {
            if (auto sr = posix::DataSync(new_fd.Get(), path); !sr) {
                return sr;
            }
            (void)posix::SyncDirectory(wal_dir_);
        }
        new_bytes = kWalSegmentHeaderSize;
    } else if (static_cast<size_t>(st.st_size) < kWalSegmentHeaderSize) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "WAL segment '{}' header truncated", path.string());
    } else {
        uint8_t hdr[kWalSegmentHeaderSize]{};
        size_t hdr_read = 0;
        while (hdr_read < kWalSegmentHeaderSize) {
            const ssize_t n = ::pread(new_fd.Get(), hdr + hdr_read, kWalSegmentHeaderSize - hdr_read,
                                      static_cast<off_t>(hdr_read));
            if (n < 0) {
                if (errno == EINTR) continue;
                return posix::IoError("pread", path, errno);
            }
            if (n == 0) {
                return MAKE_ERROR(ErrorCode::CorruptedData, "WAL segment '{}' header truncated", path.string());
            }
            hdr_read += static_cast<size_t>(n);
        }
        if (std::memcmp(hdr, kWalMagic, 8) != 0) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "WAL segment '{}' bad magic", path.string());
        }
        uint16_t ver = 0;
        std::memcpy(&ver, hdr + 8, 2);
        if (ver != kWalVersion) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "WAL segment '{}' unsupported version {}",
                              path.string(), ver);
        }
        new_bytes = static_cast<size_t>(st.st_size);
    }

    if (active_fd_ >= 0) {
        ::close(active_fd_);
    }
    active_fd_ = new_fd.Release();
    active_path_ = path;
    active_segment_start_lsn_ = segment_lsn;
    active_segment_bytes_ = new_bytes;
    return {};
}

Result<void> WalManager::AppendTxDiff(const TxDiff& diff) {
    if (opts_.mode == DurabilityMode::Ephemeral) {
        durable_lsn_.store(diff.lsn, std::memory_order_release);
        return {};
    }
    std::vector<uint8_t> payload;
    diff.Encode(payload);
    return AppendRaw(diff.lsn, WalRecordType::TxDiff, std::move(payload));
}

Result<void> WalManager::AppendRaw(lsn_t lsn, WalRecordType type, std::vector<uint8_t> payload) {
    if (opts_.mode == DurabilityMode::Ephemeral) {
        durable_lsn_.store(lsn, std::memory_order_release);
        return {};
    }
    {
        std::lock_guard<std::mutex> lk(queue_mu_);
        if (worker_error_) return std::unexpected(*worker_error_);
        if (stop_) return MAKE_ERROR(ErrorCode::Internal, "WAL manager is shutting down");
        queue_.push_back(PendingRecord{lsn, type, std::move(payload)});
        records_since_checkpoint_.fetch_add(1, std::memory_order_relaxed);
    }
    queue_cv_.notify_one();
    return {};
}

Result<void> WalManager::WaitDurable(lsn_t target_lsn) {
    if (opts_.mode != DurabilityMode::Strict) {
        return {};
    }
    if (durable_lsn_.load(std::memory_order_acquire) >= target_lsn) {
        return {};
    }
    std::unique_lock<std::mutex> lk(queue_mu_);
    durable_cv_.wait(lk, [&]() {
        return durable_lsn_.load(std::memory_order_acquire) >= target_lsn ||
               worker_error_.has_value() || stop_;
    });
    if (worker_error_) return std::unexpected(*worker_error_);
    return {};
}

Result<void> WalManager::FlushAndSync() {
    if (opts_.mode == DurabilityMode::Ephemeral) return {};
    std::unique_lock<std::mutex> lk(queue_mu_);
    if (worker_error_) return std::unexpected(*worker_error_);
    flush_requested_ = true;
    queue_cv_.notify_one();
    durable_cv_.wait(lk, [&]() {
        return (queue_.empty() && !flush_requested_) || worker_error_.has_value() || stop_;
    });
    if (worker_error_) return std::unexpected(*worker_error_);
    return {};
}

Result<void> WalManager::PruneUpTo(lsn_t checkpoint_lsn) {
    if (opts_.mode == DurabilityMode::Ephemeral) return {};
    if (auto r = FlushAndSync(); !r) return r;

    // Acquire io_mu_ only AFTER FlushAndSync() (never while holding queue_mu_) to avoid lock inversion.
    std::lock_guard<std::mutex> io_lk(io_mu_);
    // Rotate to a fresh segment starting at checkpoint_lsn + 1
    if (auto r = OpenOrCreateActiveSegmentLocked(checkpoint_lsn + 1); !r) return r;

    auto segments = WalReader::ListSegments(wal_dir_);
    bool removed_any = false;
    for (const auto& [seg_lsn, seg_path] : segments) {
        if (seg_path != active_path_ && seg_lsn <= checkpoint_lsn) {
            std::error_code ec;
            if (std::filesystem::remove(seg_path, ec) && !ec) {
                removed_any = true;
            }
        }
    }
    if (removed_any && opts_.mode == DurabilityMode::Strict) {
        (void)posix::SyncDirectory(wal_dir_);
    }
    records_since_checkpoint_.store(0, std::memory_order_relaxed);
    return {};
}

void WalManager::SetDurableCallback(std::function<void(lsn_t)> cb) {
    std::lock_guard<std::mutex> lk(queue_mu_);
    durable_cb_ = std::move(cb);
}

void WalManager::WorkerLoop() {
    std::vector<PendingRecord> batch;
    batch.reserve(256);

    while (true) {
        bool do_flush = false;
        {
            std::unique_lock<std::mutex> lk(queue_mu_);
            queue_cv_.wait(lk, [&]() { return !queue_.empty() || flush_requested_ || stop_; });
            if (queue_.empty() && !flush_requested_ && stop_) {
                break;
            }
            while (!queue_.empty()) {
                batch.push_back(std::move(queue_.front()));
                queue_.pop_front();
            }
            do_flush = flush_requested_;
        }

        if (!batch.empty() || do_flush) {
            const bool need_sync = (opts_.mode == DurabilityMode::Strict) || do_flush;
            auto wr = WriteBatchLocked(batch, need_sync);
            lsn_t max_lsn = durable_lsn_.load(std::memory_order_relaxed);
            for (const auto& rec : batch) {
                if (rec.lsn > max_lsn) max_lsn = rec.lsn;
            }
            batch.clear();

            std::function<void(lsn_t)> cb_copy;
            {
                std::lock_guard<std::mutex> lk(queue_mu_);
                if (!wr) {
                    worker_error_ = wr.error();
                } else {
                    durable_lsn_.store(max_lsn, std::memory_order_release);
                }
                if (do_flush && queue_.empty()) flush_requested_ = false;
                cb_copy = durable_cb_;
            }
            durable_cv_.notify_all();
            if (wr && cb_copy) {
                cb_copy(max_lsn);
            }
        }
    }
}

Result<void> WalManager::WriteBatchLocked(const std::vector<PendingRecord>& batch, bool force_sync) {
    std::lock_guard<std::mutex> io_lk(io_mu_);
    if (active_fd_ < 0) {
        return MAKE_ERROR(ErrorCode::IoError, "WAL active segment is not open");
    }

    if (!batch.empty()) {
        // Rotate segment if needed before writing batch (never rotate an empty header-only segment)
        if (active_segment_bytes_ > kWalSegmentHeaderSize &&
            active_segment_bytes_ >= opts_.max_segment_bytes) {
            if (opts_.mode == DurabilityMode::Strict) {
                if (auto sr = posix::DataSync(active_fd_, active_path_); !sr) return sr;
            }
            const lsn_t next_seg_lsn = std::max(batch.front().lsn, active_segment_start_lsn_ + 1);
            if (auto r = OpenOrCreateActiveSegmentLocked(next_seg_lsn); !r) return r;
        }

        encode_buf_.clear();
        for (const auto& rec : batch) {
            if (rec.payload.size() > std::numeric_limits<uint32_t>::max()) {
                return MAKE_ERROR(ErrorCode::PayloadTooLarge, "WAL record payload exceeds 4 GiB limit");
            }
            const uint32_t plen = static_cast<uint32_t>(rec.payload.size());
            const size_t frame_start = encode_buf_.size();
            const size_t frame_size =
                kWalFrameHeaderSize + static_cast<size_t>(plen) + kWalFrameTrailerSize;
            encode_buf_.resize(frame_start + frame_size);

            uint8_t* p = encode_buf_.data() + frame_start;
            std::memcpy(p, &rec.lsn, 8);
            p[8] = static_cast<uint8_t>(rec.type);
            std::memcpy(p + 9, &plen, 4);
            if (plen > 0) {
                std::memcpy(p + kWalFrameHeaderSize, rec.payload.data(), plen);
            }
            const uint32_t crc = Crc32c(
                std::span<const uint8_t>(p, kWalFrameHeaderSize + static_cast<size_t>(plen)));
            std::memcpy(p + kWalFrameHeaderSize + plen, &crc, 4);
        }

        if (auto wr = posix::WriteAll(active_fd_, encode_buf_, active_path_); !wr) return wr;
        active_segment_bytes_ += encode_buf_.size();
    }

    if (force_sync) {
        if (auto sr = posix::DataSync(active_fd_, active_path_); !sr) return sr;
    }
    return {};
}

} // namespace database
