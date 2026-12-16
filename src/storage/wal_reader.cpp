#include "storage/wal_reader.hpp"
#include "common/crc32.hpp"
#include "posix_file.hpp"
#include "storage/wal_manager.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace database {

namespace {

class MmapGuard {
public:
    MmapGuard() noexcept = default;
    MmapGuard(void* addr, size_t len) noexcept : addr_(addr), len_(len) {}
    MmapGuard(const MmapGuard&) = delete;
    MmapGuard& operator=(const MmapGuard&) = delete;
    MmapGuard(MmapGuard&& other) noexcept : addr_(other.addr_), len_(other.len_) {
        other.addr_ = nullptr;
        other.len_ = 0;
    }
    MmapGuard& operator=(MmapGuard&& other) noexcept {
        if (this != &other) {
            Reset();
            addr_ = other.addr_;
            len_ = other.len_;
            other.addr_ = nullptr;
            other.len_ = 0;
        }
        return *this;
    }
    ~MmapGuard() { Reset(); }

    const uint8_t* Data() const noexcept { return static_cast<const uint8_t*>(addr_); }

    void Reset() noexcept {
        if (addr_ != nullptr) {
            ::munmap(addr_, len_);
            addr_ = nullptr;
            len_ = 0;
        }
    }

private:
    void* addr_{nullptr};
    size_t len_{0};
};

bool HasValidSubsequentFrame(const uint8_t* data, size_t size, size_t next_offset) noexcept {
    if (next_offset >= size) return false;
    if (size - next_offset < kWalFrameHeaderSize + kWalFrameTrailerSize) return false;

    const uint8_t* p = data + next_offset;
    lsn_t next_lsn = 0;
    uint32_t next_plen = 0;
    std::memcpy(&next_lsn, p, 8);
    const uint8_t raw_type = p[8];
    std::memcpy(&next_plen, p + 9, 4);

    if (next_lsn == 0) return false;
    if (raw_type < static_cast<uint8_t>(WalRecordType::TxDiff) ||
        raw_type > static_cast<uint8_t>(WalRecordType::Checkpoint)) {
        return false;
    }

    const size_t next_frame_len =
        kWalFrameHeaderSize + static_cast<size_t>(next_plen) + kWalFrameTrailerSize;
    if (next_frame_len > size - next_offset) return false;

    uint32_t stored_crc = 0;
    std::memcpy(&stored_crc, p + kWalFrameHeaderSize + next_plen, 4);
    const uint32_t actual_crc =
        Crc32c(std::span<const uint8_t>(p, kWalFrameHeaderSize + static_cast<size_t>(next_plen)));
    return actual_crc == stored_crc;
}

} // namespace

std::vector<std::pair<lsn_t, std::filesystem::path>> WalReader::ListSegments(const std::filesystem::path& wal_dir) {
    std::vector<std::pair<lsn_t, std::filesystem::path>> out;
    std::error_code ec;
    if (!std::filesystem::exists(wal_dir, ec)) return out;

    for (const auto& entry : std::filesystem::directory_iterator(wal_dir, ec)) {
        std::error_code entry_ec;
        if (!entry.is_regular_file(entry_ec)) continue;
        const auto p = entry.path();
        if (p.extension() != ".wlog") continue;
        try {
            const std::string stem = p.stem().string();
            size_t parsed = 0;
            const lsn_t start_lsn = std::stoull(stem, &parsed);
            if (parsed != stem.size()) continue;
            out.emplace_back(start_lsn, p);
        } catch (...) {
            continue;
        }
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return out;
}

Result<WalScanStats> WalReader::ReplayAfter(
    const std::filesystem::path& data_dir,
    lsn_t after_lsn,
    const std::function<Result<void>(const WalRecord&)>& on_record) {
    WalScanStats stats{};
    const auto wal_dir = data_dir / "wal";
    auto segments = ListSegments(wal_dir);
    if (segments.empty()) return stats;

    // Skip segments whose successor already starts <= after_lsn
    size_t start_idx = 0;
    while (start_idx + 1 < segments.size() && segments[start_idx + 1].first <= after_lsn) {
        ++start_idx;
    }

    for (size_t si = start_idx; si < segments.size(); ++si) {
        const auto& seg_path = segments[si].second;
        const bool is_last_seg = (si + 1 == segments.size());

        const int open_flags = is_last_seg ? (O_RDWR | O_CLOEXEC) : (O_RDONLY | O_CLOEXEC);
        const int fd = ::open(seg_path.c_str(), open_flags);
        if (fd < 0) return posix::IoError("open", seg_path, errno);
        posix::UniqueFd ufd(fd);

        struct stat st{};
        if (::fstat(ufd.Get(), &st) != 0) {
            return posix::IoError("fstat", seg_path, errno);
        }
        if (st.st_size < 0) {
            return MAKE_ERROR(ErrorCode::IoError, "Negative size for WAL segment '{}'", seg_path.string());
        }
        const size_t size = static_cast<size_t>(st.st_size);

        if (size == 0) {
            if (is_last_seg) continue;
            return MAKE_ERROR(ErrorCode::CorruptedData, "WAL segment '{}' header truncated", seg_path.string());
        }
        if (size < kWalSegmentHeaderSize) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "WAL segment '{}' header truncated", seg_path.string());
        }

        void* mapped = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, ufd.Get(), 0);
        if (mapped == MAP_FAILED) {
            return posix::IoError("mmap", seg_path, errno);
        }
        MmapGuard mmap_guard(mapped, size);
        const uint8_t* data = mmap_guard.Data();

        if (std::memcmp(data, kWalMagic, 8) != 0) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "WAL segment '{}' bad magic", seg_path.string());
        }
        uint16_t ver = 0;
        std::memcpy(&ver, data + 8, 2);
        if (ver != kWalVersion) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "WAL segment '{}' unsupported version {}",
                              seg_path.string(), ver);
        }

        auto truncate_tail = [&](size_t valid_offset) -> Result<void> {
            mmap_guard.Reset();
            while (::ftruncate(ufd.Get(), static_cast<off_t>(valid_offset)) != 0) {
                if (errno != EINTR) {
                    return posix::IoError("ftruncate", seg_path, errno);
                }
            }
            if (auto sr = posix::DataSync(ufd.Get(), seg_path); !sr) {
                return sr;
            }
            stats.truncated_tail = true;
            return {};
        };

        size_t pos = kWalSegmentHeaderSize;
        while (pos < size) {
            const size_t valid_offset = pos;
            if (size - pos < kWalFrameHeaderSize + kWalFrameTrailerSize) {
                if (is_last_seg) {
                    if (auto tr = truncate_tail(valid_offset); !tr) return std::unexpected(tr.error());
                    break;
                }
                return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated WAL frame in '{}'", seg_path.string());
            }

            const uint8_t* p = data + pos;
            lsn_t lsn = 0;
            uint32_t plen = 0;
            std::memcpy(&lsn, p, 8);
            const auto rtype = static_cast<WalRecordType>(p[8]);
            std::memcpy(&plen, p + 9, 4);

            const size_t frame_len =
                kWalFrameHeaderSize + static_cast<size_t>(plen) + kWalFrameTrailerSize;
            if (frame_len > size - pos) {
                if (is_last_seg) {
                    if (auto tr = truncate_tail(valid_offset); !tr) return std::unexpected(tr.error());
                    break;
                }
                return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated WAL payload in '{}'", seg_path.string());
            }

            uint32_t stored_crc = 0;
            std::memcpy(&stored_crc, p + kWalFrameHeaderSize + plen, 4);
            const uint32_t actual_crc =
                Crc32c(std::span<const uint8_t>(p, kWalFrameHeaderSize + static_cast<size_t>(plen)));
            if (actual_crc != stored_crc) {
                if (is_last_seg) {
                    if (pos + frame_len < size &&
                        HasValidSubsequentFrame(data, size, pos + frame_len)) {
                        return MAKE_ERROR(ErrorCode::ChecksumMismatch,
                                          "WAL CRC32C mismatch (mid-file corruption) in '{}' at offset {}",
                                          seg_path.string(), pos);
                    }
                    if (auto tr = truncate_tail(valid_offset); !tr) return std::unexpected(tr.error());
                    break;
                }
                return MAKE_ERROR(ErrorCode::ChecksumMismatch, "WAL CRC32C mismatch in '{}' at offset {}",
                                  seg_path.string(), pos);
            }

            pos += frame_len;
            if (lsn > stats.max_lsn) stats.max_lsn = lsn;
            if (lsn <= after_lsn) continue;

            WalRecord rec;
            rec.lsn = lsn;
            rec.type = rtype;
            rec.payload.assign(p + kWalFrameHeaderSize, p + kWalFrameHeaderSize + plen);
            if (auto cb_res = on_record(rec); !cb_res) {
                return std::unexpected(cb_res.error());
            }
            ++stats.records_read;
        }
    }

    return stats;
}

} // namespace database
