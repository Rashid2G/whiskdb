#include "store/datastore.hpp"
#include "store/wbin.hpp"

#include <cassert>
#include <cmath>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

using namespace database;

struct PackedDrone {
    uint64_t id;
    double x;
    double y;
    float battery;
};
static_assert(sizeof(PackedDrone) == 32); // C++ struct padding; WBIN is 8+8+8+4 = 28 bytes

std::vector<uint8_t> EncodeDrone(uint64_t id, double x, double y, float bat) {
    std::vector<uint8_t> buf;
    buf.reserve(28);
    WbinWriter w(buf);
    w.WriteU64(id);
    w.WriteF64(x);
    w.WriteF64(y);
    w.WriteF32(bat);
    return buf;
}

void TestFixedTableAndStaticLayout() {
    Datastore ds;
    auto tid_res = ds.CreateTable("drones", {
        ColumnDef{"id", ColumnType::U64, false, true, false},
        ColumnDef{"x", ColumnType::F64, false, false, false},
        ColumnDef{"y", ColumnType::F64, false, false, false},
        ColumnDef{"battery", ColumnType::F32, false, false, false},
    });
    assert(tid_res.has_value());
    const TableId tid = *tid_res;
    const Table* tbl = ds.GetTable(tid);
    assert(tbl != nullptr);
    assert(tbl->Schema().static_layout.has_value());
    assert(tbl->Schema().static_layout->wbin_size == 28);
    assert(tbl->Schema().static_layout->is_identity);

    // Insert 5,000 rows (spans multiple 64 KiB pages!)
    ds.BeginTx();
    std::vector<uint8_t> batch;
    batch.reserve(5000 * 28);
    for (uint64_t i = 0; i < 5000; ++i) {
        auto r = EncodeDrone(i, static_cast<double>(i) * 1.5, static_cast<double>(i) * -2.0, 99.5f);
        batch.insert(batch.end(), r.begin(), r.end());
    }
    auto ins_res = ds.InsertBatch(tid, batch);
    assert(ins_res.has_value() && *ins_res == 5000);
    auto diff_res = ds.CommitTx(true);
    assert(diff_res.has_value());
    assert(diff_res->tables.size() == 1);
    assert(diff_res->tables[0].inserted_count == 5000);
    assert(ds.TableRowCount(tid) == 5000);
    assert(tbl->Pages().size() >= 2);

    // Fast PK lookup
    uint8_t out_buf[32]{};
    const size_t n = ds.GetRowByPkU64(tid, 4321, out_buf, sizeof(out_buf));
    assert(n == 28);
    WbinReader rd(out_buf, n);
    uint64_t got_id = 0; double gx = 0, gy = 0; float gbat = 0;
    assert(rd.ReadU64(got_id) && rd.ReadF64(gx) && rd.ReadF64(gy) && rd.ReadF32(gbat));
    assert(got_id == 4321);
    assert(std::abs(gx - 4321.0 * 1.5) < 1e-9);
    assert(std::abs(gbat - 99.5f) < 1e-5f);

    // Update batch inside transaction & verify rollback vs commit
    const IndexId pk_idx = *tbl->Schema().primary_key_index;
    ds.BeginTx();
    auto upd_row = EncodeDrone(4321, 777.0, 888.0, 12.5f);
    auto u_res = ds.UpdateByUniqueIndex(tid, pk_idx, upd_row);
    assert(u_res.has_value() && *u_res);
    // Visible inside tx!
    assert(ds.GetRowByPkU64(tid, 4321, out_buf, sizeof(out_buf)) == 28);
    {
        WbinReader r2(out_buf, 28);
        uint64_t id2 = 0; double x2 = 0;
        assert(r2.ReadU64(id2) && r2.ReadF64(x2));
        assert(std::abs(x2 - 777.0) < 1e-9);
    }
    ds.RollbackTx();
    // Reverted after rollback!
    assert(ds.GetRowByPkU64(tid, 4321, out_buf, sizeof(out_buf)) == 28);
    {
        WbinReader r3(out_buf, 28);
        uint64_t id3 = 0; double x3 = 0;
        assert(r3.ReadU64(id3) && r3.ReadF64(x3));
        assert(std::abs(x3 - 4321.0 * 1.5) < 1e-9);
    }

    // Now commit update
    ds.BeginTx();
    auto u2 = ds.UpdateByUniqueIndex(tid, pk_idx, upd_row);
    assert(u2.has_value() && *u2);
    auto diff2 = ds.CommitTx(true);
    assert(diff2.has_value());
    assert(diff2->tables.size() == 1);
    assert(diff2->tables[0].deleted_count == 1);
    assert(diff2->tables[0].inserted_count == 1);
    assert(ds.TableRowCount(tid) == 5000);
    assert(ds.GetRowByPkU64(tid, 4321, out_buf, sizeof(out_buf)) == 28);
    {
        WbinReader r4(out_buf, 28);
        uint64_t id4 = 0; double x4 = 0;
        assert(r4.ReadU64(id4) && r4.ReadF64(x4));
        assert(std::abs(x4 - 777.0) < 1e-9);
    }

    // Repeat updates across 5 consecutive transactions to verify overlay reuse & DeleteTable reset
    for (int iter = 0; iter < 5; ++iter) {
        ds.BeginTx();
        auto u_rep = ds.UpdateByUniqueIndex(tid, pk_idx, EncodeDrone(4321, 100.0 + iter, 200.0 + iter, 50.0f));
        assert(u_rep.has_value() && *u_rep);
        auto d_rep = ds.CommitTx(true);
        assert(d_rep.has_value() && d_rep->tables.size() == 1 && d_rep->tables[0].inserted_count == 1);
    }

    // Range delete
    ds.BeginTx();
    auto lo = KeyView::FromU64(100);
    auto hi = KeyView::FromU64(199);
    auto del_res = ds.DeleteByIndexRange(tid, pk_idx, &lo, true, &hi, true);
    assert(del_res.has_value() && *del_res == 100);
    assert(ds.TableRowCount(tid) == 4900);
    auto diff3 = ds.CommitTx(true);
    assert(diff3.has_value());
    assert(ds.TableRowCount(tid) == 4900);
    assert(ds.GetRowByPkU64(tid, 150, out_buf, sizeof(out_buf)) == 0);
}

void TestVarLenBlobSpillAndBTreeIndex() {
    Datastore ds;
    auto tid_res = ds.CreateTable("users", {
        ColumnDef{"id", ColumnType::U32, false, true, true},
        ColumnDef{"score", ColumnType::U64, false, false, false},
        ColumnDef{"bio", ColumnType::String, false, false, false},
    }, {
        IndexDef{kInvalidIndexId, "idx_score", 1, IndexKind::BTree},
        IndexDef{kInvalidIndexId, "idx_bio", 2, IndexKind::BTree},
    });
    assert(tid_res.has_value());
    const TableId tid = *tid_res;
    const Table* tbl = ds.GetTable(tid);
    assert(!tbl->Schema().static_layout.has_value());

    // Insert short string (<62B), medium multi-granule string (400B), and large blob (>992B -> BlobStore)
    std::string short_s = "hello";
    std::string med_s(400, 'M');
    std::string big_s(4096, 'B');

    ds.BeginTx();
    for (int i = 0; i < 3; ++i) {
        std::vector<uint8_t> row;
        WbinWriter w(row);
        w.WriteU32(0); // auto_inc!
        w.WriteU64(static_cast<uint64_t>((i + 1) * 100));
        w.WriteString(i == 0 ? short_s : (i == 1 ? med_s : big_s));
        auto ins = ds.InsertRowMut(tid, std::span<uint8_t>(row));
        assert(ins.has_value());
        uint32_t assigned = 0;
        std::memcpy(&assigned, row.data(), 4);
        assert(assigned == static_cast<uint32_t>(i + 1));
    }
    auto d = ds.CommitTx(true);
    assert(d.has_value());
    assert(ds.Blobs().Size() == 1);

    // Scan by BTree index on bio
    auto bio_idx = ds.FindIndexId(tid, "idx_bio");
    assert(bio_idx.has_value());
    int found = 0;
    auto scan_res = ds.ScanIndexPoint(tid, *bio_idx, KeyView::FromString(big_s),
        [&](const Table& t, RowPointer p) {
            std::vector<uint8_t> out;
            t.ReadRowWbinAppend(p, ds.Blobs(), out);
            auto vals = DecodeWbinRowToValues(t.Schema(), out);
            assert(vals.has_value());
            assert(std::get<uint32_t>((*vals)[0]) == 3);
            assert(std::get<std::string>((*vals)[2]) == big_s);
            ++found;
            return true;
        });
    assert(scan_res.has_value() && found == 1);

    // Range scan on BTree index score [100..250]
    auto score_idx = ds.FindIndexId(tid, "idx_score");
    assert(score_idx.has_value());
    int range_hits = 0;
    auto lo = KeyView::FromU64(100);
    auto hi = KeyView::FromU64(250);
    auto rres = ds.ScanIndexRange(tid, *score_idx, &lo, true, &hi, true,
        [&](const Table&, RowPointer) { ++range_hits; return true; });
    assert(rres.has_value() && range_hits == 2);

    // Delete large blob row -> BlobStore refcount drops to 0 and frees blob!
    ds.BeginTx();
    auto del = ds.DeleteByIndexPoint(tid, *bio_idx, KeyView::FromString(big_s));
    assert(del.has_value() && *del == 1);
    auto d2 = ds.CommitTx(true);
    assert(d2.has_value());
    assert(ds.Blobs().Size() == 0);
}

void TestTxDiffEncodeDecodeAndReplay() {
    Datastore ds1;
    ds1.BeginTx();
    auto tid_res = ds1.CreateTable("items", {
        ColumnDef{"id", ColumnType::U32, false, true, false},
        ColumnDef{"v1", ColumnType::U64, false, false, false},
        ColumnDef{"v2", ColumnType::U64, false, false, false},
    });
    assert(tid_res.has_value());
    const TableId tid = *tid_res;
    for (uint32_t i = 0; i < 50; ++i) {
        std::vector<uint8_t> row;
        WbinWriter w(row);
        w.WriteU32(i);
        w.WriteU64(i * 10);
        w.WriteU64(i * 100);
        assert(ds1.InsertRow(tid, row).has_value());
    }
    auto diff1 = ds1.CommitTx(true);
    assert(diff1.has_value());

    // Encode -> Decode -> Replay into a brand new Datastore with deferred index rebuild
    std::vector<uint8_t> encoded;
    diff1->Encode(encoded);
    auto decoded = TxDiff::Decode(encoded);
    assert(decoded.has_value());

    Datastore ds2;
    assert(ds2.ReplayTxDiff(*decoded, false).has_value());
    assert(ds2.RebuildAllIndexes().has_value());
    assert(ds2.TableRowCount(tid) == 50);

    uint8_t buf[32]{};
    assert(ds2.GetRowByPkU64(tid, 42, buf, sizeof(buf)) == 20);
    WbinReader r(buf, 20);
    uint32_t id = 0; uint64_t v1 = 0, v2 = 0;
    assert(r.ReadU32(id) && r.ReadU64(v1) && r.ReadU64(v2));
    assert(id == 42 && v1 == 420 && v2 == 4200);
}

int main() {
    TestFixedTableAndStaticLayout();
    TestVarLenBlobSpillAndBTreeIndex();
    TestTxDiffEncodeDecodeAndReplay();
    std::cout << "All test_store tests passed!\n";
    return 0;
}
