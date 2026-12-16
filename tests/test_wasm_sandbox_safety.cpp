#include "engine.hpp"
#include "store/wbin.hpp"
#include "wasm/module_registry.hpp"
#include "wasm/wasm_runtime.hpp"
#include "wasm_test_helper.hpp"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using namespace database;

namespace {

void TestMaliciousAbiLayout() {
    auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
    assert(eng_res.has_value());
    auto& eng = **eng_res;

    // Case A: whisk_abi_layout returns 0x7FFFFFF0
    {
        const std::string src = R"CPP(
#include <stdint.h>
extern "C" __attribute__((used, visibility("default")))
int32_t whisk_abi_layout() { return 0x7FFFFFF0; }
extern "C" __attribute__((used, visibility("default")))
int32_t ping(int32_t, int32_t) { return 0; }
)CPP";
        auto wasm = test_util::CompileWasmFromSource(src, "bad_layout_1");
        assert(wasm.has_value());
        auto pub = eng.PublishModule("bad1", *wasm);
        assert(!pub.has_value());
        assert(pub.error().code() == ErrorCode::WasmMemoryOutOfBounds);
    }

    // Case B: whisk_abi_layout returns 0xFFFFFFFF (-1)
    {
        const std::string src = R"CPP(
#include <stdint.h>
extern "C" __attribute__((used, visibility("default")))
int32_t whisk_abi_layout() { return -1; }
extern "C" __attribute__((used, visibility("default")))
int32_t ping(int32_t, int32_t) { return 0; }
)CPP";
        auto wasm = test_util::CompileWasmFromSource(src, "bad_layout_2");
        assert(wasm.has_value());
        auto pub = eng.PublishModule("bad2", *wasm);
        assert(!pub.has_value());
        assert(pub.error().code() == ErrorCode::WasmMemoryOutOfBounds);
    }
}

void TestSandboxIsolationTrapsTimeoutsAndAbiGuards() {
    WasmConfig cfg;
    cfg.max_exec_ms = 100;
    auto eng_res = Engine::Open(EngineOptions{
        .durability = DurabilityMode::Ephemeral,
        .wasm_config = cfg,
    });
    assert(eng_res.has_value());
    auto& eng = **eng_res;

    auto tid_res = eng.CreateTable("items", {
        {"id", ColumnType::U64, false, true, false},
        {"val", ColumnType::U64, false, false, false},
    });
    assert(tid_res.has_value());
    const TableId tid = *tid_res;

    auto blob_tid_res = eng.CreateTable("blobs", {
        {"id", ColumnType::U64, false, true, false},
        {"body", ColumnType::String, false, false, false},
    });
    assert(blob_tid_res.has_value());

    const std::string src = R"CPP(
#include "whisk_guest.hpp"

#pragma pack(push, 1)
struct Item {
    uint64_t id;
    uint64_t val;
};
#pragma pack(pop)

static whisk::Table<Item> g_items("items", "pk_id");

extern "C" __attribute__((used, visibility("default")))
void bad_sig([[maybe_unused]] int a, [[maybe_unused]] int b,
             [[maybe_unused]] int c, [[maybe_unused]] int d) {}

WHISK_FUNC(noop) {
    return whisk::ok();
}

WHISK_FUNC(write_then_trap) {
    Item it{100, 999};
    const int32_t rc = g_items.Insert(it);
    if (rc < 0) return rc;
    __builtin_trap();
    return 0;
}

WHISK_FUNC(write_then_loop) {
    Item it{200, 888};
    const int32_t rc = g_items.Insert(it);
    if (rc < 0) return rc;
    volatile uint64_t spin = 0;
    while (true) {
        spin = spin + 1;
    }
    return 0;
}

WHISK_FUNC(check_oob_ptrs) {
    const int32_t tid = g_items.Id();
    const int32_t rc1 = whisk_row_insert(tid, 0x7FFFFFF0, 100);
    const int32_t rc2 = whisk_row_get_pk(tid, 1, -1, 100);
    uint8_t out[8]{};
    whisk::Writer w(out, sizeof(out));
    w.WriteAll(rc1, rc2);
    return whisk::SetResult(w.Data(), static_cast<uint32_t>(w.Size()));
}

WHISK_FUNC(iter_flood) {
    const int32_t tid = g_items.Id();
    int32_t iters[70]{};
    int32_t opened = 0;
    int32_t fail_rc = 0;
    for (int i = 0; i < 70; ++i) {
        const int32_t id = whisk_table_scan(tid);
        if (id < 0) {
            fail_rc = id;
            break;
        }
        iters[opened++] = id;
    }
    for (int i = 0; i < opened; ++i) {
        whisk_iter_close(iters[i]);
    }
    uint8_t out[8]{};
    whisk::Writer w(out, sizeof(out));
    w.WriteAll(opened, fail_rc);
    return whisk::SetResult(w.Data(), static_cast<uint32_t>(w.Size()));
}

WHISK_FUNC(same_tx_blob_readback) {
    const int32_t btid = whisk_table_id(whisk::PtrToI32("blobs"), 5);
    const int32_t pk_iid = whisk_index_id(btid, whisk::PtrToI32("pk_id"), 5);

    static uint8_t row_buf[3072];
    static char big_str[2500];
    for (int i = 0; i < 2500; ++i) {
        big_str[i] = static_cast<char>('A' + (i % 26));
    }

    whisk::Writer rw(row_buf, sizeof(row_buf));
    rw.Write<uint64_t>(777);
    rw.Write(whisk::Str(big_str, 2500));
    const int32_t ins = whisk_row_insert(btid, whisk::PtrToI32(rw.Data()), static_cast<int32_t>(rw.Size()));
    if (ins < 0) return ins;

    uint64_t key = 777;
    const int32_t iter = whisk_index_scan_point(btid, pk_iid, whisk::PtrToI32(&key), sizeof(key));
    if (iter < 0) return iter;

    static uint8_t read_buf[3072];
    const int32_t adv = whisk_iter_advance(iter, whisk::PtrToI32(read_buf), sizeof(read_buf));
    whisk_iter_close(iter);
    if (adv < 0) return adv;
    const int32_t nbytes = adv & whisk_abi::kIterLenMask;
    whisk::Reader rd(read_buf, static_cast<size_t>(nbytes));
    uint64_t got_id = 0;
    whisk::Str got_body;
    if (!rd.ReadAll(got_id, got_body)) return -1;
    if (got_id != 777 || got_body != whisk::Str(big_str, 2500)) return -2;
    return whisk::ok(got_body);
}

WHISK_TEST(isolated_check) {
    WHISK_ASSERT_EQ(1 + 1, 2);
    return whisk::ok("ok");
}
)CPP";

    auto wasm = test_util::CompileWasmFromSource(src, "sandbox_safety");
    assert(wasm.has_value());
    auto pub = eng.PublishModule("safety", *wasm);
    assert(pub.has_value());

    // 2. Wrong export signature excluded (NotFound, zero UB)
    auto bad_res = eng.CallWhisk("safety", "bad_sig");
    assert(!bad_res.has_value());
    assert(bad_res.error().code() == ErrorCode::NotFound);

    // 3. Trap after DB write -> WasmTrap, DB rolled back, next call re-instantiates cleanly
    auto trap_res = eng.CallWhisk("safety", "write_then_trap");
    assert(!trap_res.has_value());
    assert(trap_res.error().code() == ErrorCode::WasmTrap);
    assert(eng.Store().TableRowCount(tid) == 0);
    assert(eng.CallWhisk("safety", "noop").has_value());

    // 4. Infinite loop after DB write with max_exec_ms=100 -> Timeout, DB rolled back, server live
    auto loop_res = eng.CallWhisk("safety", "write_then_loop");
    assert(!loop_res.has_value());
    assert(loop_res.error().code() == ErrorCode::Timeout);
    assert(eng.Store().TableRowCount(tid) == 0);
    assert(eng.CallWhisk("safety", "noop").has_value());

    // 5. OOB host ABI pointers -> -WasmMemoryOutOfBounds
    auto oob_res = eng.CallWhisk("safety", "check_oob_ptrs");
    assert(oob_res.has_value() && oob_res->size() == 8);
    {
        WbinReader r(*oob_res);
        int32_t rc1 = 0, rc2 = 0;
        assert(r.ReadI32(rc1) && r.ReadI32(rc2));
        assert(rc1 == -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds));
        assert(rc2 == -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds));
    }

    // 6. Iterator flood (>64 iterators) -> capped at 64 (-OutOfMemory)
    auto flood_res = eng.CallWhisk("safety", "iter_flood");
    assert(flood_res.has_value() && flood_res->size() == 8);
    {
        WbinReader r(*flood_res);
        int32_t opened = 0, fail_rc = 0;
        assert(r.ReadI32(opened) && r.ReadI32(fail_rc));
        assert(opened == 64);
        assert(fail_rc == -static_cast<int32_t>(ErrorCode::OutOfMemory));
    }

    // 7. WHISK_TEST isolation -> blocked from CallWhisk (NotFound), runs cleanly via CallWhiskTest
    auto test_blocked = eng.CallWhisk("safety", "test_isolated_check");
    assert(!test_blocked.has_value());
    assert(test_blocked.error().code() == ErrorCode::NotFound);

    auto test_ok = eng.CallWhiskTest("safety", "test_isolated_check");
    assert(test_ok.has_value());
    assert(std::string(test_ok->begin(), test_ok->end()) == "ok");

    // 8. Same-tx >2 KiB blob insert + index_scan_point readback
    auto blob_res = eng.CallWhisk("safety", "same_tx_blob_readback");
    assert(blob_res.has_value() && blob_res->size() == 2500);
    for (size_t i = 0; i < 2500; ++i) {
        assert((*blob_res)[i] == static_cast<uint8_t>('A' + (i % 26)));
    }
}

void TestGuestSdkV21ErgonomicsAndEpoch() {
    auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
    assert(eng_res.has_value());
    auto& eng = **eng_res;

    const std::string src = R"CPP(
#include "whisk_guest.hpp"

struct Player {
    uint64_t id;
    int64_t score;
    uint32_t pad_align;
};

struct Note {
    uint64_t id;
    whisk::Str title;
};

WHISK_TABLE(g_players, "players", Player,
    WHISK_PK_AUTO(Player, id),
    WHISK_COL(Player, score),
    WHISK_COL(Player, pad_align)
);

WHISK_TABLE(g_notes, "notes", Note,
    WHISK_PK_AUTO(Note, id),
    WHISK_COL(Note, title)
);

WHISK_FUNC(setup_and_crud) {
    if (g_players.ensure_exists() < 0) return -1;
    if (g_players.ensure_index("idx_score", "score", whisk::IndexKind::BTree) < 0) return -2;
    if (g_notes.ensure_exists() < 0) return -3;

    Player p1{0, 100, 7};
    if (g_players.insert(p1) < 0) return -4;
    if (p1.id != 1) return -5;

    Player p2{0, 200, 9};
    if (g_players.insert(p2) < 0) return -6;
    if (p2.id != 2) return -7;

    auto found = g_players.find(1);
    if (!found.has_value() || found->score != 100) return -8;

    p1.score = 150;
    if (g_players.update(p1) != 1) return -9;
    auto found2 = g_players.find(1);
    if (!found2.has_value() || found2->score != 150) return -10;

    auto batch = g_players.load_all<16>();
    if (!batch.ok() || batch.size() != 2) return -11;
    for (auto& row : batch) {
        row.score += 10;
    }
    if (batch.commit() != 2) return -12;

    auto after_batch = g_players.find(2);
    if (!after_batch.has_value() || after_batch->score != 210) return -13;

    if (g_players.erase(1) != 1) return -14;
    if (g_players.find(1).has_value()) return -15;

    Note n{0, whisk::Str("hello-v21")};
    if (g_notes.insert(n) < 0 || n.id != 1) return -16;
    auto nfound = g_notes.find(n.id);
    if (!nfound.has_value() || nfound->title != "hello-v21") return -17;

    return whisk::ok(p2.id);
}

WHISK_FUNC(insert_player_score) {
    whisk::Reader r(_args_ptr, _args_len);
    int64_t score = 0;
    if (!r.Read(score)) return -1;
    if (g_players.ensure_exists() < 0) return -2;
    Player p{0, score, 1};
    if (g_players.insert(p) < 0) return -3;
    return whisk::ok(p.id);
}

WHISK_FUNC(oversized_result) {
    static uint8_t big[65 * 1024]{};
    const int32_t rc = whisk::SetResult(big, sizeof(big));
    return rc; // must be negative error!
}

WHISK_EXPORT_META(
    whisk::fn_meta<uint64_t>("insert_player_score", whisk::args(whisk::arg<int64_t>("score"))),
    whisk::fn_meta<uint64_t>("setup_and_crud")
)
)CPP";

    auto wasm = test_util::CompileWasmFromSource(src, "sdk_v21_test");
    assert(wasm.has_value());
    auto pub = eng.PublishModule("sdk21", *wasm);
    assert(pub.has_value());

    // Verify WHISK_EXPORT_META via GetModuleFuncMeta
    auto meta_res = eng.GetModuleFuncMeta("sdk21");
    assert(meta_res.has_value());
    assert(meta_res->size() == 2);
    assert((*meta_res)[0].name == "insert_player_score");
    assert((*meta_res)[0].args.size() == 1);
    assert((*meta_res)[0].args[0].name == "score");
    assert((*meta_res)[0].args[0].type == ColumnType::I64);
    assert((*meta_res)[0].return_type == ColumnType::U64);

    // Run setup_and_crud
    auto crud_res = eng.CallWhisk("sdk21", "setup_and_crud");
    assert(crud_res.has_value() && crud_res->size() == 8);
    {
        WbinReader r(*crud_res);
        uint64_t p2_id = 0;
        assert(r.ReadU64(p2_id) && p2_id == 2);
    }

    // Schema-epoch invalidation after DropTable + recreate
    auto old_tid = eng.Store().FindTableId("players");
    assert(old_tid.has_value());
    assert(eng.DropTable(*old_tid).has_value());

    std::vector<uint8_t> score_args;
    {
        WbinWriter w(score_args);
        w.WriteI64(777);
    }
    auto after_drop = eng.CallWhisk("sdk21", "insert_player_score", score_args);
    assert(after_drop.has_value() && after_drop->size() == 8);
    {
        WbinReader r(*after_drop);
        uint64_t new_id = 0;
        assert(r.ReadU64(new_id) && new_id == 1);
    }
    auto new_tid = eng.Store().FindTableId("players");
    assert(new_tid.has_value());
    assert(eng.Store().TableRowCount(*new_tid) == 1);

    // SetResult > 64 KiB returns error
    auto big_res = eng.CallWhisk("sdk21", "oversized_result");
    assert(!big_res.has_value());
}

} // namespace

int main() {
    TestMaliciousAbiLayout();
    TestSandboxIsolationTrapsTimeoutsAndAbiGuards();
    TestGuestSdkV21ErgonomicsAndEpoch();
    std::cout << "All test_wasm_sandbox_safety tests passed!\n";
    return 0;
}
