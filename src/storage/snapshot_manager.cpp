#include "storage/snapshot_manager.hpp"
#include "common/crc32.hpp"
#include "common/sha256.hpp"
#include "posix_file.hpp"
#include "store/wbin.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <unordered_set>
#include <unistd.h>

namespace database {

namespace {

inline constexpr uint8_t  kSnapMagic[8] = {'W', 'H', 'S', 'K', 'S', 'N', 'P', '2'};
inline constexpr uint32_t kSnapVersion  = 2;

Result<void> WriteFileAtomic(const std::filesystem::path& path, std::span<const uint8_t> bytes) {
    auto tmp = path;
    tmp += ".tmp";
    const int fd = ::open(tmp.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return posix::IoError("open", tmp, errno);
    posix::UniqueFd ufd(fd);

    if (auto r = posix::WriteAll(ufd.Get(), bytes, tmp); !r) return r;
    if (auto r = posix::DataSync(ufd.Get(), tmp); !r) return r;
    ufd.Close();

    if (::rename(tmp.c_str(), path.c_str()) < 0) {
        return posix::IoError("rename", path, errno);
    }
    return {};
}

Result<void> WriteContentObjectIfMissing(const std::filesystem::path& obj_path,
                                         std::span<const uint8_t> bytes) {
    std::error_code ec;
    if (std::filesystem::exists(obj_path, ec)) {
        // Content-addressed deduplication: identical page/blob already on disk -> 0 bytes written!
        return {};
    }
    return WriteFileAtomic(obj_path, bytes);
}

Result<void> CollectManifestLiveRefs(const std::filesystem::path& manifest_path,
                                     std::unordered_set<std::string>& live_pages,
                                     std::unordered_set<std::string>& live_blobs) {
    const int fd = ::open(manifest_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return posix::IoError("open", manifest_path, errno);
    posix::UniqueFd ufd(fd);

    std::vector<uint8_t> buf;
    if (auto r = posix::ReadWholeFile(ufd.Get(), buf, manifest_path); !r) {
        return std::unexpected(r.error());
    }

    if (buf.size() < 24) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Snapshot manifest '{}' too small",
                          manifest_path.string());
    }

    uint32_t stored_crc = 0;
    std::memcpy(&stored_crc, buf.data() + buf.size() - 4, 4);
    const std::span<const uint8_t> body(buf.data(), buf.size() - 4);
    if (Crc32c(body) != stored_crc) {
        return MAKE_ERROR(ErrorCode::ChecksumMismatch, "Snapshot manifest '{}' CRC32C mismatch",
                          manifest_path.string());
    }

    if (std::memcmp(body.data(), kSnapMagic, 8) != 0) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Bad snapshot magic in '{}'",
                          manifest_path.string());
    }

    WbinReader r(body);
    r.Skip(8);

    uint32_t ver = 0;
    lsn_t snap_lsn = 0;
    if (!r.ReadU32(ver) || ver != kSnapVersion || !r.ReadU64(snap_lsn)) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Bad snapshot header in '{}'",
                          manifest_path.string());
    }

    // 1. Collect live blob hashes
    uint32_t blob_count = 0;
    if (!r.ReadU32(blob_count)) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated blob count in '{}'",
                          manifest_path.string());
    }
    for (uint32_t i = 0; i < blob_count; ++i) {
        if (r.Remaining() < 36) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated blob entry in '{}'",
                              manifest_path.string());
        }
        Sha256Digest hash{};
        std::memcpy(hash.data(), body.data() + r.Offset(), 32);
        r.Skip(32);
        uint32_t refcnt = 0;
        if (!r.ReadU32(refcnt)) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated blob refcount in '{}'",
                              manifest_path.string());
        }
        live_blobs.insert(DigestToHex(hash));
    }

    // 2. Collect live page hashes (without reading page payloads)
    uint32_t table_count = 0;
    if (!r.ReadU32(table_count)) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated table count in '{}'",
                          manifest_path.string());
    }
    for (uint32_t ti = 0; ti < table_count; ++ti) {
        size_t off = r.Offset();
        auto schema_res = TableSchema::Decode(body, off);
        if (!schema_res) return std::unexpected(schema_res.error());
        r.SetOffset(off);

        uint64_t next_ai = 0;
        uint32_t page_count = 0;
        if (!r.ReadU64(next_ai) || !r.ReadU32(page_count)) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated table page header in '{}'",
                              manifest_path.string());
        }

        for (uint32_t pi = 0; pi < page_count; ++pi) {
            bool present = false;
            if (!r.ReadBool(present)) {
                return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated page flag in '{}'",
                                  manifest_path.string());
            }
            if (!present) continue;

            if (r.Remaining() < 32) {
                return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated page hash in '{}'",
                                  manifest_path.string());
            }
            Sha256Digest hash{};
            std::memcpy(hash.data(), body.data() + r.Offset(), 32);
            r.Skip(32);
            live_pages.insert(DigestToHex(hash));
        }
    }

    return {};
}

} // namespace

Result<lsn_t> SnapshotManager::SaveSnapshot(Datastore& ds,
                                            const std::vector<PersistedModuleRecord>& modules) {
    const auto pages_dir = snap_dir_ / "pages";
    const auto blobs_dir = snap_dir_ / "blobs";
    std::error_code ec;
    std::filesystem::create_directories(pages_dir, ec);
    std::filesystem::create_directories(blobs_dir, ec);
    if (ec) {
        return MAKE_ERROR(ErrorCode::IoError, "Failed to create snapshot dirs: {}", ec.message());
    }

    const lsn_t snap_lsn = ds.CurrentLsn();
    std::vector<uint8_t> manifest;
    manifest.reserve(4096);
    WbinWriter w(manifest);

    // Header: [magic 8B][version u32][lsn u64]
    w.WriteRaw(std::span<const uint8_t>(kSnapMagic, 8));
    w.WriteU32(kSnapVersion);
    w.WriteU64(snap_lsn);

    // 1. Write content-addressed blobs
    const auto& blob_entries = ds.Blobs().Entries();
    w.WriteU32(static_cast<uint32_t>(blob_entries.size()));
    for (const auto& [hash, entry] : blob_entries) {
        const auto obj_path = blobs_dir / DigestToHex(hash);
        if (auto r = WriteContentObjectIfMissing(obj_path, entry.data); !r) {
            return std::unexpected(r.error());
        }
        w.WriteRaw(hash);
        w.WriteU32(entry.refcount);
    }

    // 2. Write tables + content-addressed 64 KiB pages (unmodified pages skipped via cached hash!)
    std::vector<Table*> live_tables;
    for (const auto& tp : ds.RawTables()) {
        if (tp) live_tables.push_back(tp.get());
    }
    w.WriteU32(static_cast<uint32_t>(live_tables.size()));

    std::vector<uint8_t> page_bytes;
    page_bytes.reserve(Page::kPageSize + 512);
    for (Table* tbl : live_tables) {
        tbl->Schema().Encode(manifest);
        w.WriteU64(tbl->NextAutoInc());

        auto& pages = tbl->MutablePages();
        w.WriteU32(static_cast<uint32_t>(pages.size()));
        for (size_t pi = 0; pi < pages.size(); ++pi) {
            if (!pages[pi] || pages[pi]->IsEmpty()) {
                w.WriteBool(false);
                continue;
            }
            w.WriteBool(true);
            const Sha256Digest hash = pages[pi]->ContentHash();
            const auto page_path = pages_dir / DigestToHex(hash);
            if (!std::filesystem::exists(page_path, ec)) {
                page_bytes.clear();
                pages[pi]->SerializeTo(page_bytes);
                if (auto r = WriteFileAtomic(page_path, page_bytes); !r) {
                    return std::unexpected(r.error());
                }
            }
            w.WriteRaw(hash);
        }
    }

    // 3. Persist WASM modules
    w.WriteU32(static_cast<uint32_t>(modules.size()));
    for (const auto& m : modules) {
        w.WriteString(m.name);
        w.WriteI64(m.version);
        w.WriteString(m.sha256);
        w.WriteI64(m.updated_at_us);
        w.WriteBytes(m.wasm_bytes);
    }

    // Trailing CRC32C over entire manifest
    const uint32_t crc = Crc32c(manifest);
    w.WriteU32(crc);

    (void)posix::SyncDirectory(pages_dir);
    (void)posix::SyncDirectory(blobs_dir);

    const auto manifest_path = snap_dir_ / std::format("{:020d}.snap", snap_lsn);
    if (auto r = WriteFileAtomic(manifest_path, manifest); !r) {
        return std::unexpected(r.error());
    }
    (void)posix::SyncDirectory(snap_dir_);
    return snap_lsn;
}

std::optional<lsn_t> SnapshotManager::LatestSnapshotLsn() const {
    std::error_code ec;
    if (!std::filesystem::exists(snap_dir_, ec)) return std::nullopt;
    std::optional<lsn_t> best;
    for (const auto& entry : std::filesystem::directory_iterator(snap_dir_, ec)) {
        if (!entry.is_regular_file()) continue;
        const auto p = entry.path();
        if (p.extension() != ".snap") continue;
        try {
            const lsn_t lsn = std::stoull(p.stem().string());
            if (!best || lsn > *best) best = lsn;
        } catch (...) {
            continue;
        }
    }
    return best;
}

Result<std::optional<RestoredSnapshot>> SnapshotManager::LoadLatestSnapshot(Datastore& ds) {
    auto latest = LatestSnapshotLsn();
    if (!latest) return std::nullopt;

    const auto manifest_path = snap_dir_ / std::format("{:020d}.snap", *latest);
    const int fd = ::open(manifest_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return posix::IoError("open", manifest_path, errno);
    posix::UniqueFd ufd(fd);

    std::vector<uint8_t> buf;
    if (auto r = posix::ReadWholeFile(ufd.Get(), buf, manifest_path); !r) {
        return std::unexpected(r.error());
    }

    if (buf.size() < 24) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Snapshot manifest '{}' too small", manifest_path.string());
    }

    // Verify CRC32C
    uint32_t stored_crc = 0;
    std::memcpy(&stored_crc, buf.data() + buf.size() - 4, 4);
    const uint32_t actual_crc = Crc32c(std::span<const uint8_t>(buf.data(), buf.size() - 4));
    if (actual_crc != stored_crc) {
        return MAKE_ERROR(ErrorCode::ChecksumMismatch, "Snapshot manifest '{}' CRC32C mismatch",
                          manifest_path.string());
    }

    WbinReader r(buf.data(), buf.size() - 4);
    if (std::memcmp(buf.data(), kSnapMagic, 8) != 0) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Bad snapshot magic");
    }
    r.Skip(8);

    uint32_t ver = 0;
    lsn_t snap_lsn = 0;
    if (!r.ReadU32(ver) || ver != kSnapVersion || !r.ReadU64(snap_lsn)) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Bad snapshot header");
    }

    ds.ResetAll();
    const auto pages_dir = snap_dir_ / "pages";
    const auto blobs_dir = snap_dir_ / "blobs";

    // 1. Load blobs
    uint32_t blob_count = 0;
    if (!r.ReadU32(blob_count)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated blob count");
    for (uint32_t i = 0; i < blob_count; ++i) {
        if (r.Remaining() < 36) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated blob entry");
        Sha256Digest hash{};
        std::memcpy(hash.data(), buf.data() + r.Offset(), 32);
        r.Skip(32);
        uint32_t refcnt = 0;
        if (!r.ReadU32(refcnt)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated blob refcount");

        const auto blob_path = blobs_dir / DigestToHex(hash);
        const int bfd = ::open(blob_path.c_str(), O_RDONLY | O_CLOEXEC);
        if (bfd < 0) return posix::IoError("open", blob_path, errno);
        posix::UniqueFd bufd(bfd);
        std::vector<uint8_t> bdata;
        if (auto br = posix::ReadWholeFile(bufd.Get(), bdata, blob_path); !br) {
            return std::unexpected(br.error());
        }
        if (Sha256Raw(bdata) != hash) {
            return MAKE_ERROR(ErrorCode::ChecksumMismatch, "Snapshot blob '{}' SHA-256 mismatch",
                              blob_path.string());
        }
        ds.MutableBlobs().InsertWithHash(hash, std::move(bdata), refcnt);
    }

    // 2. Load tables + 64 KiB pages straight into PagePool (skip index insertion -> bulk rebuild after WAL!)
    uint32_t table_count = 0;
    if (!r.ReadU32(table_count)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated table count");
    std::vector<uint8_t> page_raw;
    for (uint32_t ti = 0; ti < table_count; ++ti) {
        size_t off = r.Offset();
        auto schema_res = TableSchema::Decode(std::span<const uint8_t>(buf.data(), buf.size() - 4), off);
        if (!schema_res) return std::unexpected(schema_res.error());
        r.SetOffset(off);

        uint64_t next_ai = 1;
        uint32_t page_count = 0;
        if (!r.ReadU64(next_ai) || !r.ReadU32(page_count)) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated table page header");
        }

        auto tbl_res = ds.RestoreTableSchema(std::move(*schema_res));
        if (!tbl_res) return std::unexpected(tbl_res.error());
        Table* tbl = *tbl_res;
        tbl->SetNextAutoInc(next_ai);

        for (uint32_t pi = 0; pi < page_count; ++pi) {
            bool present = false;
            if (!r.ReadBool(present)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated page flag");
            if (!present) continue;

            if (r.Remaining() < 32) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated page hash");
            Sha256Digest hash{};
            std::memcpy(hash.data(), buf.data() + r.Offset(), 32);
            r.Skip(32);

            const auto page_path = pages_dir / DigestToHex(hash);
            const int pfd = ::open(page_path.c_str(), O_RDONLY | O_CLOEXEC);
            if (pfd < 0) return posix::IoError("open", page_path, errno);
            posix::UniqueFd pufd(pfd);
            page_raw.clear();
            if (auto pr = posix::ReadWholeFile(pufd.Get(), page_raw, page_path); !pr) {
                return std::unexpected(pr.error());
            }

            auto page = ds.Pool().Acquire(tbl->Schema().fixed_row_size);
            if (!Page::DeserializeFrom(page_raw, *page)) {
                return MAKE_ERROR(ErrorCode::CorruptedData, "Corrupt page file '{}'", page_path.string());
            }
            page->header.has_hash = 0;
            if (page->ContentHash() != hash) {
                return MAKE_ERROR(ErrorCode::ChecksumMismatch, "Snapshot page '{}' SHA-256 mismatch",
                                  page_path.string());
            }
            tbl->InstallRestoredPage(pi, std::move(page));
        }
    }

    // 3. Load persisted WASM modules
    RestoredSnapshot restored;
    restored.lsn = snap_lsn;
    uint32_t mod_count = 0;
    if (!r.ReadU32(mod_count)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated module count");
    constexpr size_t kMinModuleRecordBytes = 28; // u32 name_len + i64 version + u32 sha_len + i64 updated_at + u32 bytes_len
    if (static_cast<size_t>(mod_count) > r.Remaining() / kMinModuleRecordBytes) {
        return MAKE_ERROR(ErrorCode::CorruptedData,
                          "Module count {} exceeds remaining bytes {} in snapshot",
                          mod_count, r.Remaining());
    }
    restored.modules.reserve(mod_count);
    for (uint32_t i = 0; i < mod_count; ++i) {
        PersistedModuleRecord rec;
        std::string_view mname, msha;
        std::span<const uint8_t> mbytes;
        if (!r.ReadStringView(mname) || !r.ReadI64(rec.version) ||
            !r.ReadStringView(msha) || !r.ReadI64(rec.updated_at_us) ||
            !r.ReadBytesSpan(mbytes)) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated module record in snapshot");
        }
        rec.name = std::string(mname);
        rec.sha256 = std::string(msha);
        rec.wasm_bytes.assign(mbytes.begin(), mbytes.end());
        restored.modules.push_back(std::move(rec));
    }

    ds.SetCurrentLsn(snap_lsn);
    return restored;
}

Result<void> SnapshotManager::PruneOlderThan(lsn_t keep_lsn) {
    std::error_code ec;
    if (!std::filesystem::exists(snap_dir_, ec)) return {};

    std::filesystem::directory_iterator snap_it(snap_dir_, ec);
    if (ec) {
        return MAKE_ERROR(ErrorCode::IoError, "Failed to iterate snapshot dir '{}': {}",
                          snap_dir_.string(), ec.message());
    }

    std::vector<std::filesystem::path> manifests_to_remove;
    std::vector<std::filesystem::path> remaining_manifests;
    for (const auto& entry : snap_it) {
        std::error_code entry_ec;
        if (!entry.is_regular_file(entry_ec)) continue;
        const auto p = entry.path();
        if (p.extension() != ".snap") continue;
        try {
            const std::string stem = p.stem().string();
            size_t parsed = 0;
            const lsn_t lsn = std::stoull(stem, &parsed);
            if (parsed != stem.size()) continue;
            if (lsn < keep_lsn) {
                manifests_to_remove.push_back(p);
            } else {
                remaining_manifests.push_back(p);
            }
        } catch (...) {
            continue;
        }
    }

    bool removed_any_manifest = false;
    for (const auto& p : manifests_to_remove) {
        std::error_code rem_ec;
        if (std::filesystem::remove(p, rem_ec) && !rem_ec) {
            removed_any_manifest = true;
        }
    }
    if (removed_any_manifest) {
        (void)posix::SyncDirectory(snap_dir_);
    }

    // Safety guard: never sweep pages/blobs if no .snap manifests remain.
    if (remaining_manifests.empty()) {
        return {};
    }

    // Parse all remaining manifests for live page/blob references before deleting anything.
    std::unordered_set<std::string> live_pages;
    std::unordered_set<std::string> live_blobs;
    for (const auto& manifest_path : remaining_manifests) {
        if (auto r = CollectManifestLiveRefs(manifest_path, live_pages, live_blobs); !r) {
            return r;
        }
    }

    const auto sweep_orphans = [](const std::filesystem::path& dir,
                                  const std::unordered_set<std::string>& live_set) {
        std::error_code dir_ec;
        if (!std::filesystem::exists(dir, dir_ec)) return;
        std::filesystem::directory_iterator it(dir, dir_ec);
        if (dir_ec) return;

        std::vector<std::filesystem::path> to_remove;
        for (const auto& entry : it) {
            std::error_code entry_ec;
            if (!entry.is_regular_file(entry_ec)) continue;
            const auto p = entry.path();
            if (p.extension() == ".tmp") continue;
            if (!live_set.contains(p.filename().string())) {
                to_remove.push_back(p);
            }
        }
        for (const auto& p : to_remove) {
            std::error_code rem_ec;
            std::filesystem::remove(p, rem_ec);
        }
    };

    sweep_orphans(snap_dir_ / "pages", live_pages);
    sweep_orphans(snap_dir_ / "blobs", live_blobs);
    return {};
}

} // namespace database
