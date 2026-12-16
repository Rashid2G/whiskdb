#include "store/btree.hpp"
#include "store/datastore.hpp"
#include "store/flat_hash_map.hpp"
#include "store/index.hpp"
#include "store/wbin.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <numeric>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

using namespace database;

namespace {

struct FixedBucketHash {
    uint64_t operator()(uint64_t k) const noexcept {
        // Place A=0 at slot 0, B=1 at slot 1, C=2 at slot 0 (displaced to slot 2)
        if (k == 1) return 1ULL;
        return 0ULL;
    }
};

std::vector<uint8_t> EncodeFixedRow(uint64_t id, uint64_t val) {
    std::vector<uint8_t> b;
    WbinWriter w(b);
    w.WriteU64(id);
    w.WriteU64(val);
    return b;
}

std::vector<uint8_t> EncodeEmailRow(uint64_t id, std::string_view email) {
    std::vector<uint8_t> b;
    WbinWriter w(b);
    w.WriteU64(id);
    w.WriteString(email);
    return b;
}

std::vector<uint8_t> EncodeNullableRow(uint64_t id, std::optional<uint64_t> code) {
    std::vector<uint8_t> b;
    WbinWriter w(b);
    uint8_t bitmap = code.has_value() ? 0x00 : 0x02;
    w.WriteU8(bitmap);
    w.WriteU64(id);
    w.WriteU64(code.value_or(0));
    return b;
}

void TestFlatHashMapCollisionAndFuzz() {
    // 1. Collision-chain erasure regression:
    // A(0) -> home 0, B(1) -> home 1, C(2) -> home 0 (probes past B to slot 2).
    // Erasing A must NOT strand C behind B!
    {
        FlatHashMap<uint64_t, uint64_t, FixedBucketHash> m(16);
        assert(m.Emplace(0, 100).second); // A at 0
        assert(m.Emplace(1, 200).second); // B at 1 (in-place at home 1)
        assert(m.Emplace(2, 300).second); // C at 2 (home 0, displaced past B)

        assert(m.Erase(uint64_t{0}));
        assert(m.Find(uint64_t{0}) == nullptr);
        assert(m.Find(uint64_t{1}) != nullptr && *m.Find(uint64_t{1}) == 200);
        assert(m.Find(uint64_t{2}) != nullptr && *m.Find(uint64_t{2}) == 300);
        assert(m.Size() == 2);

        assert(m.Erase(uint64_t{2}));
        assert(m.Find(uint64_t{2}) == nullptr);
        assert(m.Find(uint64_t{1}) != nullptr && *m.Find(uint64_t{1}) == 200);
        assert(m.Erase(uint64_t{1}));
        assert(m.Empty());
    }

    // 2. 20,000 randomized insert/erase/find ops vs std::unordered_map<uint64_t, uint64_t>
    {
        FlatHashMap<uint64_t, uint64_t> fmap;
        std::unordered_map<uint64_t, uint64_t> ref;
        std::mt19937_64 rng(0xDEADBEEF12345678ULL);

        for (int step = 0; step < 20'000; ++step) {
            const uint64_t key = rng() % 512;
            const uint64_t op = rng() % 3;
            if (op == 0) {
                const uint64_t val = rng();
                auto [p1, ins1] = fmap.Emplace(key, val);
                auto [it2, ins2] = ref.emplace(key, val);
                assert(ins1 == ins2);
                assert(*p1 == it2->second);
            } else if (op == 1) {
                const bool e1 = fmap.Erase(key);
                const bool e2 = ref.erase(key) > 0;
                assert(e1 == e2);
            } else {
                const uint64_t* p1 = fmap.Find(key);
                auto it2 = ref.find(key);
                if (it2 == ref.end()) {
                    assert(p1 == nullptr);
                } else {
                    assert(p1 != nullptr && *p1 == it2->second);
                }
            }
            assert(fmap.Size() == ref.size());
        }
    }

    // 3. 20,000 randomized insert/erase/find ops vs std::unordered_map<std::string, uint64_t>
    {
        FlatHashMap<std::string, uint64_t> fmap;
        std::unordered_map<std::string, uint64_t> ref;
        std::mt19937_64 rng(0xCAFEBABE98765432ULL);

        for (int step = 0; step < 20'000; ++step) {
            const std::string key = "k_" + std::to_string(rng() % 512);
            const uint64_t op = rng() % 3;
            if (op == 0) {
                const uint64_t val = rng();
                auto [p1, ins1] = fmap.Emplace(key, val);
                auto [it2, ins2] = ref.emplace(key, val);
                assert(ins1 == ins2);
                assert(*p1 == it2->second);
            } else if (op == 1) {
                const bool e1 = fmap.Erase(std::string_view(key));
                const bool e2 = ref.erase(key) > 0;
                assert(e1 == e2);
            } else {
                const uint64_t* p1 = fmap.Find(std::string_view(key));
                auto it2 = ref.find(key);
                if (it2 == ref.end()) {
                    assert(p1 == nullptr);
                } else {
                    assert(p1 != nullptr && *p1 == it2->second);
                }
            }
            assert(fmap.Size() == ref.size());
        }
    }

    // 4. NaN & -0.0 float/double keys
    {
        FlatHashMap<double, uint64_t> dm;
        const double qnan = std::numeric_limits<double>::quiet_NaN();
        const double neg_zero = -0.0;
        const double pos_zero = +0.0;

        assert(dm.Emplace(neg_zero, 11).second);
        assert(!dm.Emplace(pos_zero, 22).second);
        assert(dm.Find(pos_zero) != nullptr && *dm.Find(pos_zero) == 11);
        assert(dm.Find(neg_zero) != nullptr && *dm.Find(neg_zero) == 11);

        assert(dm.Emplace(qnan, 33).second);
        assert(!dm.Emplace(-qnan, 44).second);
        assert(dm.Find(qnan) != nullptr && *dm.Find(qnan) == 33);
        assert(dm.Find(-qnan) != nullptr && *dm.Find(-qnan) == 33);
        assert(dm.Size() == 2);

        assert(dm.Erase(pos_zero));
        assert(dm.Erase(qnan));
        assert(dm.Empty());

        FlatHashMap<float, uint64_t> fm;
        const float fnan = std::numeric_limits<float>::quiet_NaN();
        assert(fm.Emplace(-0.0f, 1).second);
        assert(!fm.Emplace(+0.0f, 2).second);
        assert(fm.Emplace(fnan, 3).second);
        assert(fm.Find(+0.0f) != nullptr && *fm.Find(+0.0f) == 1);
        assert(fm.Find(fnan) != nullptr && *fm.Find(fnan) == 3);
    }
}

void TestBTreeMapEraseAndOrdering() {
    // Insert 5,000 keys, erase all 5,000 randomly, assert Empty(), re-insert 2,000, verify ordered RangeScan
    {
        BTreeMap<uint64_t, uint64_t> bt;
        std::vector<uint64_t> keys(5000);
        std::iota(keys.begin(), keys.end(), 1ULL);

        std::mt19937_64 rng(0x13579BDF2468ACE0ULL);
        std::shuffle(keys.begin(), keys.end(), rng);
        for (uint64_t k : keys) {
            assert(bt.Emplace(k, k * 10).second);
        }
        assert(bt.Size() == 5000);

        std::shuffle(keys.begin(), keys.end(), rng);
        for (uint64_t k : keys) {
            assert(bt.Erase(k));
            assert(bt.Find(k) == nullptr);
        }
        assert(bt.Empty());
        assert(bt.Size() == 0);

        // Re-insert 2,000
        std::vector<uint64_t> keys2(2000);
        std::iota(keys2.begin(), keys2.end(), 100ULL);
        std::shuffle(keys2.begin(), keys2.end(), rng);
        for (uint64_t k : keys2) {
            assert(bt.Emplace(k, k + 7).second);
        }
        assert(bt.Size() == 2000);

        const uint64_t lo = 500;
        const uint64_t hi = 1500;
        std::vector<uint64_t> scanned;
        bt.RangeScan(&lo, true, &hi, true, [&](const uint64_t& k, const uint64_t& v) {
            assert(v == k + 7);
            scanned.push_back(k);
            return true;
        });
        assert(scanned.size() == 1001);
        assert(std::is_sorted(scanned.begin(), scanned.end()));
        assert(scanned.front() == 500 && scanned.back() == 1500);
    }

    // NaN / -0.0 total ordering in BTreeMap<double, uint64_t>
    {
        BTreeMap<double, uint64_t> dbt;
        const double qnan = std::numeric_limits<double>::quiet_NaN();
        const double inf = std::numeric_limits<double>::infinity();
        assert(dbt.Emplace(-inf, 1).second);
        assert(dbt.Emplace(-1.5, 2).second);
        assert(dbt.Emplace(-0.0, 3).second);
        assert(!dbt.Emplace(+0.0, 4).second); // -0.0 == +0.0
        assert(dbt.Emplace(2.5, 5).second);
        assert(dbt.Emplace(inf, 6).second);
        assert(dbt.Emplace(qnan, 7).second);
        assert(!dbt.Emplace(-qnan, 8).second);

        std::vector<uint64_t> order;
        dbt.RangeScan<double>(nullptr, true, nullptr, true, [&](const double&, const uint64_t& v) {
            order.push_back(v);
            return true;
        });
        assert((order == std::vector<uint64_t>{1, 2, 3, 5, 6, 7}));
    }
}

void TestInplacePairsRegression() {
    Datastore ds;
    auto tid_res = ds.CreateTable("t", {
        {"id", ColumnType::U64, false, true, false},
        {"val", ColumnType::U64, false, false, false},
    });
    assert(tid_res.has_value());
    const TableId tid = *tid_res;
    const IndexId pk = *ds.GetTable(tid)->Schema().primary_key_index;

    // Seed id=1
    ds.BeginTx();
    assert(ds.InsertRow(tid, EncodeFixedRow(1, 100)).has_value());
    assert(ds.CommitTx(true).has_value());

    // Fixed-width 1-index table in tx: Update(id=1) -> Delete(id=1) -> Insert(id=2) -> CommitTx(true)
    ds.BeginTx();
    auto upd = ds.UpdateByUniqueIndex(tid, pk, EncodeFixedRow(1, 999));
    assert(upd.has_value() && *upd);
    auto del = ds.DeleteByIndexPoint(tid, pk, KeyView::FromU64(1));
    assert(del.has_value() && *del == 1);
    assert(ds.InsertRow(tid, EncodeFixedRow(2, 222)).has_value());
    auto diff = ds.CommitTx(true);
    assert(diff.has_value());

    uint8_t buf[32]{};
    assert(ds.GetRowByPkU64(tid, 1, buf, sizeof(buf)) == 0);
    assert(ds.GetRowByPkU64(tid, 2, buf, sizeof(buf)) == 16);
    WbinReader r(buf, 16);
    uint64_t id = 0, val = 0;
    assert(r.ReadU64(id) && r.ReadU64(val));
    assert(id == 2 && val == 222);
}

void TestRollbackDdlRegression() {
    Datastore ds;

    // 1. Rollback CreateTable
    ds.BeginTx();
    auto tmp_tid = ds.CreateTable("ephemeral_tbl", {{"id", ColumnType::U64, false, true, false}});
    assert(tmp_tid.has_value());
    ds.RollbackTx();
    assert(!ds.FindTableId("ephemeral_tbl").has_value());
    assert(ds.TableCount() == 0);

    // Create a persistent table with a large >2 KiB blob row + secondary index
    auto tid_res = ds.CreateTable("docs", {
        {"id", ColumnType::U64, false, true, false},
        {"tag", ColumnType::String, false, false, false},
        {"body", ColumnType::String, false, false, false},
    });
    assert(tid_res.has_value());
    const TableId tid = *tid_res;
    const std::string big_body(4096, 'Z');

    ds.BeginTx();
    {
        std::vector<uint8_t> row;
        WbinWriter w(row);
        w.WriteU64(1);
        w.WriteString("alpha");
        w.WriteString(big_body);
        assert(ds.InsertRow(tid, row).has_value());
    }
    assert(ds.CommitTx(false).has_value());

    auto idx_res = ds.CreateIndex(tid, "idx_tag", 1, IndexKind::Hash);
    assert(idx_res.has_value());
    const IndexId idx_tag = *idx_res;

    // 2. Rollback DropTable (table & blobs must survive!)
    ds.BeginTx();
    assert(ds.DropTable(tid).has_value());
    assert(!ds.FindTableId("docs").has_value());
    ds.RollbackTx();
    assert(ds.FindTableId("docs").has_value());
    {
        std::vector<uint8_t> out;
        assert(ds.GetRowByPkU64Vec(tid, 1, out));
        WbinReader r(out);
        uint64_t id = 0;
        std::string_view tag, body;
        assert(r.ReadU64(id) && r.ReadStringView(tag) && r.ReadStringView(body));
        assert(id == 1 && tag == "alpha" && body == big_body);
    }

    // 3. Rollback CreateIndex
    ds.BeginTx();
    auto idx2 = ds.CreateIndex(tid, "idx_body_tmp", 2, IndexKind::BTree);
    assert(idx2.has_value());
    assert(ds.FindIndexId(tid, "idx_body_tmp").has_value());
    ds.RollbackTx();
    assert(!ds.FindIndexId(tid, "idx_body_tmp").has_value());

    // 4. Rollback DropIndex
    ds.BeginTx();
    assert(ds.DropIndex(tid, idx_tag).has_value());
    assert(!ds.FindIndexId(tid, "idx_tag").has_value());
    ds.RollbackTx();
    assert(ds.FindIndexId(tid, "idx_tag").has_value());

    // 5. Rollback AlterTableAddColumn
    ds.BeginTx();
    assert(ds.AlterTableAddColumn(tid, {"score", ColumnType::I64, false, false, false}, int64_t{42}).has_value());
    assert(ds.GetTable(tid)->Schema().columns.size() == 4);
    ds.RollbackTx();
    assert(ds.GetTable(tid)->Schema().columns.size() == 3);

    // 6. Rollback AlterTableDropColumn
    ds.BeginTx();
    assert(ds.AlterTableDropColumn(tid, 2).has_value());
    assert(ds.GetTable(tid)->Schema().columns.size() == 2);
    ds.RollbackTx();
    assert(ds.GetTable(tid)->Schema().columns.size() == 3);

    // 7. Rollback AlterTableRenameTable
    ds.BeginTx();
    assert(ds.AlterTableRenameTable(tid, "docs_renamed").has_value());
    assert(ds.FindTableId("docs_renamed").has_value());
    ds.RollbackTx();
    assert(ds.FindTableId("docs").has_value());
    assert(!ds.FindTableId("docs_renamed").has_value());

    // 8. Rollback AlterTableRenameColumn
    ds.BeginTx();
    assert(ds.AlterTableRenameColumn(tid, 1, "label").has_value());
    assert(ds.GetTable(tid)->Schema().columns[1].name == "label");
    ds.RollbackTx();
    assert(ds.GetTable(tid)->Schema().columns[1].name == "tag");
}

void TestMultiUniqueIndexUpdateCheck() {
    Datastore ds;
    auto tid_res = ds.CreateTable(
        "users",
        {
            {"id", ColumnType::U64, false, true, false},
            {"email", ColumnType::String, false, false, false},
        },
        {IndexDef{kInvalidIndexId, "unique_email", 1, IndexKind::UniqueHash}});
    assert(tid_res.has_value());
    const TableId tid = *tid_res;
    const IndexId pk_idx = *ds.GetTable(tid)->Schema().primary_key_index;

    assert(ds.InsertRow(tid, EncodeEmailRow(1, "alice@example.com")).has_value());
    assert(ds.InsertRow(tid, EncodeEmailRow(2, "bob@example.com")).has_value());

    auto upd = ds.UpdateByUniqueIndex(tid, pk_idx, EncodeEmailRow(1, "bob@example.com"));
    assert(!upd.has_value());
    assert(upd.error().code() == ErrorCode::AlreadyExists);

    // Row 1 must remain intact
    std::vector<uint8_t> out;
    assert(ds.GetRowByPkU64Vec(tid, 1, out));
    WbinReader r(out);
    uint64_t id = 0;
    std::string_view email;
    assert(r.ReadU64(id) && r.ReadStringView(email));
    assert(id == 1 && email == "alice@example.com");
}

void TestNullableIndexedColumns() {
    for (IndexKind kind : {IndexKind::UniqueHash, IndexKind::UniqueBTree}) {
        Datastore ds;
        auto tid_res = ds.CreateTable(
            "items",
            {
                {"id", ColumnType::U64, false, true, false},
                {"code", ColumnType::U64, true, false, false},
            },
            {IndexDef{kInvalidIndexId, "uq_code", 1, kind}});
        assert(tid_res.has_value());
        const TableId tid = *tid_res;
        const IndexId uq_idx = *ds.FindIndexId(tid, "uq_code");

        // Multiple NULLs allowed in UNIQUE nullable column
        assert(ds.InsertRow(tid, EncodeNullableRow(1, std::nullopt)).has_value());
        assert(ds.InsertRow(tid, EncodeNullableRow(2, std::nullopt)).has_value());
        assert(ds.InsertRow(tid, EncodeNullableRow(3, 0ULL)).has_value());
        assert(ds.TableRowCount(tid) == 3);

        // FindUnique(0) must find ONLY row 3, not the NULL rows!
        const TypedIndex* idx = ds.GetTable(tid)->GetIndexById(uq_idx);
        assert(idx != nullptr);
        RowPointer rp = idx->FindUnique(KeyView::FromU64(0));
        assert(!rp.IsNull());
        // Check via ScanIndexPoint on code=0 yields exactly 1 row (id=3)
        int matches = 0;
        uint64_t matched_id = 0;
        auto scan_res = ds.ScanIndexPoint(tid, uq_idx, KeyView::FromU64(0), [&](const Table& tbl, RowPointer p) {
            uint8_t stack[64]{};
            const size_t n = tbl.ReadRowWbinInto(p, BlobStore{}, stack, sizeof(stack));
            assert(n > 0);
            WbinReader r(stack, n);
            uint8_t bm = 0;
            assert(r.ReadU8(bm) && bm == 0);
            assert(r.ReadU64(matched_id));
            ++matches;
            return true;
        });
        assert(scan_res.has_value());
        assert(matches == 1 && matched_id == 3);
    }
}

void TestDespecializedUniqueDirectRangeScan() {
    UniqueDirectIndex idx;
    const std::vector<uint64_t> sparse_keys = {
        20'000'500ULL, 20'000'001ULL, 25'000'000ULL, 20'000'100ULL, 30'000'000ULL
    };
    for (size_t i = 0; i < sparse_keys.size(); ++i) {
        assert(idx.Insert(sparse_keys[i], RowPointer::Make(SquashedOffset::CommittedState, 0, static_cast<PageOffset>(i + 1))));
    }
    assert(idx.IsDespecialized());

    std::vector<PageOffset> seen;
    idx.RangeScan(20'000'000ULL, 30'000'000ULL, [&](RowPointer p) {
        seen.push_back(p.GetPageOffset());
        return true;
    });
    // Expected sorted order by key: 20'000'001 (off 2), 20'000'100 (off 4), 20'000'500 (off 1), 25M (off 3), 30M (off 5)
    assert((seen == std::vector<PageOffset>{2, 4, 1, 3, 5}));

    // Early stop on false
    std::vector<PageOffset> early;
    idx.RangeScan(20'000'000ULL, 30'000'000ULL, [&](RowPointer p) {
        early.push_back(p.GetPageOffset());
        return early.size() < 2;
    });
    assert((early == std::vector<PageOffset>{2, 4}));
}

void TestGetRowByPkU64VecLargeBlob() {
    Datastore ds;
    auto tid_res = ds.CreateTable("blobs", {
        {"id", ColumnType::U64, false, true, false},
        {"payload", ColumnType::String, false, false, false},
    });
    assert(tid_res.has_value());
    const TableId tid = *tid_res;

    const std::string big(12 * 1024, 'Q');
    std::vector<uint8_t> row;
    {
        WbinWriter w(row);
        w.WriteU64(77);
        w.WriteString(big);
    }
    assert(ds.InsertRow(tid, row).has_value());

    std::vector<uint8_t> out;
    assert(ds.GetRowByPkU64Vec(tid, 77, out));
    assert(out.size() == row.size());
    WbinReader r(out);
    uint64_t id = 0;
    std::string_view sv;
    assert(r.ReadU64(id) && r.ReadStringView(sv));
    assert(id == 77 && sv == big);
}

} // namespace

int main() {
    TestFlatHashMapCollisionAndFuzz();
    TestBTreeMapEraseAndOrdering();
    TestInplacePairsRegression();
    TestRollbackDdlRegression();
    TestMultiUniqueIndexUpdateCheck();
    TestNullableIndexedColumns();
    TestDespecializedUniqueDirectRangeScan();
    TestGetRowByPkU64VecLargeBlob();
    std::cout << "All test_store_stress tests passed!\n";
    return 0;
}
