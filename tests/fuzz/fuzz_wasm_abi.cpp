#include "store/datastore.hpp"
#include "store/types.hpp"
#include "store/wbin.hpp"
#include "wasm/host_abi.hpp"
#include "wasm/module_registry.hpp"
#include "wasm/wasm_runtime.hpp"

#include <wasmtime.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr size_t kMaxWasmInputBytes = 65536;
constexpr size_t kMaxFuzzCallsPerModule = 4;
constexpr size_t kMaxHostAbiOpsPerInput = 16;

constexpr uint8_t kWasmI32 = 0x7FU;
constexpr uint8_t kWasmI64 = 0x7EU;

void AppendUleb128(std::vector<uint8_t>& out, uint32_t value) {
    do {
        uint8_t byte = static_cast<uint8_t>(value & 0x7FU);
        value >>= 7U;
        if (value != 0U) {
            byte |= 0x80U;
        }
        out.push_back(byte);
    } while (value != 0U);
}

void AppendSection(std::vector<uint8_t>& out, uint8_t section_id, const std::vector<uint8_t>& payload) {
    out.push_back(section_id);
    AppendUleb128(out, static_cast<uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
}

void AppendName(std::vector<uint8_t>& out, std::string_view name) {
    AppendUleb128(out, static_cast<uint32_t>(name.size()));
    out.insert(out.end(), name.begin(), name.end());
}

struct AbiImportSpec {
    std::string_view name;
    uint32_t type_idx;
};

// Builds a minimal valid WASM module that exports 1 page of linear memory and directly
// re-exports WhiskDB host ABI imports so the fuzzer can invoke them with hostile offsets.
std::vector<uint8_t> BuildAbiHarnessWasm() {
    std::vector<uint8_t> wasm = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};

    // Type section (id = 1)
    std::vector<uint8_t> type_sec;
    AppendUleb128(type_sec, 7);
    auto add_type = [&type_sec](std::initializer_list<uint8_t> params,
                                std::initializer_list<uint8_t> results) {
        type_sec.push_back(0x60U);
        AppendUleb128(type_sec, static_cast<uint32_t>(params.size()));
        for (const uint8_t p : params) {
            type_sec.push_back(p);
        }
        AppendUleb128(type_sec, static_cast<uint32_t>(results.size()));
        for (const uint8_t r : results) {
            type_sec.push_back(r);
        }
    };

    // 0: (i32, i32) -> i32
    add_type({kWasmI32, kWasmI32}, {kWasmI32});
    // 1: (i32, i32, i32) -> i32
    add_type({kWasmI32, kWasmI32, kWasmI32}, {kWasmI32});
    // 2: (i32, i32, i32, i32) -> i32
    add_type({kWasmI32, kWasmI32, kWasmI32, kWasmI32}, {kWasmI32});
    // 3: (i32, i64, i32, i32) -> i32
    add_type({kWasmI32, kWasmI64, kWasmI32, kWasmI32}, {kWasmI32});
    // 4: (i32) -> i32
    add_type({kWasmI32}, {kWasmI32});
    // 5: (i32) -> ()
    add_type({kWasmI32}, {});
    // 6: (i32, i32, i32) -> ()
    add_type({kWasmI32, kWasmI32, kWasmI32}, {});

    AppendSection(wasm, 1, type_sec);

    static constexpr std::array<AbiImportSpec, 13> kImports = {{
        {"table_id", 0},
        {"create_table", 0},
        {"last_error", 0},
        {"index_id", 1},
        {"row_insert", 1},
        {"rows_insert_batch", 1},
        {"table_scan_into", 1},
        {"iter_advance", 1},
        {"row_update_by_index", 2},
        {"row_delete_by_index", 2},
        {"row_get_pk", 3},
        {"table_scan", 4},
        {"log", 6},
    }};

    // Import section (id = 2)
    std::vector<uint8_t> import_sec;
    AppendUleb128(import_sec, static_cast<uint32_t>(kImports.size()));
    for (const AbiImportSpec& imp : kImports) {
        AppendName(import_sec, "whisk");
        AppendName(import_sec, imp.name);
        import_sec.push_back(0x00U); // func import
        AppendUleb128(import_sec, imp.type_idx);
    }
    AppendSection(wasm, 2, import_sec);

    // Memory section (id = 5): min 1 page (64 KiB), max 2 pages (128 KiB)
    std::vector<uint8_t> mem_sec = {0x01U, 0x01U, 0x01U, 0x02U};
    AppendSection(wasm, 5, mem_sec);

    // Export section (id = 7): export "memory" + each imported ABI function by name
    std::vector<uint8_t> export_sec;
    AppendUleb128(export_sec, static_cast<uint32_t>(kImports.size() + 1));
    AppendName(export_sec, "memory");
    export_sec.push_back(0x02U); // memory export
    AppendUleb128(export_sec, 0);
    for (uint32_t i = 0; i < static_cast<uint32_t>(kImports.size()); ++i) {
        AppendName(export_sec, kImports[i].name);
        export_sec.push_back(0x00U); // func export
        AppendUleb128(export_sec, i);
    }
    AppendSection(wasm, 7, export_sec);

    return wasm;
}

const database::WasmRuntime* GetFuzzRuntime() {
    static const std::unique_ptr<database::WasmRuntime> runtime = []() -> std::unique_ptr<database::WasmRuntime> {
        database::WasmConfig cfg;
        cfg.max_memory_mb = 4;
        cfg.max_exec_ms = 0; // no background epoch ticker thread; bounded deterministically via fuel
        cfg.enable_fuel = true;
        cfg.max_fuel = 100'000;
        auto res = database::WasmRuntime::Create(cfg);
        if (!res) {
            return nullptr;
        }
        return std::move(*res);
    }();
    return runtime.get();
}

const database::CompiledModule* GetAbiHarnessModule(const database::WasmRuntime& runtime) {
    static const std::unique_ptr<database::CompiledModule> harness =
        [&runtime]() -> std::unique_ptr<database::CompiledModule> {
        const std::vector<uint8_t> wasm = BuildAbiHarnessWasm();
        auto res = runtime.CompileModule(wasm);
        if (!res) {
            return nullptr;
        }
        return std::make_unique<database::CompiledModule>(std::move(*res));
    }();
    return harness.get();
}

void SeedDatastore(database::Datastore& db) {
    auto tid_res = db.CreateTable(
        "items",
        {
            database::ColumnDef{"id", database::ColumnType::U64, false, true, false},
            database::ColumnDef{"val", database::ColumnType::U64, false, false, false},
            database::ColumnDef{"note", database::ColumnType::String, true, false, false},
        });
    if (tid_res) {
        const database::Table* tbl = db.GetTable(*tid_res);
        if (tbl != nullptr) {
            const std::vector<database::Value> row = {
                uint64_t{1}, uint64_t{42}, std::string{"seed"}};
            if (auto w = database::EncodeRowValuesToWbin(tbl->Schema(), row)) {
                (void)db.InsertRow(*tid_res, *w);
            }
        }
    }
}

int32_t ReadI32Le(std::span<const uint8_t> buf, size_t& pos) noexcept {
    if (pos + 4 > buf.size()) {
        return 0;
    }
    int32_t v = 0;
    std::memcpy(&v, buf.data() + pos, 4);
    pos += 4;
    return v;
}

int64_t ReadI64Le(std::span<const uint8_t> buf, size_t& pos) noexcept {
    if (pos + 8 > buf.size()) {
        return 0;
    }
    int64_t v = 0;
    std::memcpy(&v, buf.data() + pos, 8);
    pos += 8;
    return v;
}

void InvokeExport(wasmtime_context_t* sctx,
                  const wasmtime_instance_t& instance,
                  std::string_view fn_name,
                  std::span<const wasmtime_val_t> args,
                  std::span<wasmtime_val_t> results) {
    wasmtime_extern_t ext{};
    if (!wasmtime_instance_export_get(sctx, &instance, fn_name.data(), fn_name.size(), &ext) ||
        ext.kind != WASMTIME_EXTERN_FUNC) {
        return;
    }

    wasm_trap_t* trap = nullptr;
    wasmtime_error_t* err = wasmtime_func_call(
        sctx,
        &ext.of.func,
        args.empty() ? nullptr : args.data(),
        args.size(),
        results.empty() ? nullptr : results.data(),
        results.size(),
        &trap);
    if (err != nullptr) {
        wasmtime_error_delete(err);
    }
    if (trap != nullptr) {
        wasm_trap_delete(trap);
    }
}

void FuzzHostAbiCalls(const database::WasmRuntime& runtime, std::span<const uint8_t> buf) {
    const database::CompiledModule* harness = GetAbiHarnessModule(runtime);
    if (harness == nullptr || !harness->instance_pre) {
        return;
    }

    database::Datastore db;
    SeedDatastore(db);
    database::ModuleLogBuffer log_buf(32);

    database::WhiskCallContext call_ctx;
    call_ctx.db = &db;
    call_ctx.module_name = "abi_fuzz";
    call_ctx.session_id = 1;
    call_ctx.logs = &log_buf;

    auto store_res = runtime.CreateStore(&call_ctx, nullptr);
    if (!store_res) {
        return;
    }
    database::WasmtimeStorePtr store = std::move(*store_res);
    wasmtime_context_t* sctx = wasmtime_store_context(store.get());

    wasmtime_instance_t instance{};
    wasm_trap_t* trap = nullptr;
    wasmtime_error_t* err = wasmtime_instance_pre_instantiate(
        harness->instance_pre.get(), sctx, &instance, &trap);
    if (err != nullptr) {
        wasmtime_error_delete(err);
        return;
    }
    if (trap != nullptr) {
        wasm_trap_delete(trap);
        return;
    }

    wasmtime_extern_t mem_ext{};
    if (!wasmtime_instance_export_get(sctx, &instance, "memory", 6, &mem_ext) ||
        mem_ext.kind != WASMTIME_EXTERN_MEMORY) {
        return;
    }
    call_ctx.memory = mem_ext.of.memory;
    call_ctx.has_memory = true;
    call_ctx.RefreshMemory(sctx);

    // Copy fuzzer bytes into guest linear memory at offset 0 so in-bounds pointers see fuzzed data
    if (call_ctx.mem_data != nullptr && call_ctx.mem_size > 0) {
        const size_t copy_len = std::min(buf.size(), call_ctx.mem_size);
        std::memcpy(call_ctx.mem_data, buf.data(), copy_len);
    }

    size_t pos = 0;
    size_t ops = 0;
    while (pos < buf.size() && ops < kMaxHostAbiOpsPerInput) {
        const uint8_t op = buf[pos++] % 13U;
        ++ops;
        runtime.PrepareCall(sctx);

        auto make_i32 = [](int32_t v) {
            wasmtime_val_t val{};
            val.kind = WASMTIME_I32;
            val.of.i32 = v;
            return val;
        };
        auto make_i64 = [](int64_t v) {
            wasmtime_val_t val{};
            val.kind = WASMTIME_I64;
            val.of.i64 = v;
            return val;
        };

        std::array<wasmtime_val_t, 1> res1{};
        res1[0].kind = WASMTIME_I32;

        switch (op) {
            case 0: {
                const std::array<wasmtime_val_t, 2> args = {
                    make_i32(ReadI32Le(buf, pos)), make_i32(ReadI32Le(buf, pos))};
                InvokeExport(sctx, instance, "table_id", args, res1);
                break;
            }
            case 1: {
                const std::array<wasmtime_val_t, 2> args = {
                    make_i32(ReadI32Le(buf, pos)), make_i32(ReadI32Le(buf, pos))};
                InvokeExport(sctx, instance, "create_table", args, res1);
                break;
            }
            case 2: {
                const std::array<wasmtime_val_t, 2> args = {
                    make_i32(ReadI32Le(buf, pos)), make_i32(ReadI32Le(buf, pos))};
                InvokeExport(sctx, instance, "last_error", args, res1);
                break;
            }
            case 3: {
                const std::array<wasmtime_val_t, 3> args = {
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos))};
                InvokeExport(sctx, instance, "index_id", args, res1);
                break;
            }
            case 4: {
                const std::array<wasmtime_val_t, 3> args = {
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos))};
                InvokeExport(sctx, instance, "row_insert", args, res1);
                break;
            }
            case 5: {
                const std::array<wasmtime_val_t, 3> args = {
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos))};
                InvokeExport(sctx, instance, "rows_insert_batch", args, res1);
                break;
            }
            case 6: {
                const std::array<wasmtime_val_t, 3> args = {
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos))};
                InvokeExport(sctx, instance, "table_scan_into", args, res1);
                break;
            }
            case 7: {
                const std::array<wasmtime_val_t, 3> args = {
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos))};
                InvokeExport(sctx, instance, "iter_advance", args, res1);
                break;
            }
            case 8: {
                const std::array<wasmtime_val_t, 4> args = {
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos))};
                InvokeExport(sctx, instance, "row_update_by_index", args, res1);
                break;
            }
            case 9: {
                const std::array<wasmtime_val_t, 4> args = {
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos))};
                InvokeExport(sctx, instance, "row_delete_by_index", args, res1);
                break;
            }
            case 10: {
                const std::array<wasmtime_val_t, 4> args = {
                    make_i32(ReadI32Le(buf, pos)),
                    make_i64(ReadI64Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos))};
                InvokeExport(sctx, instance, "row_get_pk", args, res1);
                break;
            }
            case 11: {
                const std::array<wasmtime_val_t, 1> args = {make_i32(ReadI32Le(buf, pos))};
                InvokeExport(sctx, instance, "table_scan", args, res1);
                break;
            }
            default: {
                const std::array<wasmtime_val_t, 3> args = {
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos)),
                    make_i32(ReadI32Le(buf, pos))};
                InvokeExport(sctx, instance, "log", args, {});
                break;
            }
        }
    }

    call_ctx.CloseAllIterators();
}

void FuzzRawWasmModule(const database::WasmRuntime& runtime, std::span<const uint8_t> buf) {
    database::Datastore db;
    SeedDatastore(db);
    database::ModuleRegistry registry(runtime);

    auto pub_res = registry.Publish(db, "fuzz_mod", buf);
    if (!pub_res) {
        return;
    }

    std::vector<uint8_t> out_result;
    const std::span<const uint8_t> call_args =
        buf.subspan(0, std::min<size_t>(buf.size(), 64));

    const size_t call_limit = std::min(pub_res->exported_funcs.size(), kMaxFuzzCallsPerModule);
    for (size_t i = 0; i < call_limit; ++i) {
        out_result.clear();
        (void)registry.Call(db, "fuzz_mod", pub_res->exported_funcs[i], call_args, out_result, 1);
    }

    (void)registry.GetDetails("fuzz_mod", false);
    (void)registry.GetLogs("fuzz_mod", 16);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0 || size > kMaxWasmInputBytes) {
        return 0;
    }

    const database::WasmRuntime* runtime = GetFuzzRuntime();
    if (runtime == nullptr) {
        return 0;
    }

    const std::span<const uint8_t> buf(data, size);
    const bool has_wasm_magic =
        buf.size() >= 4 &&
        buf[0] == 0x00U && buf[1] == 0x61U && buf[2] == 0x73U && buf[3] == 0x6DU;

    if (has_wasm_magic) {
        FuzzRawWasmModule(*runtime, buf);
    } else {
        FuzzHostAbiCalls(*runtime, buf);
    }

    return 0;
}
