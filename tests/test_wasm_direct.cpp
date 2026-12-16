#include "store/datastore.hpp"
#include "store/wbin.hpp"
#include "wasm/module_registry.hpp"
#include "wasm/wasm_runtime.hpp"
#include "wasm_test_helper.hpp"

#include <cassert>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using namespace database;

int main() {
    const std::string guest_src = R"CPP(
#include "whisk_guest.hpp"

#pragma pack(push, 1)
struct Drone {
    uint64_t id;
    double x;
    double y;
    float bat;
};
#pragma pack(pop)

static whisk::Table<Drone> g_drones("drones", "pk_id");
static Drone g_buf[512];

WHISK_FUNC(noop) {
    return 0;
}

WHISK_FUNC(update_pos) {
    whisk::Reader r(_args_ptr, _args_len);
    uint64_t id = 0;
    double dx = 0.0, dy = 0.0;
    if (!r.Read(id) || !r.Read(dx) || !r.Read(dy)) return -1;

    Drone d{};
    if (!g_drones.GetByPk(id, d)) return -2;
    d.x += dx;
    d.y += dy;
    d.bat -= 0.1f;
    if (g_drones.UpdateByIndex(g_drones.PkIndexId(), d) < 0) return -3;

    whisk::SetResultPod(d);
    return 0;
}

WHISK_FUNC(tick_all) {
    const int32_t n = g_drones.LoadAllInto(g_buf, 512);
    if (n < 0) return n;
    for (int32_t i = 0; i < n; ++i) {
        g_buf[i].x += 1.0;
        g_buf[i].y -= 0.5;
        g_buf[i].bat -= 0.01f;
    }
    const int32_t upd = g_drones.UpdateBatch(g_drones.PkIndexId(), g_buf, static_cast<size_t>(n));
    if (upd < 0) return upd;
    whisk::SetResultPod(upd);
    return 0;
}

WHISK_FUNC(trigger_trap) {
    __builtin_trap();
    return 0;
}
)CPP";

    const auto wasm_res = test_util::CompileWasmFromSource(guest_src, "drone_sim");
    assert(wasm_res.has_value());
    const auto& wasm_bytes = *wasm_res;

    const std::string cache_dir = (std::filesystem::temp_directory_path() / "whiskdb_v2_cwasm_cache").string();
    std::filesystem::remove_all(cache_dir);

    WasmConfig cfg;
    cfg.cache_dir = cache_dir;
    cfg.max_exec_ms = 2000;
    auto rt_res = WasmRuntime::Create(cfg);
    assert(rt_res.has_value());

    Datastore ds;
    auto tid_res = ds.CreateTable("drones", {
        ColumnDef{"id", ColumnType::U64, false, true, false},
        ColumnDef{"x", ColumnType::F64, false, false, false},
        ColumnDef{"y", ColumnType::F64, false, false, false},
        ColumnDef{"bat", ColumnType::F32, false, false, false},
    });
    assert(tid_res.has_value());
    const TableId tid = *tid_res;

    // Seed 256 drones
    ds.BeginTx();
    for (uint64_t i = 0; i < 256; ++i) {
        std::vector<uint8_t> row;
        WbinWriter w(row);
        w.WriteU64(i);
        w.WriteF64(static_cast<double>(i));
        w.WriteF64(0.0);
        w.WriteF32(100.0f);
        assert(ds.InsertRow(tid, row).has_value());
    }
    assert(ds.CommitTx(false).has_value());

    ModuleRegistry reg(**rt_res);
    auto pub_res = reg.Publish(ds, "sim", wasm_bytes);
    assert(pub_res.has_value());
    assert(pub_res->version == 1);
    auto* mod = reg.Find("sim");
    assert(mod != nullptr && mod->has_direct_abi_ptrs);

    // 1. Test noop
    std::vector<uint8_t> res_buf;
    assert(reg.Call(ds, "sim", "noop", {}, res_buf).has_value());
    assert(res_buf.empty());

    // 2. Test direct PK update_pos
    std::vector<uint8_t> args;
    {
        WbinWriter w(args);
        w.WriteU64(42);
        w.WriteF64(10.5);
        w.WriteF64(-3.5);
    }
    ds.BeginTx();
    assert(reg.Call(ds, "sim", "update_pos", args, res_buf).has_value());
    assert(ds.CommitTx(false).has_value());
    assert(res_buf.size() == 28);
    {
        WbinReader r(res_buf);
        uint64_t id = 0; double x = 0, y = 0; float bat = 0;
        assert(r.ReadU64(id) && r.ReadF64(x) && r.ReadF64(y) && r.ReadF32(bat));
        assert(id == 42 && std::abs(x - 52.5) < 1e-9 && std::abs(y - (-3.5)) < 1e-9);
    }

    // 3. Test bulk tick_all (256 rows scanned + updated in 1 WASM call!)
    ds.BeginTx();
    assert(reg.Call(ds, "sim", "tick_all", {}, res_buf).has_value());
    assert(ds.CommitTx(false).has_value());
    int32_t updated = 0;
    std::memcpy(&updated, res_buf.data(), 4);
    assert(updated == 256);

    uint8_t row_out[32]{};
    assert(ds.GetRowByPkU64(tid, 42, row_out, sizeof(row_out)) == 28);
    {
        WbinReader r(row_out, 28);
        uint64_t id = 0; double x = 0, y = 0;
        assert(r.ReadU64(id) && r.ReadF64(x) && r.ReadF64(y));
        assert(std::abs(x - 53.5) < 1e-9 && std::abs(y - (-4.0)) < 1e-9);
    }

    // 4. Test trap recovery: trap poisons instance, next call transparently re-instantiates!
    auto trap_res = reg.Call(ds, "sim", "trigger_trap", {}, res_buf);
    assert(!trap_res.has_value());
    assert(reg.Call(ds, "sim", "noop", {}, res_buf).has_value());

    // 5. Test .cwasm fast-boot reload speed
    auto t0 = std::chrono::steady_clock::now();
    ModuleRegistry reg2(**rt_res);
    auto pub2 = reg2.Publish(ds, "sim", wasm_bytes);
    auto t1 = std::chrono::steady_clock::now();
    assert(pub2.has_value());
    const auto load_us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    std::cout << "Cached .cwasm reload + instantiate time: " << load_us << " us\n";

    std::cout << "All test_wasm_direct tests passed!\n";
    return 0;
}
