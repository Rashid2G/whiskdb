#include "storage/snapshot_manager.hpp"
#include "storage/wal_manager.hpp"
#include "storage/wal_reader.hpp"
#include "store/datastore.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

constexpr size_t kMaxWalInputBytes = 131072;
constexpr uint8_t kSnapMagic[8] = {'W', 'H', 'S', 'K', 'S', 'N', 'P', '2'};

class TempDirGuard {
public:
    TempDirGuard() {
        static std::atomic<uint64_t> counter{0};
        const uint64_t id = counter.fetch_add(1, std::memory_order_relaxed);
        const auto pid = static_cast<long long>(::getpid());
        std::error_code ec;
        path_ = std::filesystem::temp_directory_path(ec) /
                ("whiskdb_fuzz_wal_" + std::to_string(pid) + "_" + std::to_string(id));
        if (!ec) {
            std::filesystem::create_directories(path_, ec);
        }
    }

    ~TempDirGuard() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }

    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;

    const std::filesystem::path& Path() const noexcept { return path_; }
    bool Valid() const noexcept { return !path_.empty(); }

private:
    std::filesystem::path path_;
};

bool WriteBytes(const std::filesystem::path& file_path, std::span<const uint8_t> bytes) {
    std::error_code ec;
    std::filesystem::create_directories(file_path.parent_path(), ec);
    if (ec) {
        return false;
    }
    std::ofstream ofs(file_path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        return false;
    }
    if (!bytes.empty()) {
        ofs.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    return ofs.good();
}

void FuzzWalSegment(const std::filesystem::path& root, std::span<const uint8_t> bytes) {
    const auto wal_file = root / "wal" / "00000000000000000001.wlog";
    if (!WriteBytes(wal_file, bytes)) {
        return;
    }

    database::Datastore db;
    auto stats_res = database::WalReader::ReplayAfter(
        root,
        0,
        [&db](const database::WalRecord& rec) -> database::Result<void> {
            if (rec.type == database::WalRecordType::TxDiff) {
                auto diff_res = database::TxDiff::Decode(rec.payload);
                if (diff_res) {
                    (void)db.ReplayTxDiff(*diff_res, false);
                }
            }
            return {};
        });
    if (stats_res) {
        (void)db.RebuildAllIndexes();
    }
}

void FuzzSnapshotManifest(const std::filesystem::path& root, std::span<const uint8_t> bytes) {
    std::error_code ec;
    std::filesystem::create_directories(root / "snapshots" / "pages", ec);
    std::filesystem::create_directories(root / "snapshots" / "blobs", ec);
    if (ec) {
        return;
    }

    const auto snap_file = root / "snapshots" / "00000000000000000001.snap";
    if (!WriteBytes(snap_file, bytes)) {
        return;
    }

    database::SnapshotManager snap_mgr(root);
    auto latest = snap_mgr.LatestSnapshotLsn();
    (void)latest;

    database::Datastore db;
    auto load_res = snap_mgr.LoadLatestSnapshot(db);
    if (load_res && load_res->has_value()) {
        (void)db.RebuildAllIndexes();
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0 || size > kMaxWalInputBytes) {
        return 0;
    }

    const std::span<const uint8_t> buf(data, size);

    // 1. Always fuzz in-memory TxDiff::Decode + round-trip
    if (auto diff_res = database::TxDiff::Decode(buf)) {
        std::vector<uint8_t> reencoded;
        diff_res->Encode(reencoded);
        auto redecoded = database::TxDiff::Decode(reencoded);
        (void)redecoded;

        database::Datastore db;
        (void)db.ReplayTxDiff(*diff_res, true);
    }

    // 2. Fuzz WAL segment replay and Snapshot manifest loading in an RAII temp directory
    TempDirGuard temp_dir;
    if (!temp_dir.Valid()) {
        return 0;
    }

    const bool has_wal_magic =
        buf.size() >= 8 && std::memcmp(buf.data(), database::kWalMagic, 8) == 0;
    const bool has_snap_magic =
        buf.size() >= 8 && std::memcmp(buf.data(), kSnapMagic, 8) == 0;

    if (has_wal_magic) {
        FuzzWalSegment(temp_dir.Path(), buf);
    } else if (has_snap_magic) {
        FuzzSnapshotManifest(temp_dir.Path(), buf);
    } else if ((buf[0] & 1U) == 0U) {
        FuzzWalSegment(temp_dir.Path(), buf);
    } else {
        FuzzSnapshotManifest(temp_dir.Path(), buf);
    }

    return 0;
}
