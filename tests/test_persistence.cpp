#include "storage/durability.hpp"
#include "storage/snapshot_manager.hpp"
#include "storage/wal_manager.hpp"
#include "storage/wal_reader.hpp"
#include "store/datastore.hpp"
#include "store/wbin.hpp"

#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

using namespace database;

namespace {

std::vector<uint8_t> EncodeItem(uint64_t id, uint64_t val, const std::string& tag) {
    std::vector<uint8_t> buf;
    WbinWriter w(buf);
    w.WriteU64(id);
    w.WriteU64(val);
    w.WriteString(tag);
    return buf;
}

void TestDurabilityParsing() {
    assert(*ParseDurabilityMode("strict") == DurabilityMode::Strict);
    assert(*ParseDurabilityMode("sync") == DurabilityMode::Strict);
    assert(*ParseDurabilityMode("relaxed") == DurabilityMode::Relaxed);
    assert(*ParseDurabilityMode("async") == DurabilityMode::Relaxed);
    assert(*ParseDurabilityMode("ephemeral") == DurabilityMode::Ephemeral);
    assert(*ParseDurabilityMode("memory_only") == DurabilityMode::Ephemeral);
    assert(!ParseDurabilityMode("group_commit").has_value());
}

void TestEphemeralZeroDisk() {
    const auto dir = std::filesystem::temp_directory_path() / "whiskdb_v2_ephemeral_test";
    std::filesystem::remove_all(dir);

    auto wal_res = WalManager::Open(dir, 0, WalOptions{.mode = DurabilityMode::Ephemeral});
    assert(wal_res.has_value());
    TxDiff d;
    d.lsn = 1;
    assert((*wal_res)->AppendTxDiff(d).has_value());
    assert((*wal_res)->WaitDurable(1).has_value());
    assert(!std::filesystem::exists(dir)); // Zero files created!
}

void TestStrictWalAndIncrementalSnapshotRecovery() {
    const auto dir = std::filesystem::temp_directory_path() / "whiskdb_v2_persist_test";
    std::filesystem::remove_all(dir);

    TableId tid = kInvalidTableId;
    {
        Datastore ds;
        auto wal_res = WalManager::Open(dir, 0, WalOptions{.mode = DurabilityMode::Strict});
        assert(wal_res.has_value());
        auto& wal = **wal_res;

        // Tx 1: Create table + insert 100 rows (including 1 spilled blob > 992B)
        ds.BeginTx();
        auto tid_r = ds.CreateTable("items", {
            ColumnDef{"id", ColumnType::U64, false, true, false},
            ColumnDef{"val", ColumnType::U64, false, false, false},
            ColumnDef{"tag", ColumnType::String, false, false, false},
        });
        assert(tid_r.has_value());
        tid = *tid_r;
        for (uint64_t i = 0; i < 100; ++i) {
            std::string tag = (i == 50) ? std::string(2048, 'X') : ("tag_" + std::to_string(i));
            assert(ds.InsertRow(tid, EncodeItem(i, i * 10, tag)).has_value());
        }
        auto d1 = ds.CommitTx(true);
        assert(d1.has_value());
        assert(wal.AppendTxDiff(*d1).has_value());
        assert(wal.WaitDurable(d1->lsn).has_value());
        assert(wal.DurableLsn() >= d1->lsn);

        // Save snapshot at LSN 1
        SnapshotManager snaps(dir);
        PersistedModuleRecord fake_mod{"demo", 1, "abc", {0x00, 0x61, 0x73, 0x6d}, 12345};
        auto snap_lsn = snaps.SaveSnapshot(ds, {fake_mod});
        assert(snap_lsn.has_value() && *snap_lsn == d1->lsn);

        // Tx 2 (post-snapshot WAL tail): update row 50 + insert row 100 + delete row 10
        const IndexId pk = *ds.GetTable(tid)->Schema().primary_key_index;
        ds.BeginTx();
        assert(ds.UpdateByUniqueIndex(tid, pk, EncodeItem(50, 99999, "updated_50")).has_value());
        assert(ds.InsertRow(tid, EncodeItem(100, 1000, "tail_100")).has_value());
        assert(ds.DeleteByIndexPoint(tid, pk, KeyView::FromU64(10)).has_value());
        auto d2 = ds.CommitTx(true);
        assert(d2.has_value());
        assert(wal.AppendTxDiff(*d2).has_value());
        assert(wal.WaitDurable(d2->lsn).has_value());
    }

    // Corrupt tail with garbage bytes (simulate power loss torn write!)
    {
        auto segs = WalReader::ListSegments(dir / "wal");
        assert(!segs.empty());
        std::ofstream ofs(segs.back().second, std::ios::binary | std::ios::app);
        const char junk[9] = {'B', 'A', 'D', 'T', 'A', 'I', 'L', '!', '!'};
        ofs.write(junk, sizeof(junk));
    }

    // Recover into brand-new Datastore: snapshot + WAL tail + bulk RebuildAllIndexes
    {
        Datastore ds2;
        SnapshotManager snaps(dir);
        auto restored = snaps.LoadLatestSnapshot(ds2);
        assert(restored.has_value() && restored->has_value());
        assert((*restored)->modules.size() == 1 && (*restored)->modules[0].name == "demo");
        const lsn_t snap_lsn = (*restored)->lsn;

        auto scan = WalReader::ReplayAfter(dir, snap_lsn, [&](const WalRecord& rec) -> Result<void> {
            if (rec.type == WalRecordType::TxDiff) {
                auto diff = TxDiff::Decode(rec.payload);
                if (!diff) return std::unexpected(diff.error());
                return ds2.ReplayTxDiff(*diff, false);
            }
            return {};
        });
        assert(scan.has_value());
        assert(scan->truncated_tail);
        assert(scan->records_read == 1);
        assert(ds2.RebuildAllIndexes().has_value());

        assert(ds2.TableRowCount(tid) == 100); // 100 - 1 + 1
        uint8_t buf[128]{};
        assert(ds2.GetRowByPkU64(tid, 10, buf, sizeof(buf)) == 0); // deleted!
        const size_t n50 = ds2.GetRowByPkU64(tid, 50, buf, sizeof(buf));
        assert(n50 > 0);
        auto vals50 = DecodeWbinRowToValues(ds2.GetTable(tid)->Schema(), std::span<const uint8_t>(buf, n50));
        assert(vals50.has_value());
        assert(std::get<uint64_t>((*vals50)[1]) == 99999);
        assert(std::get<std::string>((*vals50)[2]) == "updated_50");

        const size_t n100 = ds2.GetRowByPkU64(tid, 100, buf, sizeof(buf));
        assert(n100 > 0);
        auto vals100 = DecodeWbinRowToValues(ds2.GetTable(tid)->Schema(), std::span<const uint8_t>(buf, n100));
        assert(vals100.has_value());
        assert(std::get<std::string>((*vals100)[2]) == "tail_100");
    }

    std::filesystem::remove_all(dir);
}

} // namespace

int main() {
    TestDurabilityParsing();
    TestEphemeralZeroDisk();
    TestStrictWalAndIncrementalSnapshotRecovery();
    std::cout << "All test_persistence tests passed!\n";
    return 0;
}
