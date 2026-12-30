#include "storage/durability.hpp"
#include "storage/fault_injection.hpp"
#include "storage/snapshot_manager.hpp"
#include "storage/wal_manager.hpp"
#include "storage/wal_reader.hpp"
#include "store/datastore.hpp"
#include "store/wbin.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace database;

namespace {

#define REQUIRE(cond)                                                                                \
    do {                                                                                             \
        if (!(cond)) {                                                                               \
            std::cerr << "[fault_injection] FAIL at " << __FILE__ << ":" << __LINE__ << ": " #cond   \
                      << "\n";                                                                       \
            std::abort();                                                                            \
        }                                                                                            \
    } while (false)

constexpr uint64_t kDefaultSeed = 0x5748534B46495431ULL;
constexpr uint64_t kDefaultIterations = 25;

struct RowValue {
    uint64_t val{0};
    std::string tag{};

    bool operator==(const RowValue& other) const = default;
};

using Model = std::map<uint64_t, RowValue>;

class TempDir {
public:
    explicit TempDir(std::string_view tag) {
        static std::atomic<uint64_t> seq{0};
        const uint64_t id = seq.fetch_add(1, std::memory_order_relaxed);
        path_ = std::filesystem::temp_directory_path() /
                ("whiskdb_fault_inj_" + std::string(tag) + "_" + std::to_string(::getpid()) + "_" +
                 std::to_string(id));
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_, ec);
        REQUIRE(!ec);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::filesystem::path& Path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

std::vector<uint8_t> EncodeItem(uint64_t id, uint64_t val, const std::string& tag) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU64(id);
    w.WriteU64(val);
    w.WriteString(tag);
    return buf;
}

std::optional<uint64_t> ParseU64(std::string_view s) {
    if (s.empty()) return std::nullopt;
    uint64_t v = 0;
    const char* begin = s.data();
    const char* end = s.data() + s.size();
    const auto res = std::from_chars(begin, end, v);
    if (res.ec != std::errc{} || res.ptr != end) {
        return std::nullopt;
    }
    return v;
}

Result<TableId> CreateItemsTable(Datastore& ds, WalManager& wal) {
    ds.BeginTx();
    auto tid_res = ds.CreateTable("items", {
        ColumnDef{"id", ColumnType::U64, false, true, false},
        ColumnDef{"val", ColumnType::U64, false, false, false},
        ColumnDef{"tag", ColumnType::String, false, false, false},
    });
    if (!tid_res) {
        ds.RollbackTx();
        return tid_res;
    }
    auto diff = ds.CommitTx(true);
    if (!diff) return std::unexpected(diff.error());
    if (auto wr = wal.AppendTxDiff(*diff); !wr) return std::unexpected(wr.error());
    if (auto dr = wal.WaitDurable(diff->lsn); !dr) return std::unexpected(dr.error());
    return *tid_res;
}

Result<WalScanStats> RecoverDatastore(const std::filesystem::path& dir, Datastore& ds) {
    SnapshotManager snaps(dir);
    auto restored = snaps.LoadLatestSnapshot(ds);
    if (!restored) return std::unexpected(restored.error());
    lsn_t recovered_lsn = restored->has_value() ? (*restored)->lsn : 0;

    auto scan = WalReader::ReplayAfter(dir, recovered_lsn, [&](const WalRecord& rec) -> Result<void> {
        if (rec.lsn > recovered_lsn) recovered_lsn = rec.lsn;
        if (rec.type == WalRecordType::TxDiff) {
            auto diff = TxDiff::Decode(rec.payload);
            if (!diff) return std::unexpected(diff.error());
            return ds.ReplayTxDiff(*diff, false);
        }
        return {};
    });
    if (!scan) return std::unexpected(scan.error());
    if (scan->max_lsn > recovered_lsn) recovered_lsn = scan->max_lsn;
    ds.SetCurrentLsn(recovered_lsn);
    if (auto rb = ds.RebuildAllIndexes(); !rb) return std::unexpected(rb.error());
    return *scan;
}

bool DatastoreMatchesModel(Datastore& ds, TableId tid, const Model& model,
                           const std::vector<uint64_t>& absent_keys = {}) {
    const Table* tbl = ds.GetTable(tid);
    if (!tbl) return false;
    if (ds.TableRowCount(tid) != model.size()) return false;

    std::vector<uint8_t> buf(4096);
    for (const auto& [id, expected] : model) {
        const size_t n = ds.GetRowByPkU64(tid, id, buf.data(), buf.size());
        if (n == 0) return false;
        auto vals = DecodeWbinRowToValues(tbl->Schema(), std::span<const uint8_t>(buf.data(), n));
        if (!vals || vals->size() != 3) return false;
        if (std::get<uint64_t>((*vals)[0]) != id) return false;
        if (std::get<uint64_t>((*vals)[1]) != expected.val) return false;
        if (std::get<std::string>((*vals)[2]) != expected.tag) return false;
    }
    for (uint64_t k : absent_keys) {
        if (model.contains(k)) continue;
        if (ds.GetRowByPkU64(tid, k, buf.data(), buf.size()) != 0) return false;
    }
    return true;
}

std::string MakeTag(std::mt19937_64& rng, uint64_t id, uint64_t seq) {
    // 15% chance of spilled blob (> 992 bytes) to exercise blob store + snapshot blobs
    if ((rng() % 20) < 3) {
        const char ch = static_cast<char>('A' + (seq % 26));
        const size_t len = 1200 + static_cast<size_t>(rng() % 800);
        return std::string(len, ch) + "_" + std::to_string(id);
    }
    return "tag_" + std::to_string(id) + "_" + std::to_string(seq);
}

// ---------------------------------------------------------------------------
// (a) Torn WAL frame truncation & recovery (works with or without fault macro)
// ---------------------------------------------------------------------------
void TestTornWalFrameTruncationAndRecovery(std::mt19937_64& rng, uint64_t iterations) {
    const uint64_t runs = std::max<uint64_t>(1, iterations);
    for (uint64_t iter = 0; iter < runs; ++iter) {
        TempDir dir("torn_wal");
        Model durable_model;
        std::vector<uint64_t> deleted_keys;
        TableId tid = kInvalidTableId;
        size_t valid_wal_size = 0;
        std::filesystem::path seg_path;

        {
            Datastore ds;
            auto wal_res = WalManager::Open(dir.Path(), 0, WalOptions{.mode = DurabilityMode::Strict});
            REQUIRE(wal_res.has_value());
            auto& wal = **wal_res;

            auto tid_res = CreateItemsTable(ds, wal);
            REQUIRE(tid_res.has_value());
            tid = *tid_res;
            const IndexId pk = *ds.GetTable(tid)->Schema().primary_key_index;

            // Commit 2..4 durable transactions
            const uint64_t tx_count = 2 + (rng() % 3);
            uint64_t next_id = 1;
            for (uint64_t t = 0; t < tx_count; ++t) {
                ds.BeginTx();
                const uint64_t ops = 1 + (rng() % 4);
                for (uint64_t op = 0; op < ops; ++op) {
                    const uint64_t id = next_id++;
                    const uint64_t val = rng() % 100'000;
                    const std::string tag = MakeTag(rng, id, iter * 100 + t * 10 + op);
                    REQUIRE(ds.InsertRow(tid, EncodeItem(id, val, tag)).has_value());
                    durable_model[id] = RowValue{val, tag};
                }
                if (!durable_model.empty() && (rng() % 3) == 0) {
                    const uint64_t del_id = durable_model.begin()->first;
                    auto del_r = ds.DeleteByIndexPoint(tid, pk, KeyView::FromU64(del_id));
                    REQUIRE(del_r.has_value() && *del_r == 1);
                    durable_model.erase(del_id);
                    deleted_keys.push_back(del_id);
                }
                auto diff = ds.CommitTx(true);
                REQUIRE(diff.has_value());
                REQUIRE(wal.AppendTxDiff(*diff).has_value());
                REQUIRE(wal.WaitDurable(diff->lsn).has_value());
            }

            auto segs = WalReader::ListSegments(dir.Path() / "wal");
            REQUIRE(!segs.empty());
            seg_path = segs.back().second;
            valid_wal_size = std::filesystem::file_size(seg_path);
            REQUIRE(valid_wal_size > kWalSegmentHeaderSize);

            // Commit one extra tail transaction whose bytes we will partially truncate
            ds.BeginTx();
            const uint64_t tail_id = 900'000 + iter;
            REQUIRE(ds.InsertRow(tid, EncodeItem(tail_id, 4242, MakeTag(rng, tail_id, 999))).has_value());
            auto tail_diff = ds.CommitTx(true);
            REQUIRE(tail_diff.has_value());
            REQUIRE(wal.AppendTxDiff(*tail_diff).has_value());
            REQUIRE(wal.WaitDurable(tail_diff->lsn).has_value());
            deleted_keys.push_back(tail_id);
        }

        const size_t full_wal_size = std::filesystem::file_size(seg_path);
        REQUIRE(full_wal_size > valid_wal_size + 1);

        // Truncate at a random byte offset inside the tail frame (header, payload, or CRC)
        const size_t tail_span = full_wal_size - valid_wal_size;
        const size_t cut_delta = 1 + static_cast<size_t>(rng() % (tail_span - 1));
        const size_t cut_size = valid_wal_size + cut_delta;
        std::filesystem::resize_file(seg_path, cut_size);

        // Recover and verify exact match with durable_model
        {
            Datastore ds2;
            auto scan = RecoverDatastore(dir.Path(), ds2);
            REQUIRE(scan.has_value());
            REQUIRE(scan->truncated_tail);
            REQUIRE(std::filesystem::file_size(seg_path) == valid_wal_size);
            REQUIRE(DatastoreMatchesModel(ds2, tid, durable_model, deleted_keys));

            // Verify WAL remains cleanly appendable after torn-tail truncation
            auto wal2 = WalManager::Open(dir.Path(), ds2.CurrentLsn(), WalOptions{.mode = DurabilityMode::Strict});
            REQUIRE(wal2.has_value());
            const uint64_t post_id = 500'000 + iter;
            const std::string post_tag = "post_recover_" + std::to_string(iter);
            ds2.BeginTx();
            REQUIRE(ds2.InsertRow(tid, EncodeItem(post_id, 777, post_tag)).has_value());
            auto d_post = ds2.CommitTx(true);
            REQUIRE(d_post.has_value());
            REQUIRE((*wal2)->AppendTxDiff(*d_post).has_value());
            REQUIRE((*wal2)->WaitDurable(d_post->lsn).has_value());
            durable_model[post_id] = RowValue{777, post_tag};
        }

        {
            Datastore ds3;
            auto scan3 = RecoverDatastore(dir.Path(), ds3);
            REQUIRE(scan3.has_value());
            REQUIRE(!scan3->truncated_tail);
            REQUIRE(DatastoreMatchesModel(ds3, tid, durable_model, deleted_keys));
        }
    }
}

#ifdef WHISKDB_FAULT_INJECTION

// ---------------------------------------------------------------------------
// (b1) Benign short writes are retried cleanly by WriteAll
// ---------------------------------------------------------------------------
void TestShortWriteRetrySucceeds() {
    posix::fault::ScopedFaultReset guard;
    TempDir dir("short_write_ok");
    Model expected;
    TableId tid = kInvalidTableId;

    // Force every WAL write > 1 byte to proceed in 7-byte chunks (benign short writes)
    posix::fault::Controller::Instance().ArmShortWrite(".wlog", 7, 0, 0, false);

    {
        Datastore ds;
        auto wal_res = WalManager::Open(dir.Path(), 0, WalOptions{.mode = DurabilityMode::Strict});
        REQUIRE(wal_res.has_value());
        auto& wal = **wal_res;

        auto tid_res = CreateItemsTable(ds, wal);
        REQUIRE(tid_res.has_value());
        tid = *tid_res;

        ds.BeginTx();
        for (uint64_t i = 1; i <= 10; ++i) {
            std::string tag = (i == 5) ? std::string(1500, 'S') : ("short_" + std::to_string(i));
            REQUIRE(ds.InsertRow(tid, EncodeItem(i, i * 100, tag)).has_value());
            expected[i] = RowValue{i * 100, tag};
        }
        auto diff = ds.CommitTx(true);
        REQUIRE(diff.has_value());
        REQUIRE(wal.AppendTxDiff(*diff).has_value());
        REQUIRE(wal.WaitDurable(diff->lsn).has_value());
    }

    const auto counters = posix::fault::Controller::Instance().Counters();
    REQUIRE(counters.short_writes > 5);
    REQUIRE(counters.write_eio == 0);
    REQUIRE(counters.write_enospc == 0);
    posix::fault::Controller::Instance().Clear();

    Datastore ds2;
    auto scan = RecoverDatastore(dir.Path(), ds2);
    REQUIRE(scan.has_value());
    REQUIRE(!scan->truncated_tail);
    REQUIRE(DatastoreMatchesModel(ds2, tid, expected));
}

// ---------------------------------------------------------------------------
// (b2) Torn write + EIO / ENOSPC returns error and recovers prior durable state
// ---------------------------------------------------------------------------
void TestTornWriteWithErrorRecovers(int follow_up_errno) {
    posix::fault::ScopedFaultReset guard;
    TempDir dir(follow_up_errno == EIO ? "torn_eio" : "torn_enospc");
    Model durable_model;
    TableId tid = kInvalidTableId;

    {
        Datastore ds;
        auto wal_res = WalManager::Open(dir.Path(), 0, WalOptions{.mode = DurabilityMode::Strict});
        REQUIRE(wal_res.has_value());
        auto& wal = **wal_res;

        auto tid_res = CreateItemsTable(ds, wal);
        REQUIRE(tid_res.has_value());
        tid = *tid_res;

        // Commit durable baseline
        ds.BeginTx();
        for (uint64_t i = 1; i <= 5; ++i) {
            std::string tag = "base_" + std::to_string(i);
            REQUIRE(ds.InsertRow(tid, EncodeItem(i, i * 10, tag)).has_value());
            durable_model[i] = RowValue{i * 10, tag};
        }
        auto d1 = ds.CommitTx(true);
        REQUIRE(d1.has_value());
        REQUIRE(wal.AppendTxDiff(*d1).has_value());
        REQUIRE(wal.WaitDurable(d1->lsn).has_value());

        // Inject torn write (11 bytes written, then follow_up_errno) on next .wlog write
        posix::fault::Controller::Instance().ArmShortWrite(".wlog", 11, follow_up_errno, 0, true);

        ds.BeginTx();
        REQUIRE(ds.InsertRow(tid, EncodeItem(999, 9999, "torn_uncommitted")).has_value());
        auto d2 = ds.CommitTx(true);
        REQUIRE(d2.has_value());
        REQUIRE(wal.AppendTxDiff(*d2).has_value());
        auto wait_r = wal.WaitDurable(d2->lsn);
        REQUIRE(!wait_r.has_value());
        REQUIRE(wait_r.error().Code() == ErrorCode::IoError);
    }

    const auto counters = posix::fault::Controller::Instance().Counters();
    REQUIRE(counters.short_writes == 1);
    if (follow_up_errno == EIO) {
        REQUIRE(counters.write_eio == 1);
    } else {
        REQUIRE(counters.write_enospc == 1);
    }
    posix::fault::Controller::Instance().Clear();

    Datastore ds2;
    auto scan = RecoverDatastore(dir.Path(), ds2);
    REQUIRE(scan.has_value());
    REQUIRE(scan->truncated_tail);
    REQUIRE(DatastoreMatchesModel(ds2, tid, durable_model, {999}));
}

// ---------------------------------------------------------------------------
// (b3) Direct WriteEio / WriteEnospc with path filter and countdown
// ---------------------------------------------------------------------------
void TestWriteEioEnospcWithCountdown() {
    posix::fault::ScopedFaultReset guard;
    TempDir dir("write_countdown");
    Model durable_model;
    TableId tid = kInvalidTableId;

    {
        Datastore ds;
        auto wal_res = WalManager::Open(dir.Path(), 0, WalOptions{.mode = DurabilityMode::Strict});
        REQUIRE(wal_res.has_value());
        auto& wal = **wal_res;

        auto tid_res = CreateItemsTable(ds, wal);
        REQUIRE(tid_res.has_value());
        tid = *tid_res;

        // Arm WriteEnospc with countdown=2 on ".wlog": 2 writes succeed, 3rd fails
        posix::fault::Controller::Instance().ArmWriteEnospc(".wlog", 2, true);

        for (uint64_t i = 1; i <= 2; ++i) {
            ds.BeginTx();
            const std::string tag = "ok_" + std::to_string(i);
            REQUIRE(ds.InsertRow(tid, EncodeItem(i, i, tag)).has_value());
            auto d = ds.CommitTx(true);
            REQUIRE(d.has_value());
            REQUIRE(wal.AppendTxDiff(*d).has_value());
            REQUIRE(wal.WaitDurable(d->lsn).has_value());
            durable_model[i] = RowValue{i, tag};
        }
        REQUIRE(posix::fault::Controller::Instance().Counters().write_enospc == 0);

        // 3rd matching write must fail with ENOSPC
        ds.BeginTx();
        REQUIRE(ds.InsertRow(tid, EncodeItem(3, 3, "enospc_fail")).has_value());
        auto d3 = ds.CommitTx(true);
        REQUIRE(d3.has_value());
        REQUIRE(wal.AppendTxDiff(*d3).has_value());
        auto w3 = wal.WaitDurable(d3->lsn);
        REQUIRE(!w3.has_value());
        REQUIRE(w3.error().Code() == ErrorCode::IoError);
        REQUIRE(posix::fault::Controller::Instance().Counters().write_enospc == 1);
    }

    posix::fault::Controller::Instance().Clear();
    Datastore ds2;
    auto scan = RecoverDatastore(dir.Path(), ds2);
    REQUIRE(scan.has_value());
    REQUIRE(!scan->truncated_tail);
    REQUIRE(DatastoreMatchesModel(ds2, tid, durable_model, {3}));
}

// ---------------------------------------------------------------------------
// (b4) DataSyncFail (WAL + Snapshot) and SyncDirFail
// ---------------------------------------------------------------------------
void TestDataSyncAndSyncDirFailures() {
    // Part 1: WAL fdatasync failure returns error and preserves prior durable state
    {
        posix::fault::ScopedFaultReset guard;
        TempDir dir("datasync_wal");
        Model durable_model;
        TableId tid = kInvalidTableId;

        {
            Datastore ds;
            auto wal_res = WalManager::Open(dir.Path(), 0, WalOptions{.mode = DurabilityMode::Strict});
            REQUIRE(wal_res.has_value());
            auto& wal = **wal_res;

            auto tid_res = CreateItemsTable(ds, wal);
            REQUIRE(tid_res.has_value());
            tid = *tid_res;

            ds.BeginTx();
            REQUIRE(ds.InsertRow(tid, EncodeItem(1, 100, "durable_1")).has_value());
            REQUIRE(ds.InsertRow(tid, EncodeItem(2, 200, "durable_2")).has_value());
            auto d1 = ds.CommitTx(true);
            REQUIRE(d1.has_value());
            REQUIRE(wal.AppendTxDiff(*d1).has_value());
            REQUIRE(wal.WaitDurable(d1->lsn).has_value());
            durable_model[1] = RowValue{100, "durable_1"};
            durable_model[2] = RowValue{200, "durable_2"};

            posix::fault::Controller::Instance().ArmDataSyncFail(".wlog", 0, true);

            ds.BeginTx();
            REQUIRE(ds.InsertRow(tid, EncodeItem(3, 300, "sync_failed")).has_value());
            auto d2 = ds.CommitTx(true);
            REQUIRE(d2.has_value());
            REQUIRE(wal.AppendTxDiff(*d2).has_value());
            auto w2 = wal.WaitDurable(d2->lsn);
            REQUIRE(!w2.has_value());
            REQUIRE(w2.error().Code() == ErrorCode::IoError);
            REQUIRE(posix::fault::Controller::Instance().Counters().data_sync_fail == 1);
        }

        posix::fault::Controller::Instance().Clear();
        Datastore ds2;
        auto scan = RecoverDatastore(dir.Path(), ds2);
        REQUIRE(scan.has_value());

        // Prior durable rows (1 and 2) MUST be preserved intact.
        // Row 3 was written before fdatasync failed, so it may or may not be present in page cache.
        Model with_row3 = durable_model;
        with_row3[3] = RowValue{300, "sync_failed"};
        REQUIRE(DatastoreMatchesModel(ds2, tid, durable_model) ||
                DatastoreMatchesModel(ds2, tid, with_row3));
    }

    // Part 2: Snapshot manifest fdatasync failure + SyncDirFail
    {
        posix::fault::ScopedFaultReset guard;
        TempDir dir("datasync_snap");
        Model durable_model;
        TableId tid = kInvalidTableId;

        {
            Datastore ds;
            auto wal_res = WalManager::Open(dir.Path(), 0, WalOptions{.mode = DurabilityMode::Strict});
            REQUIRE(wal_res.has_value());
            auto& wal = **wal_res;

            auto tid_res = CreateItemsTable(ds, wal);
            REQUIRE(tid_res.has_value());
            tid = *tid_res;

            ds.BeginTx();
            REQUIRE(ds.InsertRow(tid, EncodeItem(10, 1010, "snap_durable")).has_value());
            auto d1 = ds.CommitTx(true);
            REQUIRE(d1.has_value());
            REQUIRE(wal.AppendTxDiff(*d1).has_value());
            REQUIRE(wal.WaitDurable(d1->lsn).has_value());
            durable_model[10] = RowValue{1010, "snap_durable"};

            // Fail fdatasync on the snapshot manifest .snap.tmp -> SaveSnapshot must fail before rename
            posix::fault::Controller::Instance().ArmDataSyncFail(".snap.tmp", 0, true);
            SnapshotManager snaps(dir.Path());
            auto snap_r = snaps.SaveSnapshot(ds, {});
            REQUIRE(!snap_r.has_value());
            REQUIRE(snap_r.error().Code() == ErrorCode::IoError);
            REQUIRE(posix::fault::Controller::Instance().Counters().data_sync_fail == 1);
            REQUIRE(!snaps.LatestSnapshotLsn().has_value());

            // Also verify SyncDirFail fires on snapshot directory fsync
            posix::fault::Controller::Instance().ArmSyncDirFail("snapshots", 0, true);
            auto snap_r2 = snaps.SaveSnapshot(ds, {});
            REQUIRE(snap_r2.has_value());
            REQUIRE(posix::fault::Controller::Instance().Counters().sync_dir_fail == 1);
        }

        posix::fault::Controller::Instance().Clear();
        Datastore ds2;
        auto scan = RecoverDatastore(dir.Path(), ds2);
        REQUIRE(scan.has_value());
        REQUIRE(DatastoreMatchesModel(ds2, tid, durable_model));
    }
}

// ---------------------------------------------------------------------------
// (b5) Randomized seeded loop: mutations + snapshots + injected faults + reopen
// ---------------------------------------------------------------------------
void TestRandomizedSeededCrashRecoveryLoop(std::mt19937_64& rng, uint64_t iterations) {
    posix::fault::ScopedFaultReset guard;
    TempDir dir("seeded_loop");
    Model durable_model;
    std::vector<uint64_t> known_deleted;
    TableId tid = kInvalidTableId;
    uint64_t next_id = 1;
    uint64_t tag_seq = 1;

    // Initial schema setup
    {
        Datastore ds;
        auto wal_res = WalManager::Open(dir.Path(), 0, WalOptions{.mode = DurabilityMode::Strict});
        REQUIRE(wal_res.has_value());
        auto tid_res = CreateItemsTable(ds, **wal_res);
        REQUIRE(tid_res.has_value());
        tid = *tid_res;
    }

    auto apply_random_mutation = [&](Datastore& ds, Model& target_model) {
        const IndexId pk = *ds.GetTable(tid)->Schema().primary_key_index;
        const uint64_t choice = rng() % 10;
        if (target_model.empty() || choice < 5) {
            // Insert
            const uint64_t id = next_id++;
            const uint64_t val = rng() % 1'000'000;
            const std::string tag = MakeTag(rng, id, tag_seq++);
            REQUIRE(ds.InsertRow(tid, EncodeItem(id, val, tag)).has_value());
            target_model[id] = RowValue{val, tag};
        } else if (choice < 8) {
            // Update random existing key
            auto it = target_model.begin();
            std::advance(it, static_cast<std::ptrdiff_t>(rng() % target_model.size()));
            const uint64_t id = it->first;
            const uint64_t val = rng() % 1'000'000;
            const std::string tag = MakeTag(rng, id, tag_seq++);
            auto upd = ds.UpdateByUniqueIndex(tid, pk, EncodeItem(id, val, tag));
            REQUIRE(upd.has_value() && *upd);
            it->second = RowValue{val, tag};
        } else {
            // Delete random existing key
            auto it = target_model.begin();
            std::advance(it, static_cast<std::ptrdiff_t>(rng() % target_model.size()));
            const uint64_t id = it->first;
            auto del = ds.DeleteByIndexPoint(tid, pk, KeyView::FromU64(id));
            REQUIRE(del.has_value() && *del == 1);
            target_model.erase(it);
            known_deleted.push_back(id);
        }
    };

    uint64_t total_faults_injected = 0;
    const uint64_t runs = std::max<uint64_t>(1, iterations);

    for (uint64_t iter = 0; iter < runs; ++iter) {
        std::optional<Model> uncertain_model;
        {
            Datastore ds;
            auto scan = RecoverDatastore(dir.Path(), ds);
            REQUIRE(scan.has_value());
            REQUIRE(DatastoreMatchesModel(ds, tid, durable_model, known_deleted));

            auto wal_res = WalManager::Open(dir.Path(), ds.CurrentLsn(),
                                            WalOptions{.mode = DurabilityMode::Strict});
            REQUIRE(wal_res.has_value());
            auto& wal = **wal_res;

            // Apply 2..5 durable transactions
            const uint64_t tx_ops = 2 + (rng() % 4);
            for (uint64_t t = 0; t < tx_ops; ++t) {
                ds.BeginTx();
                apply_random_mutation(ds, durable_model);
                auto diff = ds.CommitTx(true);
                REQUIRE(diff.has_value());
                REQUIRE(wal.AppendTxDiff(*diff).has_value());
                REQUIRE(wal.WaitDurable(diff->lsn).has_value());
            }

            // Periodically take a clean snapshot + prune
            if ((iter % 3) == 0) {
                REQUIRE(wal.FlushAndSync().has_value());
                SnapshotManager snaps(dir.Path());
                auto snap_lsn = snaps.SaveSnapshot(ds, {});
                REQUIRE(snap_lsn.has_value());
                REQUIRE(wal.PruneUpTo(*snap_lsn).has_value());
                REQUIRE(snaps.PruneOlderThan(*snap_lsn).has_value());
            }

            // Inject a seeded fault for this iteration
            auto& ctrl = posix::fault::Controller::Instance();
            const uint64_t before_total = ctrl.Counters().Total();
            const uint64_t fault_mode = rng() % 7;

            if (fault_mode == 0 || fault_mode == 1) {
                // Torn WAL write + EIO or ENOSPC
                const int err = (fault_mode == 0) ? EIO : ENOSPC;
                const size_t prefix_len = 1 + static_cast<size_t>(rng() % 24);
                ctrl.ArmShortWrite(".wlog", prefix_len, err, 0, true);

                Model discarded = durable_model;
                ds.BeginTx();
                apply_random_mutation(ds, discarded);
                auto diff = ds.CommitTx(true);
                REQUIRE(diff.has_value());
                REQUIRE(wal.AppendTxDiff(*diff).has_value());
                auto w = wal.WaitDurable(diff->lsn);
                REQUIRE(!w.has_value());
                REQUIRE(w.error().Code() == ErrorCode::IoError);
            } else if (fault_mode == 2 || fault_mode == 3) {
                // Pre-write WriteEio or WriteEnospc on WAL
                if (fault_mode == 2) {
                    ctrl.ArmWriteEio(".wlog", 0, true);
                } else {
                    ctrl.ArmWriteEnospc(".wlog", 0, true);
                }

                Model discarded = durable_model;
                ds.BeginTx();
                apply_random_mutation(ds, discarded);
                auto diff = ds.CommitTx(true);
                REQUIRE(diff.has_value());
                REQUIRE(wal.AppendTxDiff(*diff).has_value());
                auto w = wal.WaitDurable(diff->lsn);
                REQUIRE(!w.has_value());
                REQUIRE(w.error().Code() == ErrorCode::IoError);
            } else if (fault_mode == 4) {
                // WAL fdatasync failure (returns error; frame may or may not have landed in OS cache)
                ctrl.ArmDataSyncFail(".wlog", 0, true);

                Model maybe_persisted = durable_model;
                ds.BeginTx();
                apply_random_mutation(ds, maybe_persisted);
                auto diff = ds.CommitTx(true);
                REQUIRE(diff.has_value());
                REQUIRE(wal.AppendTxDiff(*diff).has_value());
                auto w = wal.WaitDurable(diff->lsn);
                REQUIRE(!w.has_value());
                REQUIRE(w.error().Code() == ErrorCode::IoError);
                uncertain_model = std::move(maybe_persisted);
            } else if (fault_mode == 5) {
                // Snapshot write or fdatasync failure on .snap.tmp
                if ((rng() % 2) == 0) {
                    ctrl.ArmWriteEio(".snap.tmp", 0, true);
                } else {
                    ctrl.ArmDataSyncFail(".snap.tmp", 0, true);
                }
                SnapshotManager snaps(dir.Path());
                auto snap_r = snaps.SaveSnapshot(ds, {});
                REQUIRE(!snap_r.has_value());
                REQUIRE(snap_r.error().Code() == ErrorCode::IoError);
            } else {
                // Benign short write on WAL: must retry and succeed cleanly
                const size_t chunk = 1 + static_cast<size_t>(rng() % 19);
                ctrl.ArmShortWrite(".wlog", chunk, 0, 0, true);

                ds.BeginTx();
                apply_random_mutation(ds, durable_model);
                auto diff = ds.CommitTx(true);
                REQUIRE(diff.has_value());
                REQUIRE(wal.AppendTxDiff(*diff).has_value());
                REQUIRE(wal.WaitDurable(diff->lsn).has_value());
            }

            const uint64_t after_total = ctrl.Counters().Total();
            REQUIRE(after_total > before_total);
            total_faults_injected += (after_total - before_total);
            ctrl.Clear();
        }

        // Reopen into fresh Datastore and verify recovered state against reference model
        {
            Datastore ds_check;
            auto scan = RecoverDatastore(dir.Path(), ds_check);
            REQUIRE(scan.has_value());
            if (uncertain_model.has_value()) {
                if (DatastoreMatchesModel(ds_check, tid, *uncertain_model)) {
                    durable_model = std::move(*uncertain_model);
                } else {
                    REQUIRE(DatastoreMatchesModel(ds_check, tid, durable_model));
                }
            } else {
                REQUIRE(DatastoreMatchesModel(ds_check, tid, durable_model, known_deleted));
            }
        }
    }

    REQUIRE(total_faults_injected >= runs);
}

#endif // WHISKDB_FAULT_INJECTION

} // namespace

int main(int argc, char** argv) {
    uint64_t seed = kDefaultSeed;
    uint64_t iterations = kDefaultIterations;

    if (const char* env_seed = std::getenv("WHISKDB_FAULT_SEED")) {
        if (auto parsed = ParseU64(env_seed)) {
            seed = *parsed;
        }
    }
    if (const char* env_iters = std::getenv("WHISKDB_FAULT_ITERATIONS")) {
        if (auto parsed = ParseU64(env_iters); parsed && *parsed > 0) {
            iterations = *parsed;
        }
    }

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg.starts_with("--seed=")) {
            if (auto parsed = ParseU64(arg.substr(7))) {
                seed = *parsed;
            }
        } else if (arg == "--seed" && i + 1 < argc) {
            if (auto parsed = ParseU64(argv[++i])) {
                seed = *parsed;
            }
        } else if (arg.starts_with("--iterations=")) {
            if (auto parsed = ParseU64(arg.substr(13)); parsed && *parsed > 0) {
                iterations = *parsed;
            }
        } else if (arg == "--iterations" && i + 1 < argc) {
            if (auto parsed = ParseU64(argv[++i]); parsed && *parsed > 0) {
                iterations = *parsed;
            }
        }
    }

    std::cout << "[fault_injection] seed=" << seed << " iterations=" << iterations
              << " fault_injection=" << (posix::fault::Controller::IsEnabled() ? "enabled" : "disabled")
              << "\n";

    std::mt19937_64 rng(seed);
    TestTornWalFrameTruncationAndRecovery(rng, iterations);

#ifdef WHISKDB_FAULT_INJECTION
    TestShortWriteRetrySucceeds();
    TestTornWriteWithErrorRecovers(EIO);
    TestTornWriteWithErrorRecovers(ENOSPC);
    TestWriteEioEnospcWithCountdown();
    TestDataSyncAndSyncDirFailures();
    TestRandomizedSeededCrashRecoveryLoop(rng, iterations);
#endif

    std::cout << "All test_fault_injection tests passed!\n";
    return 0;
}
