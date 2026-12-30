#include "engine.hpp"
#include "network/framing.hpp"
#include "network/protocol.hpp"
#include "storage/snapshot_manager.hpp"
#include "storage/wal_manager.hpp"
#include "storage/wal_reader.hpp"
#include "store/datastore.hpp"
#include "store/wbin.hpp"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <string>
#include <unistd.h>
#include <vector>

using namespace database;

namespace {

std::filesystem::path FixturesDir() {
#ifdef WHISKDB_SOURCE_DIR
    return std::filesystem::path(WHISKDB_SOURCE_DIR) / "tests" / "fixtures";
#else
    return std::filesystem::path("tests") / "fixtures";
#endif
}

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::string& prefix) {
        static uint64_t counter = 0;
        const auto name = prefix + "_" + std::to_string(static_cast<uint64_t>(::getpid())) +
                          "_" + std::to_string(++counter);
        path_ = std::filesystem::temp_directory_path() / name;
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    const std::filesystem::path& Path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

std::vector<uint8_t> ReadFileBytes(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    assert(ifs.is_open());
    const auto sz = ifs.tellg();
    assert(sz >= 0);
    std::vector<uint8_t> out(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (sz > 0) {
        ifs.read(reinterpret_cast<char*>(out.data()), sz);
        assert(ifs.good());
    }
    return out;
}

void CopyDirRecursive(const std::filesystem::path& src, const std::filesystem::path& dst) {
    assert(std::filesystem::exists(src));
    std::filesystem::create_directories(dst);
    std::filesystem::copy(src, dst,
                          std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing);
}

void VerifyMetricsRow(const TableSchema& schema,
                      std::span<const uint8_t> row_bytes,
                      uint64_t expected_id,
                      bool expected_active,
                      int32_t expected_delta,
                      int64_t expected_ts,
                      uint32_t expected_flags,
                      float expected_ratio,
                      double expected_score) {
    auto vals = DecodeWbinRowToValues(schema, row_bytes);
    assert(vals.has_value());
    assert(vals->size() == 7);
    assert(std::get<uint64_t>((*vals)[0]) == expected_id);
    assert(std::get<bool>((*vals)[1]) == expected_active);
    assert(std::get<int32_t>((*vals)[2]) == expected_delta);
    assert(std::get<int64_t>((*vals)[3]) == expected_ts);
    assert(std::get<uint32_t>((*vals)[4]) == expected_flags);
    assert(std::fabs(std::get<float>((*vals)[5]) - expected_ratio) < 1e-6f);
    assert(std::fabs(std::get<double>((*vals)[6]) - expected_score) < 1e-12);
}

void TestGoldenSnapshotOnly() {
    ScopedTempDir tmp("whiskdb_compat_snap");
    CopyDirRecursive(FixturesDir() / "v020_snapshot" / "snapshots", tmp.Path() / "snapshots");

    Datastore ds;
    SnapshotManager snaps(tmp.Path());
    auto latest = snaps.LatestSnapshotLsn();
    assert(latest.has_value() && *latest == 1);

    auto restored_res = snaps.LoadLatestSnapshot(ds);
    assert(restored_res.has_value() && restored_res->has_value());
    const auto& restored = **restored_res;
    assert(restored.lsn == 1);
    assert(restored.modules.size() == 1);
    assert(restored.modules[0].name == "v020_noop");
    assert(restored.modules[0].version == 1);
    assert(restored.modules[0].updated_at_us == 1700000000000000LL);
    assert(restored.modules[0].sha256 ==
           "93a44bbb96c751218e4c00d479e4c14358122a389acca16205b1e4d0dc5f9476");
    const std::vector<uint8_t> expected_wasm{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
    assert(restored.modules[0].wasm_bytes == expected_wasm);

    assert(ds.RebuildAllIndexes().has_value());
    assert(ds.TableCount() == 2);

    // Table 0: metrics (all fixed scalar types)
    auto metrics_id_opt = ds.FindTableId("metrics");
    assert(metrics_id_opt.has_value() && *metrics_id_opt == 0);
    const Table* metrics = ds.GetTable(*metrics_id_opt);
    assert(metrics != nullptr);
    assert(metrics->NextAutoInc() == 3);
    assert(metrics->Schema().columns.size() == 7);
    assert(metrics->Schema().static_layout.has_value());
    assert(metrics->Schema().static_layout->is_identity);
    assert(ds.TableRowCount(0) == 2);

    uint8_t buf[128]{};
    const size_t n1 = ds.GetRowByPkU64(0, 1, buf, sizeof(buf));
    assert(n1 == 37);
    VerifyMetricsRow(metrics->Schema(), std::span<const uint8_t>(buf, n1),
                     1, true, -42, 1700000001000LL, 0xCAFEBABEU, 1.5f, 99.25);

    const size_t n2 = ds.GetRowByPkU64(0, 2, buf, sizeof(buf));
    assert(n2 == 37);
    VerifyMetricsRow(metrics->Schema(), std::span<const uint8_t>(buf, n2),
                     2, false, 100, 1700000002000LL, 0x00000001U, -0.25f, 3.141592653589793);

    // Table 1: documents (varlen + nullable + spilled blob > 992 bytes + secondary BTree index)
    auto docs_id_opt = ds.FindTableId("documents");
    assert(docs_id_opt.has_value() && *docs_id_opt == 1);
    const Table* docs = ds.GetTable(*docs_id_opt);
    assert(docs != nullptr);
    assert(docs->Schema().has_varlen);
    assert(docs->Schema().has_nullable);
    assert(ds.TableRowCount(1) == 2);

    std::vector<uint8_t> row_vec;
    assert(ds.GetRowByPkU64Vec(1, 10, row_vec));
    {
        auto vals = DecodeWbinRowToValues(docs->Schema(), row_vec);
        assert(vals.has_value() && vals->size() == 4);
        assert(std::get<uint64_t>((*vals)[0]) == 10);
        assert(std::get<std::string>((*vals)[1]) == "alpha");
        assert(std::holds_alternative<std::monostate>((*vals)[2])); // NULL note
        const Blob expected_blob{0x01, 0x02, 0x03, 0x04};
        assert(std::get<Blob>((*vals)[3]) == expected_blob);
    }

    assert(ds.GetRowByPkU64Vec(1, 20, row_vec));
    {
        auto vals = DecodeWbinRowToValues(docs->Schema(), row_vec);
        assert(vals.has_value() && vals->size() == 4);
        assert(std::get<uint64_t>((*vals)[0]) == 20);
        assert(std::get<std::string>((*vals)[1]) == "beta_blob");
        assert(std::get<std::string>((*vals)[2]) == "inline_note");
        const auto& spilled = std::get<Blob>((*vals)[3]);
        assert(spilled.size() == 1200);
        for (uint8_t b : spilled) {
            assert(b == 0xAB);
        }
    }

    // Verify secondary BTree index rebuilt cleanly on restored varlen column
    auto title_idx = ds.FindIndexId(1, "idx_title");
    assert(title_idx.has_value());
    size_t idx_hits = 0;
    auto scan_res = ds.ScanIndexPoint(1, *title_idx, KeyView::FromString("beta_blob"),
                                      [&](const Table&, RowPointer) {
                                          ++idx_hits;
                                          return true;
                                      });
    assert(scan_res.has_value() && idx_hits == 1);
}

void TestGoldenSnapshotPlusWalReplay() {
    ScopedTempDir tmp("whiskdb_compat_snap_wal");
    CopyDirRecursive(FixturesDir() / "v020_snapshot", tmp.Path());

    // 1. Low-level Datastore + SnapshotManager + WalReader recovery
    {
        Datastore ds;
        SnapshotManager snaps(tmp.Path());
        auto restored = snaps.LoadLatestSnapshot(ds);
        assert(restored.has_value() && restored->has_value());
        const lsn_t snap_lsn = (*restored)->lsn;
        assert(snap_lsn == 1);

        auto scan = WalReader::ReplayAfter(tmp.Path(), snap_lsn, [&](const WalRecord& rec) -> Result<void> {
            assert(rec.type == WalRecordType::TxDiff);
            auto diff = TxDiff::Decode(rec.payload);
            if (!diff) return std::unexpected(diff.error());
            return ds.ReplayTxDiff(*diff, false);
        });
        assert(scan.has_value());
        assert(scan->records_read == 2);
        assert(scan->max_lsn == 3);
        assert(!scan->truncated_tail);
        assert(ds.RebuildAllIndexes().has_value());

        // metrics: row 1 updated, row 2 intact, row 3 inserted
        const Table* metrics = ds.GetTable(0);
        assert(metrics != nullptr && ds.TableRowCount(0) == 3);
        uint8_t buf[128]{};
        const size_t n1 = ds.GetRowByPkU64(0, 1, buf, sizeof(buf));
        assert(n1 == 37);
        VerifyMetricsRow(metrics->Schema(), std::span<const uint8_t>(buf, n1),
                         1, true, 999, 1700000001000LL, 0xCAFEBABEU, 1.5f, 123.5);
        const size_t n3 = ds.GetRowByPkU64(0, 3, buf, sizeof(buf));
        assert(n3 == 37);
        VerifyMetricsRow(metrics->Schema(), std::span<const uint8_t>(buf, n3),
                         3, true, 7, 1700000003000LL, 0x12345678U, 2.0f, -1.5);

        // documents: row 10 deleted, row 20 intact, row 30 inserted
        const Table* docs = ds.GetTable(1);
        assert(docs != nullptr && ds.TableRowCount(1) == 2);
        std::vector<uint8_t> row_vec;
        assert(!ds.GetRowByPkU64Vec(1, 10, row_vec));
        assert(ds.GetRowByPkU64Vec(1, 20, row_vec));
        assert(ds.GetRowByPkU64Vec(1, 30, row_vec));
        {
            auto vals = DecodeWbinRowToValues(docs->Schema(), row_vec);
            assert(vals.has_value() && vals->size() == 4);
            assert(std::get<uint64_t>((*vals)[0]) == 30);
            assert(std::get<std::string>((*vals)[1]) == "gamma");
            assert(std::get<std::string>((*vals)[2]) == "wal_replayed");
            const Blob expected_blob{0xDE, 0xAD, 0xBE, 0xEF};
            assert(std::get<Blob>((*vals)[3]) == expected_blob);
        }

        // tags (Table 2 created by WAL DDL at LSN 3)
        auto tags_id = ds.FindTableId("tags");
        assert(tags_id.has_value() && *tags_id == 2);
        const Table* tags = ds.GetTable(2);
        assert(tags != nullptr && ds.TableRowCount(2) == 1);
        assert(ds.GetRowByPkU64Vec(2, 100, row_vec));
        {
            auto vals = DecodeWbinRowToValues(tags->Schema(), row_vec);
            assert(vals.has_value() && vals->size() == 2);
            assert(std::get<uint64_t>((*vals)[0]) == 100);
            assert(std::get<std::string>((*vals)[1]) == "v020_wal_ddl");
        }
    }

    // 2. Full Engine::Open recovery on a fresh copy of the golden fixture
    {
        ScopedTempDir eng_dir("whiskdb_compat_engine");
        CopyDirRecursive(FixturesDir() / "v020_snapshot", eng_dir.Path());

        EngineOptions opts;
        opts.data_dir = eng_dir.Path();
        opts.durability = DurabilityMode::Relaxed;
        auto eng_res = Engine::Open(opts);
        assert(eng_res.has_value());
        auto& eng = **eng_res;

        assert(eng.Store().CurrentLsn() == 3);
        assert(eng.Store().TableCount() == 3);
        assert(eng.Store().TableRowCount(0) == 3);
        assert(eng.Store().TableRowCount(1) == 2);
        assert(eng.Store().TableRowCount(2) == 1);

        auto mods = eng.ListModules();
        assert(mods.size() == 1 && mods[0].name == "v020_noop");
    }
}

void TestGoldenStandaloneWalReplay() {
    ScopedTempDir tmp("whiskdb_compat_wal_only");
    CopyDirRecursive(FixturesDir() / "v020_wal", tmp.Path());

    Datastore ds;
    auto scan = WalReader::ReplayAfter(tmp.Path(), 0, [&](const WalRecord& rec) -> Result<void> {
        assert(rec.type == WalRecordType::TxDiff);
        auto diff = TxDiff::Decode(rec.payload);
        if (!diff) return std::unexpected(diff.error());
        return ds.ReplayTxDiff(*diff, false);
    });
    assert(scan.has_value());
    assert(scan->records_read == 2);
    assert(scan->max_lsn == 2);
    assert(!scan->truncated_tail);
    assert(ds.RebuildAllIndexes().has_value());

    auto tid = ds.FindTableId("events");
    assert(tid.has_value() && *tid == 0);
    const Table* events = ds.GetTable(*tid);
    assert(events != nullptr && ds.TableRowCount(0) == 2);

    std::vector<uint8_t> row_vec;
    assert(!ds.GetRowByPkU64Vec(0, 1, row_vec)); // deleted in tx 2
    assert(ds.GetRowByPkU64Vec(0, 2, row_vec));
    {
        auto vals = DecodeWbinRowToValues(events->Schema(), row_vec);
        assert(vals.has_value() && vals->size() == 3);
        assert(std::get<int32_t>((*vals)[1]) == 20);
        assert(std::get<std::string>((*vals)[2]) == "ready");
    }
    assert(ds.GetRowByPkU64Vec(0, 3, row_vec));
    {
        auto vals = DecodeWbinRowToValues(events->Schema(), row_vec);
        assert(vals.has_value() && vals->size() == 3);
        assert(std::get<int32_t>((*vals)[1]) == 30);
        assert(std::get<std::string>((*vals)[2]) == "steady");
    }
}

void TestGoldenWireFrames() {
    const auto wire_bytes = ReadFileBytes(FixturesDir() / "v020_wire_frames.bin");
    assert(!wire_bytes.empty());

    std::vector<std::span<const uint8_t>> raw_frames;
    std::vector<std::span<const uint8_t>> bodies;
    size_t pos = 0;
    while (pos < wire_bytes.size()) {
        assert(wire_bytes.size() - pos >= Framing::HEADER_SIZE);
        std::span<const uint8_t, 4> hdr(wire_bytes.data() + pos, 4);
        auto len_res = Framing::DecodeHeader(hdr);
        assert(len_res.has_value());
        const uint32_t body_len = *len_res;
        assert(pos + 4 + body_len <= wire_bytes.size());
        raw_frames.emplace_back(wire_bytes.data() + pos, 4 + body_len);
        bodies.emplace_back(wire_bytes.data() + pos + 4, body_len);
        pos += 4 + body_len;
    }
    assert(pos == wire_bytes.size());
    assert(bodies.size() == 9);

    // Frames 0..4: Golden Requests
    std::vector<Request> decoded_reqs;
    for (size_t i = 0; i < 5; ++i) {
        auto req_res = Protocol::DecodeRequestBody(bodies[i]);
        assert(req_res.has_value());
        std::vector<uint8_t> reencoded;
        Protocol::EncodeRequestFrame(reencoded, *req_res);
        assert(reencoded.size() == raw_frames[i].size());
        assert(std::memcmp(reencoded.data(), raw_frames[i].data(), reencoded.size()) == 0);
        decoded_reqs.push_back(std::move(*req_res));
    }

    assert(decoded_reqs[0].req_id == 1 && decoded_reqs[0].opcode == Opcode::Ping && decoded_reqs[0].payload.empty());
    assert(decoded_reqs[1].req_id == 2 && decoded_reqs[1].opcode == Opcode::ListSchema && decoded_reqs[1].payload.size() == 1);
    assert(decoded_reqs[2].req_id == 3 && decoded_reqs[2].opcode == Opcode::RowInsert);
    assert(decoded_reqs[3].req_id == 4 && decoded_reqs[3].opcode == Opcode::Subscribe);
    assert(decoded_reqs[4].req_id == 5 && decoded_reqs[4].opcode == Opcode::Unsubscribe);

    // Frames 5..6: Golden Responses
    assert(!Protocol::IsPushBody(bodies[5]));
    auto resp0 = Protocol::DecodeResponseBody(bodies[5]);
    assert(resp0.has_value());
    assert(resp0->req_id == 1 && resp0->status == ErrorCode::Ok && resp0->exec_us == 42 && resp0->flags == 0);
    assert(std::string(resp0->payload.begin(), resp0->payload.end()) == "PONG");
    {
        std::vector<uint8_t> reencoded;
        Protocol::EncodeResponseFrame(reencoded, *resp0);
        assert(reencoded.size() == raw_frames[5].size());
        assert(std::memcmp(reencoded.data(), raw_frames[5].data(), reencoded.size()) == 0);
    }

    assert(!Protocol::IsPushBody(bodies[6]));
    auto resp1 = Protocol::DecodeResponseBody(bodies[6]);
    assert(resp1.has_value());
    assert(resp1->req_id == 9 && resp1->status == ErrorCode::KeyNotFound && resp1->exec_us == 17 && resp1->flags == 0);
    assert(std::string(resp1->payload.begin(), resp1->payload.end()) == "not found");
    {
        std::vector<uint8_t> reencoded;
        Protocol::EncodeResponseFrame(reencoded, *resp1);
        assert(reencoded.size() == raw_frames[6].size());
        assert(std::memcmp(reencoded.data(), raw_frames[6].data(), reencoded.size()) == 0);
    }

    // Frames 7..8: Golden PushFrames
    assert(Protocol::IsPushBody(bodies[7]));
    auto push0 = Protocol::DecodePushBody(bodies[7]);
    assert(push0.has_value());
    assert(push0->event_type == PushEventType::TableDelta && push0->lsn == 2 &&
           push0->table_id == 0 && push0->flags == 0);
    {
        WbinReader r(push0->payload);
        bool truncated = true;
        uint32_t ins_cnt = 0;
        std::span<const uint8_t> ins_rows;
        uint32_t del_cnt = 1;
        std::span<const uint8_t> del_rows;
        assert(r.ReadBool(truncated) && !truncated);
        assert(r.ReadU32(ins_cnt) && ins_cnt == 1);
        assert(r.ReadBytesSpan(ins_rows) && ins_rows.size() == 37);
        assert(r.ReadU32(del_cnt) && del_cnt == 0);
        assert(r.ReadBytesSpan(del_rows) && del_rows.empty());
        assert(r.Eof());

        std::vector<uint8_t> reencoded;
        Protocol::EncodePushFrame(reencoded, *push0);
        assert(reencoded.size() == raw_frames[7].size());
        assert(std::memcmp(reencoded.data(), raw_frames[7].data(), reencoded.size()) == 0);
    }

    assert(Protocol::IsPushBody(bodies[8]));
    auto push1 = Protocol::DecodePushBody(bodies[8]);
    assert(push1.has_value());
    assert(push1->event_type == PushEventType::TableSnapshot && push1->lsn == 1 &&
           push1->table_id == 0 && push1->flags == 0);
    {
        WbinReader r(push1->payload);
        uint32_t row_cnt = 0;
        assert(r.ReadU32(row_cnt) && row_cnt == 1);
        assert(r.Remaining() == 37);

        std::vector<uint8_t> reencoded;
        Protocol::EncodePushFrame(reencoded, *push1);
        assert(reencoded.size() == raw_frames[8].size());
        assert(std::memcmp(reencoded.data(), raw_frames[8].data(), reencoded.size()) == 0);
    }

    // End-to-end dispatch of decoded golden requests against an Engine recovered from v0.2.0 fixtures
    ScopedTempDir eng_dir("whiskdb_compat_wire_eng");
    CopyDirRecursive(FixturesDir() / "v020_snapshot", eng_dir.Path());
    EngineOptions opts;
    opts.data_dir = eng_dir.Path();
    opts.durability = DurabilityMode::Relaxed;
    auto eng_res = Engine::Open(opts);
    assert(eng_res.has_value());
    auto& eng = **eng_res;

    size_t pushes_received = 0;
    PushSink sink = [&](SharedPayload) { ++pushes_received; };

    auto h_ping = eng.HandleRequest(100, decoded_reqs[0], sink);
    assert(h_ping.response.IsOk());
    assert(std::string(h_ping.response.payload.begin(), h_ping.response.payload.end()) == "PONG");

    auto h_schema = eng.HandleRequest(100, decoded_reqs[1], sink);
    assert(h_schema.response.IsOk());
    {
        WbinReader sr(h_schema.response.payload);
        uint32_t table_cnt = 0;
        assert(sr.ReadU32(table_cnt) && table_cnt == 3);
    }

    auto h_ins = eng.HandleRequest(100, decoded_reqs[2], sink);
    assert(h_ins.response.IsOk());
    assert(eng.Store().TableRowCount(0) == 4);
    {
        uint8_t buf[128]{};
        const size_t n4 = eng.Store().GetRowByPkU64(0, 4, buf, sizeof(buf));
        assert(n4 == 37);
        VerifyMetricsRow(eng.Store().GetTable(0)->Schema(), std::span<const uint8_t>(buf, n4),
                         4, false, -7, 1700000004000LL, 0x00FF00FFU, 0.5f, 42.0);
    }

    auto h_sub = eng.HandleRequest(100, decoded_reqs[3], sink);
    assert(h_sub.response.IsOk());
    assert(h_sub.post_reply_pushes.size() == 1);
    for (auto& p : h_sub.post_reply_pushes) {
        if (p.sink) p.sink(std::move(p.body));
    }
    assert(pushes_received == 1);

    auto h_unsub = eng.HandleRequest(100, decoded_reqs[4], sink);
    assert(h_unsub.response.IsOk());
    assert(!eng.Subscriptions().HasSubscribers(0));
}

} // namespace

int main() {
    TestGoldenSnapshotOnly();
    TestGoldenSnapshotPlusWalReplay();
    TestGoldenStandaloneWalReplay();
    TestGoldenWireFrames();
    std::cout << "All test_format_compat tests passed!\n";
    return 0;
}
