#include "wasm/module_registry.hpp"
#include "common/sha256.hpp"
#include "store/wbin.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <limits>

namespace database {

namespace {

bool IsReservedExport(std::string_view name) noexcept {
    return name.starts_with("whisk_") || name.starts_with("__") || name == "_start" || name == "memory";
}

int64_t NowEpochUs() noexcept {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool IsValidColumnTypeU8(uint8_t v) noexcept {
    return v >= static_cast<uint8_t>(ColumnType::Bool) && v <= static_cast<uint8_t>(ColumnType::Bytes);
}

bool CheckFuncSig(const wasmtime_context_t* sctx,
                  const wasmtime_func_t& fn,
                  std::span<const wasm_valkind_t> expected_params,
                  std::span<const wasm_valkind_t> expected_results) noexcept {
    wasm_functype_t* fty = wasmtime_func_type(sctx, &fn);
    if (!fty) return false;

    bool ok = true;
    const wasm_valtype_vec_t* params = wasm_functype_params(fty);
    const wasm_valtype_vec_t* results = wasm_functype_results(fty);
    if (!params || !results ||
        params->size != expected_params.size() ||
        results->size != expected_results.size()) {
        ok = false;
    } else {
        for (size_t i = 0; i < expected_params.size(); ++i) {
            if (wasm_valtype_kind(params->data[i]) != expected_params[i]) {
                ok = false;
                break;
            }
        }
        if (ok) {
            for (size_t i = 0; i < expected_results.size(); ++i) {
                if (wasm_valtype_kind(results->data[i]) != expected_results[i]) {
                    ok = false;
                    break;
                }
            }
        }
    }

    wasm_functype_delete(fty);
    return ok;
}

Result<std::vector<FuncMeta>> ParseFuncMeta(std::span<const uint8_t> mem_slice) {
    WbinReader rd(mem_slice);
    uint32_t fn_count = 0;
    if (!rd.ReadU32(fn_count)) {
        return MAKE_ERROR(ErrorCode::WasmError, "Truncated whisk_func_meta header");
    }
    if (fn_count > 1024) {
        return MAKE_ERROR(ErrorCode::WasmError, "whisk_func_meta function count {} exceeds limit", fn_count);
    }

    std::vector<FuncMeta> metas;
    metas.reserve(fn_count);
    for (uint32_t i = 0; i < fn_count; ++i) {
        std::string_view fname;
        uint8_t nargs = 0;
        if (!rd.ReadStringView(fname) || fname.empty() || fname.size() > 256 || !rd.ReadU8(nargs)) {
            return MAKE_ERROR(ErrorCode::WasmError, "Malformed function entry in whisk_func_meta");
        }
        if (nargs > 64) {
            return MAKE_ERROR(ErrorCode::WasmError, "whisk_func_meta arg count {} exceeds limit", nargs);
        }

        FuncMeta fm;
        fm.name.assign(fname);
        fm.args.reserve(nargs);
        for (uint8_t a = 0; a < nargs; ++a) {
            std::string_view aname;
            uint8_t ctype = 0;
            if (!rd.ReadStringView(aname) || aname.empty() || aname.size() > 256 ||
                !rd.ReadU8(ctype) || !IsValidColumnTypeU8(ctype)) {
                return MAKE_ERROR(ErrorCode::WasmError, "Malformed arg entry in whisk_func_meta");
            }
            fm.args.push_back(FuncArgMeta{
                .name = std::string(aname),
                .type = static_cast<ColumnType>(ctype),
            });
        }

        uint8_t ret_type = 0;
        if (!rd.ReadU8(ret_type)) {
            return MAKE_ERROR(ErrorCode::WasmError, "Truncated return type in whisk_func_meta");
        }
        if (ret_type == 0) {
            fm.return_type = std::nullopt;
        } else if (IsValidColumnTypeU8(ret_type)) {
            fm.return_type = static_cast<ColumnType>(ret_type);
        } else {
            return MAKE_ERROR(ErrorCode::WasmError, "Invalid return type {} in whisk_func_meta", ret_type);
        }

        metas.push_back(std::move(fm));
    }

    return metas;
}

} // namespace

Result<void> ModuleRegistry::InstantiateInto(PersistentModule& mod) {
    mod.instantiated = false;
    mod.call_ctx = std::make_unique<WhiskCallContext>();
    mod.call_ctx->module_name = mod.name;
    mod.call_ctx->logs = &mod.logs;

    auto store_res = runtime_.CreateStore(mod.call_ctx.get(), nullptr);
    if (!store_res) return std::unexpected(store_res.error());
    mod.store = std::move(*store_res);

    wasmtime_context_t* sctx = wasmtime_store_context(mod.store.get());
    wasm_trap_t* trap = nullptr;
    wasmtime_error_t* err = wasmtime_instance_pre_instantiate(
        mod.instance_pre.get(), sctx, &mod.instance, &trap);
    if (err) return std::unexpected(WasmRuntime::TranslateError(err));
    if (trap) return std::unexpected(WasmRuntime::TranslateTrap(trap));

    // Cache exported linear memory handle once
    wasmtime_extern_t mem_ext{};
    if (wasmtime_instance_export_get(sctx, &mod.instance, "memory", 6, &mem_ext) &&
        mem_ext.kind == WASMTIME_EXTERN_MEMORY) {
        mod.call_ctx->memory = mem_ext.of.memory;
        mod.call_ctx->has_memory = true;
        mod.call_ctx->RefreshMemory(sctx);
    }

    // Reset all cached export handles & metadata before signature-verified discovery
    mod.exported_funcs.clear();
    mod.test_funcs.clear();
    mod.func_metas.clear();
    mod.func_handles.Clear();
    mod.test_func_handles.Clear();
    mod.init_fn.reset();
    mod.update_fn.reset();
    mod.on_connect_fn.reset();
    mod.on_disconnect_fn.reset();
    mod.tick_fn.reset();
    mod.alloc_fn.reset();
    mod.reset_heap_fn.reset();
    mod.result_ptr_fn.reset();
    mod.result_len_fn.reset();
    mod.has_direct_abi_ptrs = false;
    mod.has_schema_epoch = false;
    mod.args_buf_offset = 0;
    mod.args_buf_cap = 0;
    mod.result_buf_offset = 0;
    mod.result_buf_cap = 0;
    mod.result_len_offset = 0;
    mod.heap_offset_addr = 0;
    mod.schema_epoch_offset = 0;
    mod.min_direct_mem_size = 0;

    constexpr std::array<wasm_valkind_t, 0> kEmptySig{};
    constexpr std::array<wasm_valkind_t, 1> kOneI32{WASM_I32};
    constexpr std::array<wasm_valkind_t, 2> kTwoI32{WASM_I32, WASM_I32};

    auto get_func_checked = [&](std::string_view fn_name,
                                std::span<const wasm_valkind_t> expected_params,
                                std::span<const wasm_valkind_t> expected_results) -> std::optional<wasmtime_func_t> {
        wasmtime_extern_t ext{};
        if (wasmtime_instance_export_get(sctx, &mod.instance, fn_name.data(), fn_name.size(), &ext) &&
            ext.kind == WASMTIME_EXTERN_FUNC &&
            CheckFuncSig(sctx, ext.of.func, expected_params, expected_results)) {
            return ext.of.func;
        }
        return std::nullopt;
    };

    // Lifecycle & runtime support exports (strictly signature-checked!)
    mod.init_fn          = get_func_checked("__init__", kTwoI32, kOneI32);
    mod.update_fn        = get_func_checked("__update__", kTwoI32, kOneI32);
    mod.on_connect_fn    = get_func_checked("__on_connect__", kTwoI32, kOneI32);
    mod.on_disconnect_fn = get_func_checked("__on_disconnect__", kTwoI32, kOneI32);
    mod.tick_fn          = get_func_checked("__tick__", kTwoI32, kOneI32);
    mod.call_ctx->has_tick_fn = mod.tick_fn.has_value();
    mod.alloc_fn         = get_func_checked("whisk_alloc", kOneI32, kOneI32);
    mod.reset_heap_fn = get_func_checked("whisk_reset_heap", kEmptySig, kEmptySig);
    mod.result_ptr_fn = get_func_checked("whisk_result_ptr", kEmptySig, kOneI32);
    mod.result_len_fn = get_func_checked("whisk_result_len", kEmptySig, kOneI32);

    // Discover & partition user functions vs test_* functions, skipping any wrong-signature export!
    wasm_exporttype_vec_t exports{};
    wasmtime_module_exports(mod.module.get(), &exports);
    for (idx_t i = 0; i < exports.size; ++i) {
        const wasm_exporttype_t* exp = exports.data[i];
        const wasm_externtype_t* ext_type = wasm_exporttype_type(exp);
        if (wasm_externtype_kind(ext_type) != WASM_EXTERN_FUNC) continue;
        const wasm_name_t* name = wasm_exporttype_name(exp);
        if (!name || !name->data || name->size == 0) continue;

        std::string_view fn_name(name->data, name->size);
        if (IsReservedExport(fn_name)) continue;

        auto fn = get_func_checked(fn_name, kTwoI32, kOneI32);
        if (!fn) continue; // Skip non-(i32, i32) -> i32 exports so unchecked call can NEVER UB!

        std::string fn_str(fn_name);
        if (fn_name.starts_with("test_")) {
            mod.test_funcs.push_back(fn_str);
            mod.test_func_handles.Emplace(std::move(fn_str), *fn);
        } else {
            mod.exported_funcs.push_back(fn_str);
            mod.func_handles.Emplace(std::move(fn_str), *fn);
        }
    }
    wasm_exporttype_vec_delete(&exports);

    // Query & strictly validate direct guest ABI buffer layout ONCE (eliminates 4 trampolines per RPC!)
    if (auto abi_layout_fn = get_func_checked("whisk_abi_layout", kEmptySig, kOneI32);
        abi_layout_fn && mod.call_ctx->has_memory) {
        wasmtime_val_raw_t raw[1]{};
        wasm_trap_t* ltrap = nullptr;
        wasmtime_error_t* lerr = wasmtime_func_call_unchecked(sctx, &*abi_layout_fn, raw, 1, &ltrap);
        if (lerr) return std::unexpected(WasmRuntime::TranslateError(lerr));
        if (ltrap) return std::unexpected(WasmRuntime::TranslateTrap(ltrap));

        mod.call_ctx->RefreshMemory(sctx);
        const uint64_t mem_size = mod.call_ctx->mem_size;
        const uint32_t desc_off = static_cast<uint32_t>(raw[0].i32);
        if (static_cast<uint64_t>(desc_off) + 24ULL > mem_size) {
            return MAKE_ERROR(ErrorCode::WasmMemoryOutOfBounds,
                              "Module '{}' whisk_abi_layout descriptor out of linear memory bounds", mod.name);
        }

        uint32_t desc[6]{};
        std::memcpy(desc, mod.call_ctx->mem_data + desc_off, sizeof(desc));

        const uint32_t args_off   = desc[0];
        const uint32_t args_cap   = desc[1];
        const uint32_t res_off    = desc[2];
        const uint32_t res_cap    = desc[3];
        const uint32_t res_len    = desc[4];
        const uint32_t heap_off   = desc[5];

        // Overflow-free uint64_t validation of every direct guest memory slot
        if (args_cap == 0 ||
            static_cast<uint64_t>(args_off) + static_cast<uint64_t>(args_cap) > mem_size ||
            res_cap == 0 ||
            static_cast<uint64_t>(res_off) + static_cast<uint64_t>(res_cap) > mem_size ||
            static_cast<uint64_t>(res_len) + 4ULL > mem_size ||
            static_cast<uint64_t>(heap_off) + 4ULL > mem_size) {
            return MAKE_ERROR(ErrorCode::WasmMemoryOutOfBounds,
                              "Module '{}' whisk_abi_layout contains out-of-bounds buffer descriptors", mod.name);
        }

        bool has_epoch = false;
        uint32_t epoch_off = 0;
        if (static_cast<uint64_t>(desc_off) + 28ULL <= mem_size) {
            std::memcpy(&epoch_off, mod.call_ctx->mem_data + desc_off + 24, sizeof(epoch_off));
            if (epoch_off != 0) {
                if (static_cast<uint64_t>(epoch_off) + 4ULL > mem_size) {
                    return MAKE_ERROR(ErrorCode::WasmMemoryOutOfBounds,
                                      "Module '{}' whisk_abi_layout schema_epoch_offset out of bounds", mod.name);
                }
                has_epoch = true;
            }
        }

        uint64_t min_mem = 0;
        min_mem = std::max<uint64_t>(min_mem, static_cast<uint64_t>(args_off) + static_cast<uint64_t>(args_cap));
        min_mem = std::max<uint64_t>(min_mem, static_cast<uint64_t>(res_off) + static_cast<uint64_t>(res_cap));
        min_mem = std::max<uint64_t>(min_mem, static_cast<uint64_t>(res_len) + uint64_t{4});
        min_mem = std::max<uint64_t>(min_mem, static_cast<uint64_t>(heap_off) + uint64_t{4});
        if (has_epoch) {
            min_mem = std::max<uint64_t>(min_mem, static_cast<uint64_t>(epoch_off) + uint64_t{4});
        }

        mod.args_buf_offset     = args_off;
        mod.args_buf_cap        = args_cap;
        mod.result_buf_offset   = res_off;
        mod.result_buf_cap      = res_cap;
        mod.result_len_offset   = res_len;
        mod.heap_offset_addr    = heap_off;
        mod.schema_epoch_offset = epoch_off;
        mod.has_schema_epoch    = has_epoch;
        mod.min_direct_mem_size = min_mem;
        mod.has_direct_abi_ptrs = true;
    }

    // Optional typed function metadata export (`whisk_func_meta() -> i32`)
    if (auto meta_fn = get_func_checked("whisk_func_meta", kEmptySig, kOneI32);
        meta_fn && mod.call_ctx->has_memory) {
        wasmtime_val_raw_t raw[1]{};
        wasm_trap_t* mtrap = nullptr;
        wasmtime_error_t* merr = wasmtime_func_call_unchecked(sctx, &*meta_fn, raw, 1, &mtrap);
        if (merr) return std::unexpected(WasmRuntime::TranslateError(merr));
        if (mtrap) return std::unexpected(WasmRuntime::TranslateTrap(mtrap));

        mod.call_ctx->RefreshMemory(sctx);
        const uint32_t meta_off = static_cast<uint32_t>(raw[0].i32);
        if (meta_off != 0) {
            if (static_cast<uint64_t>(meta_off) >= mod.call_ctx->mem_size) {
                return MAKE_ERROR(ErrorCode::WasmMemoryOutOfBounds,
                                  "Module '{}' whisk_func_meta pointer out of bounds", mod.name);
            }
            const size_t avail = mod.call_ctx->mem_size - static_cast<size_t>(meta_off);
            auto parsed = ParseFuncMeta(std::span<const uint8_t>(mod.call_ctx->mem_data + meta_off, avail));
            if (!parsed) return std::unexpected(parsed.error());
            mod.func_metas = std::move(*parsed);
        }
    }

    mod.instantiated = true;
    return {};
}

Result<PreparedModule> ModuleRegistry::PreparePublish(std::string_view name,
                                                      std::span<const uint8_t> wasm_bytes) const {
    if (name.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Module name cannot be empty");
    }
    std::string sha = Sha256Hex(wasm_bytes);
    auto compiled_res = runtime_.CompileModule(wasm_bytes, sha);
    if (!compiled_res) return std::unexpected(compiled_res.error());

    return PreparedModule{
        .name = std::string(name),
        .sha256 = std::move(sha),
        .wasm_bytes = std::vector<uint8_t>(wasm_bytes.begin(), wasm_bytes.end()),
        .compiled = std::move(*compiled_res),
    };
}

ModuleDetails ModuleRegistry::BuildDetails(const PersistentModule& mod, bool include_wasm) {
    uint8_t hooks = 0;
    if (mod.init_fn.has_value())          hooks |= kHookInit;
    if (mod.update_fn.has_value())        hooks |= kHookUpdate;
    if (mod.on_connect_fn.has_value())    hooks |= kHookOnConnect;
    if (mod.on_disconnect_fn.has_value()) hooks |= kHookOnDisconnect;
    if (mod.tick_fn.has_value())          hooks |= kHookTick;
    if (mod.has_direct_abi_ptrs)          hooks |= kAbiDirectPtrs;

    uint64_t linear_mem = 0;
    if (mod.instantiated && mod.call_ctx && mod.call_ctx->has_memory) {
        linear_mem = mod.call_ctx->mem_size;
    }

    ModuleDetails details{
        .name = mod.name,
        .version = mod.version,
        .sha256 = mod.sha256,
        .updated_at_us = mod.updated_at_us,
        .wasm_size = mod.wasm_bytes.size(),
        .linear_memory_bytes = linear_mem,
        .tick_interval_ms = mod.tick_interval_ms,
        .hook_flags = hooks,
        .exported_funcs = mod.exported_funcs,
        .test_funcs = mod.test_funcs,
        .func_metas = mod.func_metas,
        .wasm_bytes = include_wasm ? mod.wasm_bytes : std::vector<uint8_t>{},
    };
    return details;
}

Result<ModuleDetails> ModuleRegistry::GetDetails(std::string_view name, bool include_wasm) const {
    const PersistentModule* mod = Find(name);
    if (!mod) {
        return MAKE_ERROR(ErrorCode::NotFound, "Whisk module '{}' not found", name);
    }
    return BuildDetails(*mod, include_wasm);
}

Result<ModuleDetails> ModuleRegistry::InstallPreparedWithOptions(Datastore& db,
                                                                 PreparedModule prepared,
                                                                 const ModulePutOptions& opts,
                                                                 LifecycleHookRun* hook_run) {
    if (hook_run) *hook_run = LifecycleHookRun{};
    if (prepared.name.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Module name cannot be empty");
    }
    if (!prepared.compiled.module || !prepared.compiled.instance_pre) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "PreparedModule is empty or already moved");
    }
    if (opts.create_only && opts.update_only) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "ModulePutOptions cannot set both create_only and update_only");
    }

    PersistentModule* existing = Find(prepared.name);
    if (opts.create_only && existing != nullptr) {
        return MAKE_ERROR(ErrorCode::AlreadyExists,
                          "Whisk module '{}' already exists", prepared.name);
    }
    if (opts.update_only && existing == nullptr) {
        return MAKE_ERROR(ErrorCode::NotFound,
                          "Whisk module '{}' not found", prepared.name);
    }
    if (opts.expected_version.has_value()) {
        if (existing == nullptr) {
            if (*opts.expected_version != 0) {
                return MAKE_ERROR(ErrorCode::NotFound,
                                  "Whisk module '{}' not found (expected version {})",
                                  prepared.name, *opts.expected_version);
            }
        } else if (existing->version != *opts.expected_version) {
            return MAKE_ERROR(ErrorCode::AlreadyExists,
                              "Version conflict for module '{}': expected v{}, actual v{}",
                              prepared.name, *opts.expected_version, existing->version);
        }
    }

    const bool is_update = (existing != nullptr);
    const int64_t next_version = existing ? (existing->version + 1) : 1;
    const uint64_t prev_tick_ms = existing ? existing->tick_interval_ms : 0;

    auto mod = std::make_unique<PersistentModule>();
    mod->name = std::move(prepared.name);
    mod->version = next_version;
    mod->sha256 = std::move(prepared.sha256);
    mod->wasm_bytes = std::move(prepared.wasm_bytes);
    mod->updated_at_us = NowEpochUs();
    mod->module = std::move(prepared.compiled.module);
    mod->instance_pre = std::move(prepared.compiled.instance_pre);
    if (existing) {
        mod->logs = existing->logs;
    }

    if (auto r = InstantiateInto(*mod); !r) return std::unexpected(r.error());
    if (mod->tick_fn.has_value()) {
        mod->tick_interval_ms = prev_tick_ms;
    }

    // Run lifecycle hook (__init__ on first publish, __update__ on upgrade)
    const auto& hook = is_update ? mod->update_fn : mod->init_fn;
    if (hook) {
        if (hook_run) {
            hook_run->ran = true;
            hook_run->is_update = is_update;
            hook_run->timestamp_us = NowEpochUs();
            const auto t0 = std::chrono::steady_clock::now();
            auto hook_res = CallZeroCopy(db, *mod, *hook, {});
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now() - t0)
                                     .count();
            hook_run->exec_us = static_cast<uint64_t>(elapsed > 0 ? elapsed : 0);
            hook_run->error_code = hook_res ? ErrorCode::Ok : hook_res.error().Code();
            if (!hook_res) return std::unexpected(hook_res.error());
        } else {
            auto hook_res = CallZeroCopy(db, *mod, *hook, {});
            if (!hook_res) return std::unexpected(hook_res.error());
        }
    }
    if (is_update && prev_tick_ms > 0 && !mod->tick_fn.has_value() &&
        !mod->call_ctx->pending_tick_interval_ms.has_value()) {
        mod->call_ctx->pending_tick_interval_ms = 0;
    }

    ModuleDetails details = BuildDetails(*mod, opts.return_wasm);
    const std::string key = mod->name;
    if (auto* slot = modules_.Find(std::string_view(key))) {
        *slot = std::move(mod);
    } else {
        modules_.Emplace(key, std::move(mod));
    }
    return details;
}

Result<ModuleInfo> ModuleRegistry::InstallPrepared(Datastore& db, PreparedModule prepared,
                                                   LifecycleHookRun* hook_run) {
    auto details = InstallPreparedWithOptions(db, std::move(prepared), ModulePutOptions{}, hook_run);
    if (!details) return std::unexpected(details.error());
    return ModuleInfo{
        .name = std::move(details->name),
        .version = details->version,
        .sha256 = std::move(details->sha256),
        .exported_funcs = std::move(details->exported_funcs),
        .updated_at_us = details->updated_at_us,
        .test_funcs = std::move(details->test_funcs),
        .func_metas = std::move(details->func_metas),
    };
}

Result<ModuleInfo> ModuleRegistry::Publish(Datastore& db, std::string_view name,
                                           std::span<const uint8_t> wasm_bytes) {
    auto prep = PreparePublish(name, wasm_bytes);
    if (!prep) return std::unexpected(prep.error());
    return InstallPrepared(db, std::move(*prep));
}

Result<void> ModuleRegistry::RestoreModule(std::string name, int64_t version, std::string sha256,
                                           std::vector<uint8_t> wasm_bytes, int64_t updated_at_us) {
    auto compiled_res = runtime_.CompileModule(wasm_bytes, sha256);
    if (!compiled_res) return std::unexpected(compiled_res.error());

    auto mod = std::make_unique<PersistentModule>();
    mod->name = std::move(name);
    mod->version = version;
    mod->sha256 = std::move(sha256);
    mod->wasm_bytes = std::move(wasm_bytes);
    mod->updated_at_us = updated_at_us;
    mod->module = std::move(compiled_res->module);
    mod->instance_pre = std::move(compiled_res->instance_pre);

    if (auto r = InstantiateInto(*mod); !r) return r;

    std::string key = mod->name;
    if (auto* slot = modules_.Find(std::string_view(key))) {
        *slot = std::move(mod);
    } else {
        modules_.Emplace(std::move(key), std::move(mod));
    }
    return {};
}

Result<std::span<const uint8_t>> ModuleRegistry::CallZeroCopy(Datastore& db,
                                                              PersistentModule& mod,
                                                              const wasmtime_func_t& func,
                                                              std::span<const uint8_t> args,
                                                              SessionId session_id) {
    if (args.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        return MAKE_ERROR(ErrorCode::PayloadTooLarge, "WASM argument payload too large");
    }
    if (!mod.instantiated) {
        if (auto r = InstantiateInto(mod); !r) return std::unexpected(r.error());
    }

    wasmtime_context_t* sctx = wasmtime_store_context(mod.store.get());
    runtime_.PrepareCall(sctx);

    mod.call_ctx->db = &db;
    mod.call_ctx->session_id = session_id;
    mod.call_ctx->pending_tick_interval_ms.reset();
    mod.call_ctx->last_error.reset();
    mod.call_ctx->RefreshMemory(sctx);

    struct CallScopeGuard {
        WhiskCallContext* ctx;
        ~CallScopeGuard() noexcept {
            if (ctx) {
                ctx->CloseAllIterators();
                ctx->db = nullptr;
                ctx->session_id = 0;
            }
        }
    } scope_guard{mod.call_ctx.get()};

    int32_t args_ptr = 0;
    const int32_t args_len = static_cast<int32_t>(args.size());

    if (mod.has_direct_abi_ptrs &&
        mod.call_ctx->mem_size >= mod.min_direct_mem_size &&
        args.size() <= mod.args_buf_cap) [[likely]] {
        // Ultra-fast path: ZERO host->guest setup trampolines, 1 bounds branch!
        uint8_t* mem = mod.call_ctx->mem_data;
        const uint32_t zero_u32 = 0;
        const uint32_t heap_reset = 8;
        std::memcpy(mem + mod.result_len_offset, &zero_u32, 4);
        std::memcpy(mem + mod.heap_offset_addr, &heap_reset, 4);
        if (mod.has_schema_epoch) {
            const uint32_t epoch = db.SchemaEpoch();
            std::memcpy(mem + mod.schema_epoch_offset, &epoch, 4);
        }
        if (!args.empty()) {
            std::memcpy(mem + mod.args_buf_offset, args.data(), args.size());
        }
        args_ptr = static_cast<int32_t>(mod.args_buf_offset);
    } else {
        // Fallback path for large args or non-direct-ABI modules
        if (mod.has_direct_abi_ptrs && mod.call_ctx->mem_size >= mod.min_direct_mem_size) {
            uint8_t* mem = mod.call_ctx->mem_data;
            const uint32_t zero_u32 = 0;
            std::memcpy(mem + mod.result_len_offset, &zero_u32, 4);
            if (mod.has_schema_epoch) {
                const uint32_t epoch = db.SchemaEpoch();
                std::memcpy(mem + mod.schema_epoch_offset, &epoch, 4);
            }
        }
        if (mod.reset_heap_fn) {
            wasm_trap_t* rtrap = nullptr;
            if (auto* rerr = wasmtime_func_call_unchecked(sctx, &*mod.reset_heap_fn, nullptr, 0, &rtrap)) {
                mod.instantiated = false;
                return std::unexpected(WasmRuntime::TranslateError(rerr));
            }
            if (rtrap) {
                mod.instantiated = false;
                return std::unexpected(WasmRuntime::TranslateTrap(rtrap));
            }
        }
        if (!args.empty()) {
            if (!mod.alloc_fn) {
                return MAKE_ERROR(ErrorCode::WasmError, "Module '{}' missing whisk_alloc export", mod.name);
            }
            wasmtime_val_raw_t aval[1]{};
            aval[0].i32 = args_len;
            wasm_trap_t* atrap = nullptr;
            if (auto* aerr = wasmtime_func_call_unchecked(sctx, &*mod.alloc_fn, aval, 1, &atrap)) {
                mod.instantiated = false;
                return std::unexpected(WasmRuntime::TranslateError(aerr));
            }
            if (atrap) {
                mod.instantiated = false;
                return std::unexpected(WasmRuntime::TranslateTrap(atrap));
            }
            args_ptr = aval[0].i32;
            mod.call_ctx->RefreshMemory(sctx);
            if (args_ptr <= 0 || static_cast<uint64_t>(args_ptr) + args.size() > mod.call_ctx->mem_size) {
                return MAKE_ERROR(ErrorCode::WasmMemoryOutOfBounds, "whisk_alloc returned invalid pointer");
            }
            std::memcpy(mod.call_ctx->mem_data + args_ptr, args.data(), args.size());
        }
    }

    // SINGLE unchecked trampoline into the guest function!
    wasmtime_val_raw_t call_vals[2]{};
    call_vals[0].i32 = args_ptr;
    call_vals[1].i32 = args_len;
    wasm_trap_t* trap = nullptr;
    wasmtime_error_t* err = wasmtime_func_call_unchecked(sctx, &func, call_vals, 2, &trap);

    if (err) {
        mod.call_ctx->pending_tick_interval_ms.reset();
        mod.instantiated = false;
        return std::unexpected(WasmRuntime::TranslateError(err));
    }
    if (trap) {
        // Poisoned instance after trap -> mark for clean re-instantiation on next call
        mod.call_ctx->pending_tick_interval_ms.reset();
        mod.instantiated = false;
        return std::unexpected(WasmRuntime::TranslateTrap(trap));
    }

    const int32_t rc = call_vals[0].i32;
    if (rc != 0) {
        mod.call_ctx->pending_tick_interval_ms.reset();
        if (mod.call_ctx->last_error) {
            return std::unexpected(*mod.call_ctx->last_error);
        }
        return MAKE_ERROR(ErrorCode::WasmError, "Whisk function returned error code {}", rc);
    }

    // Read result directly from guest memory (ZERO return trampolines!)
    mod.call_ctx->RefreshMemory(sctx);
    if (mod.has_direct_abi_ptrs && mod.call_ctx->mem_size >= mod.min_direct_mem_size) [[likely]] {
        uint32_t rlen = 0;
        std::memcpy(&rlen, mod.call_ctx->mem_data + mod.result_len_offset, 4);
        if (rlen == 0) return std::span<const uint8_t>{};
        if (rlen > mod.result_buf_cap ||
            static_cast<uint64_t>(mod.result_buf_offset) + static_cast<uint64_t>(rlen) > mod.call_ctx->mem_size) {
            return MAKE_ERROR(ErrorCode::WasmMemoryOutOfBounds, "Result buffer out of bounds");
        }
        return std::span<const uint8_t>(mod.call_ctx->mem_data + mod.result_buf_offset, rlen);
    }

    if (mod.result_ptr_fn && mod.result_len_fn) {
        wasmtime_val_raw_t rv[1]{};
        wasm_trap_t* t1 = nullptr;
        if (auto* e1 = wasmtime_func_call_unchecked(sctx, &*mod.result_len_fn, rv, 1, &t1)) {
            mod.instantiated = false;
            return std::unexpected(WasmRuntime::TranslateError(e1));
        }
        if (t1) {
            mod.instantiated = false;
            return std::unexpected(WasmRuntime::TranslateTrap(t1));
        }
        const int32_t rlen = rv[0].i32;
        if (rlen <= 0) return std::span<const uint8_t>{};

        wasm_trap_t* t2 = nullptr;
        if (auto* e2 = wasmtime_func_call_unchecked(sctx, &*mod.result_ptr_fn, rv, 1, &t2)) {
            mod.instantiated = false;
            return std::unexpected(WasmRuntime::TranslateError(e2));
        }
        if (t2) {
            mod.instantiated = false;
            return std::unexpected(WasmRuntime::TranslateTrap(t2));
        }
        const int32_t rptr = rv[0].i32;
        mod.call_ctx->RefreshMemory(sctx);
        if (rptr < 0 || static_cast<uint64_t>(rptr) + static_cast<uint64_t>(rlen) > mod.call_ctx->mem_size) {
            return MAKE_ERROR(ErrorCode::WasmMemoryOutOfBounds, "Result out of bounds");
        }
        return std::span<const uint8_t>(mod.call_ctx->mem_data + rptr, static_cast<size_t>(rlen));
    }

    return std::span<const uint8_t>{};
}

Result<void> ModuleRegistry::Call(Datastore& db,
                                  std::string_view module_name,
                                  std::string_view func_name,
                                  std::span<const uint8_t> args,
                                  std::vector<uint8_t>& out_result,
                                  SessionId session_id) {
    PersistentModule* mod = Find(module_name);
    if (!mod) {
        return MAKE_ERROR(ErrorCode::NotFound, "Whisk module '{}' not found", module_name);
    }
    if (!mod->instantiated) {
        if (auto r = InstantiateInto(*mod); !r) return std::unexpected(r.error());
    }
    const wasmtime_func_t* func = mod->func_handles.Find(func_name);
    if (!func) {
        return MAKE_ERROR(ErrorCode::NotFound, "Function '{}' not found in module '{}'", func_name, module_name);
    }
    auto res = CallZeroCopy(db, *mod, *func, args, session_id);
    if (!res) return std::unexpected(res.error());
    out_result.assign(res->begin(), res->end());
    return {};
}

Result<void> ModuleRegistry::CallOnConnect(Datastore& db,
                                           std::string_view module_name,
                                           SessionId session_id) {
    PersistentModule* mod = Find(module_name);
    if (!mod) return {};
    if (!mod->instantiated) {
        if (auto r = InstantiateInto(*mod); !r) return std::unexpected(r.error());
    }
    if (!mod->on_connect_fn) return {};
    std::array<uint8_t, 8> arg_buf{};
    std::memcpy(arg_buf.data(), &session_id, sizeof(session_id));
    auto res = CallZeroCopy(db, *mod, *mod->on_connect_fn, arg_buf, session_id);
    if (!res) return std::unexpected(res.error());
    return {};
}

Result<void> ModuleRegistry::CallOnDisconnect(Datastore& db,
                                              std::string_view module_name,
                                              SessionId session_id) {
    PersistentModule* mod = Find(module_name);
    if (!mod) return {};
    if (!mod->instantiated) {
        if (auto r = InstantiateInto(*mod); !r) return std::unexpected(r.error());
    }
    if (!mod->on_disconnect_fn) return {};
    std::array<uint8_t, 8> arg_buf{};
    std::memcpy(arg_buf.data(), &session_id, sizeof(session_id));
    auto res = CallZeroCopy(db, *mod, *mod->on_disconnect_fn, arg_buf, session_id);
    if (!res) return std::unexpected(res.error());
    return {};
}

Result<void> ModuleRegistry::CallTick(Datastore& db,
                                      std::string_view module_name,
                                      uint64_t dt_ms) {
    PersistentModule* mod = Find(module_name);
    if (!mod) {
        return MAKE_ERROR(ErrorCode::NotFound, "Whisk module '{}' not found", module_name);
    }
    if (!mod->instantiated) {
        if (auto r = InstantiateInto(*mod); !r) return std::unexpected(r.error());
    }
    if (!mod->tick_fn) {
        return MAKE_ERROR(ErrorCode::NotFound, "Module '{}' does not export __tick__", module_name);
    }
    std::array<uint8_t, 8> arg_buf{};
    std::memcpy(arg_buf.data(), &dt_ms, sizeof(dt_ms));
    auto res = CallZeroCopy(db, *mod, *mod->tick_fn, arg_buf, 0);
    if (!res) return std::unexpected(res.error());
    return {};
}

std::vector<std::string> ModuleRegistry::ModulesWithOnConnect() const {
    std::vector<std::string> out;
    modules_.ForEach([&](const std::string&, const std::unique_ptr<PersistentModule>& m) {
        if (m && m->on_connect_fn.has_value()) out.push_back(m->name);
    });
    return out;
}

std::vector<std::string> ModuleRegistry::ModulesWithOnDisconnect() const {
    std::vector<std::string> out;
    modules_.ForEach([&](const std::string&, const std::unique_ptr<PersistentModule>& m) {
        if (m && m->on_disconnect_fn.has_value()) out.push_back(m->name);
    });
    return out;
}

std::vector<std::pair<std::string, uint64_t>> ModuleRegistry::ListTickSchedules() const {
    std::vector<std::pair<std::string, uint64_t>> out;
    modules_.ForEach([&](const std::string&, const std::unique_ptr<PersistentModule>& m) {
        if (m && m->tick_interval_ms > 0 && m->tick_fn.has_value()) {
            out.emplace_back(m->name, m->tick_interval_ms);
        }
    });
    return out;
}

std::optional<uint64_t> ModuleRegistry::CommitPendingTickSchedule(std::string_view module_name) {
    PersistentModule* mod = Find(module_name);
    if (!mod || !mod->call_ctx || !mod->call_ctx->pending_tick_interval_ms.has_value()) {
        return std::nullopt;
    }
    const uint64_t next = *mod->call_ctx->pending_tick_interval_ms;
    mod->call_ctx->pending_tick_interval_ms.reset();
    mod->tick_interval_ms = (next > 0 && mod->tick_fn.has_value()) ? next : 0;
    return mod->tick_interval_ms;
}

void ModuleRegistry::DiscardPendingTickSchedule(std::string_view module_name) noexcept {
    PersistentModule* mod = Find(module_name);
    if (mod && mod->call_ctx) {
        mod->call_ctx->pending_tick_interval_ms.reset();
    }
}

Result<std::vector<ModuleLogEntry>> ModuleRegistry::GetLogs(std::string_view module_name,
                                                            uint32_t limit) const {
    const PersistentModule* mod = Find(module_name);
    if (!mod) {
        return MAKE_ERROR(ErrorCode::NotFound, "Whisk module '{}' not found", module_name);
    }
    return mod->logs.Recent(limit);
}

ModuleRegistry::WasmMemoryStats ModuleRegistry::MemoryStats() const noexcept {
    WasmMemoryStats stats;
    modules_.ForEach([&](const std::string&, const std::unique_ptr<PersistentModule>& m) {
        if (!m) return;
        stats.code_bytes += m->wasm_bytes.size();
        if (m->instantiated && m->call_ctx && m->call_ctx->has_memory) {
            stats.linear_memory_bytes += m->call_ctx->mem_size;
        }
    });
    return stats;
}

Result<void> ModuleRegistry::CallTest(Datastore& db,
                                      std::string_view module_name,
                                      std::string_view test_func_name,
                                      std::vector<uint8_t>& out_result) {
    PersistentModule* mod = Find(module_name);
    if (!mod) {
        return MAKE_ERROR(ErrorCode::NotFound, "Whisk module '{}' not found", module_name);
    }
    if (!mod->instantiated) {
        if (auto r = InstantiateInto(*mod); !r) return std::unexpected(r.error());
    }
    const wasmtime_func_t* func = mod->test_func_handles.Find(test_func_name);
    if (!func) {
        return MAKE_ERROR(ErrorCode::NotFound, "Test function '{}' not found in module '{}'", test_func_name, module_name);
    }
    auto res = CallZeroCopy(db, *mod, *func, {});
    if (!res) return std::unexpected(res.error());
    out_result.assign(res->begin(), res->end());
    return {};
}

std::vector<std::string> ModuleRegistry::ListTestFuncs(std::string_view module_name) const {
    const PersistentModule* mod = Find(module_name);
    if (!mod) return {};
    return mod->test_funcs;
}

PersistentModule* ModuleRegistry::Find(std::string_view name) noexcept {
    auto* p = modules_.Find(name);
    return p ? p->get() : nullptr;
}

const PersistentModule* ModuleRegistry::Find(std::string_view name) const noexcept {
    const auto* p = modules_.Find(name);
    return p ? p->get() : nullptr;
}

bool ModuleRegistry::Remove(std::string_view name) {
    return modules_.Erase(name);
}

std::vector<ModuleInfo> ModuleRegistry::List() const {
    std::vector<ModuleInfo> out;
    out.reserve(modules_.Size());
    modules_.ForEach([&](const std::string&, const std::unique_ptr<PersistentModule>& m) {
        if (!m) return;
        out.push_back(ModuleInfo{
            .name = m->name,
            .version = m->version,
            .sha256 = m->sha256,
            .exported_funcs = m->exported_funcs,
            .updated_at_us = m->updated_at_us,
            .test_funcs = m->test_funcs,
            .func_metas = m->func_metas,
        });
    });
    return out;
}

} // namespace database
