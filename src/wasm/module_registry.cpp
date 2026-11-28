#include "wasm/module_registry.hpp"

#include "common/sha256.hpp"
#include "sql/transaction_guard.hpp"
#include "wasm/host_abi.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>

namespace database {

namespace {

bool IsValidModuleName(std::string_view name) noexcept {
    if (name.empty() || name.size() > 128) {
        return false;
    }
    for (char c : name) {
        bool ok = (c >= 'A' && c <= 'Z') ||
                  (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') ||
                  (c == '_') || (c == '-');
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool IsInternalAbiFunction(std::string_view fn) noexcept {
    return fn.starts_with("whisk_") || fn.starts_with("__");
}

void PartitionExports(const std::vector<std::string>& raw_func_exports,
                      std::vector<std::string>& user_funcs,
                      std::vector<std::string>& test_funcs) {
    user_funcs.clear();
    test_funcs.clear();
    for (const auto& fn : raw_func_exports) {
        if (IsInternalAbiFunction(fn)) {
            continue;
        }
        if (fn.starts_with("test_")) {
            test_funcs.push_back(fn);
        } else {
            user_funcs.push_back(fn);
        }
    }
    std::sort(user_funcs.begin(), user_funcs.end());
    std::sort(test_funcs.begin(), test_funcs.end());
}

} // namespace

ModuleRegistry::ModuleRegistry(const WasmRuntime& runtime) noexcept
    : runtime_(runtime) {}

Result<PreCompiledModule> ModuleRegistry::CompileAndValidate(
    std::string_view name, std::span<const uint8_t> wasm_bytes) const {
    if (!IsValidModuleName(name)) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid module name '{}'", name);
    }
    if (wasm_bytes.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "WASM binary cannot be empty");
    }

    auto compile_res = runtime_.CompileModule(wasm_bytes);
    if (!compile_res) {
        return std::unexpected(compile_res.error());
    }
    auto compiled_mod = std::move(compile_res.value());

    wasm_exporttype_vec_t exports{};
    wasmtime_module_exports(compiled_mod.module.get(), &exports);

    bool has_memory = false;
    bool has_whisk_alloc = false;
    bool has_whisk_result_ptr = false;
    bool has_whisk_result_len = false;
    bool has_init_hook = false;
    bool has_update_hook = false;
    std::vector<std::string> raw_func_exports;

    for (idx_t i = 0; i < exports.size; ++i) {
        const wasm_exporttype_t* exp = exports.data[i];
        const wasm_externtype_t* ext_type = wasm_exporttype_type(exp);
        wasm_externkind_t kind = wasm_externtype_kind(ext_type);
        const wasm_name_t* exp_name = wasm_exporttype_name(exp);
        if (!exp_name || !exp_name->data) {
            continue;
        }
        std::string_view sym_name(exp_name->data, exp_name->size);

        if (kind == WASM_EXTERN_MEMORY && sym_name == "memory") {
            has_memory = true;
        } else if (kind == WASM_EXTERN_FUNC) {
            raw_func_exports.emplace_back(sym_name);
            if (sym_name == "whisk_alloc") {
                has_whisk_alloc = true;
            } else if (sym_name == "whisk_result_ptr") {
                has_whisk_result_ptr = true;
            } else if (sym_name == "whisk_result_len") {
                has_whisk_result_len = true;
            } else if (sym_name == "__init__") {
                has_init_hook = true;
            } else if (sym_name == "__update__") {
                has_update_hook = true;
            }
        }
    }
    wasm_exporttype_vec_delete(&exports);

    if (!has_memory) {
        return MAKE_ERROR(ErrorCode::WasmError, "Missing required Guest ABI export: 'memory'");
    }
    if (!has_whisk_alloc) {
        return MAKE_ERROR(ErrorCode::WasmError, "Missing required Guest ABI export: 'whisk_alloc'");
    }
    if (!has_whisk_result_ptr) {
        return MAKE_ERROR(ErrorCode::WasmError, "Missing required Guest ABI export: 'whisk_result_ptr'");
    }
    if (!has_whisk_result_len) {
        return MAKE_ERROR(ErrorCode::WasmError, "Missing required Guest ABI export: 'whisk_result_len'");
    }

    std::vector<std::string> user_funcs;
    std::vector<std::string> test_funcs;
    PartitionExports(raw_func_exports, user_funcs, test_funcs);

    wasmtime_module_t* raw_mod = compiled_mod.module.release();
    SharedWasmModule shared_mod(raw_mod, [](wasmtime_module_t* m) {
        if (m) {
            wasmtime_module_delete(m);
        }
    });

    return PreCompiledModule{
        .name = std::string(name),
        .sha256 = Sha256Hex(wasm_bytes),
        .wasm_bytes = std::vector<uint8_t>(wasm_bytes.begin(), wasm_bytes.end()),
        .exported_funcs = std::move(user_funcs),
        .test_funcs = std::move(test_funcs),
        .has_init_hook = has_init_hook,
        .has_update_hook = has_update_hook,
        .compiled = std::move(shared_mod)
    };
}

Result<PreparedPublish> ModuleRegistry::PreparePublishCompiled(
    SqlEngine& sql, PreCompiledModule precompiled) {
    int64_t updated_at = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    auto existing_res = SystemCatalog::GetModule(sql, precompiled.name);
    if (!existing_res) {
        return std::unexpected(existing_res.error());
    }

    int64_t version = 1;
    std::string_view hook_name = "__init__";
    bool hook_exists = precompiled.has_init_hook;
    if (existing_res.value().has_value()) {
        version = existing_res.value()->version + 1;
        hook_name = "__update__";
        hook_exists = precompiled.has_update_hook;
    }

    WhiskCallContext ctx{&sql, precompiled.name, {}, std::nullopt};

    if (hook_exists) {
        auto store_res = runtime_.CreateStore(&ctx);
        if (!store_res) {
            return std::unexpected(store_res.error());
        }
        StoreHandle store = std::move(store_res.value());

        wasmtime_instance_t instance{};
        wasm_trap_t* trap = nullptr;
        wasmtime_error_t* err = wasmtime_linker_instantiate(
            runtime_.Linker(), store.Context(), precompiled.compiled.get(), &instance, &trap);
        if (err) {
            return std::unexpected(WasmRuntime::TranslateError(err));
        }
        if (trap) {
            return std::unexpected(WasmRuntime::TranslateTrap(trap));
        }

        wasmtime_extern_t hook_ext{};
        bool found = wasmtime_instance_export_get(
            store.Context(), &instance, hook_name.data(), hook_name.size(), &hook_ext);
        if (!found || hook_ext.kind != WASMTIME_EXTERN_FUNC) {
            return MAKE_ERROR(ErrorCode::WasmError, "Exported hook '{}' is not a function", hook_name);
        }

        wasmtime_val_t res_vals[1];
        err = wasmtime_func_call(store.Context(), &hook_ext.of.func, nullptr, 0, res_vals, 1, &trap);
        if (err) {
            return std::unexpected(WasmRuntime::TranslateError(err));
        }
        if (trap) {
            return std::unexpected(WasmRuntime::TranslateTrap(trap));
        }

        int32_t rc = 0;
        if (res_vals[0].kind == WASMTIME_I32) {
            rc = res_vals[0].of.i32;
        }
        if (rc != 0) {
            std::string err_msg;
            wasmtime_extern_t mem_ext{};
            wasmtime_extern_t ptr_ext{};
            wasmtime_extern_t len_ext{};

            bool has_mem = wasmtime_instance_export_get(store.Context(), &instance, "memory", 6, &mem_ext);
            bool has_ptr = wasmtime_instance_export_get(store.Context(), &instance, "whisk_result_ptr", 16, &ptr_ext);
            bool has_len = wasmtime_instance_export_get(store.Context(), &instance, "whisk_result_len", 16, &len_ext);

            if (has_mem && mem_ext.kind == WASMTIME_EXTERN_MEMORY &&
                has_ptr && ptr_ext.kind == WASMTIME_EXTERN_FUNC &&
                has_len && len_ext.kind == WASMTIME_EXTERN_FUNC) {
                wasmtime_val_t val_ptr[1];
                wasmtime_val_t val_len[1];
                wasm_trap_t* sub_trap = nullptr;
                wasmtime_error_t* sub_err = wasmtime_func_call(store.Context(), &ptr_ext.of.func, nullptr, 0, val_ptr, 1, &sub_trap);
                if (!sub_err && !sub_trap && val_ptr[0].kind == WASMTIME_I32) {
                    sub_err = wasmtime_func_call(store.Context(), &len_ext.of.func, nullptr, 0, val_len, 1, &sub_trap);
                    if (!sub_err && !sub_trap && val_len[0].kind == WASMTIME_I32) {
                        int32_t ptr = val_ptr[0].of.i32;
                        int32_t len = val_len[0].of.i32;
                        size_t mem_sz = wasmtime_memory_data_size(store.Context(), &mem_ext.of.memory);
                        uint8_t* mem_bytes = wasmtime_memory_data(store.Context(), &mem_ext.of.memory);
                        if (ptr >= 0 && len > 0 && static_cast<uint64_t>(ptr) + static_cast<uint64_t>(len) <= mem_sz) {
                            err_msg.assign(reinterpret_cast<const char*>(mem_bytes + ptr), static_cast<size_t>(len));
                        }
                    }
                }
                if (sub_err) {
                    wasmtime_error_delete(sub_err);
                }
                if (sub_trap) {
                    wasm_trap_delete(sub_trap);
                }
            }

            return MAKE_ERROR(ErrorCode::WasmError, "Lifecycle hook '{}' failed (rc={}): {}", hook_name, rc, err_msg);
        }

        auto mig_res = SystemCatalog::RecordMigration(sql, precompiled.name, version, hook_name, &ctx.mutating_statements);
        if (!mig_res) {
            return std::unexpected(mig_res.error());
        }
    }

    ModuleMetadata meta{
        .name = precompiled.name,
        .version = version,
        .sha256 = precompiled.sha256,
        .wasm_bytes = std::move(precompiled.wasm_bytes),
        .exported_funcs = precompiled.exported_funcs,
        .updated_at = updated_at
    };

    auto upsert_res = SystemCatalog::UpsertModule(sql, meta, &ctx.mutating_statements);
    if (!upsert_res) {
        return std::unexpected(upsert_res.error());
    }

    CachedModule cached{
        .name = std::move(precompiled.name),
        .version = version,
        .sha256 = std::move(precompiled.sha256),
        .exported_funcs = std::move(precompiled.exported_funcs),
        .test_funcs = std::move(precompiled.test_funcs),
        .updated_at = updated_at,
        .compiled = std::move(precompiled.compiled)
    };

    return PreparedPublish{
        .module = std::move(cached),
        .mutating_statements = std::move(ctx.mutating_statements)
    };
}

Result<PreparedPublish> ModuleRegistry::PreparePublish(
    SqlEngine& sql, std::string_view name, std::span<const uint8_t> wasm_bytes) {
    auto pre_res = CompileAndValidate(name, wasm_bytes);
    if (!pre_res) {
        return std::unexpected(pre_res.error());
    }
    return PreparePublishCompiled(sql, std::move(*pre_res));
}

void ModuleRegistry::CommitCachedModule(CachedModule module) {
    std::lock_guard<std::mutex> lock(mutex_);
    modules_[module.name] = std::move(module);
}

Result<PreparedPublish> ModuleRegistry::Publish(
    SqlEngine& sql, std::string_view name, std::span<const uint8_t> wasm_bytes) {
    auto tg_res = TransactionGuard::Begin(sql);
    if (!tg_res) {
        return std::unexpected(tg_res.error());
    }
    TransactionGuard guard = std::move(tg_res.value());

    auto prep_res = PreparePublish(sql, name, wasm_bytes);
    if (!prep_res) {
        // Rollback is triggered automatically by guard destructor
        return std::unexpected(prep_res.error());
    }

    auto commit_res = guard.Commit();
    if (!commit_res) {
        return std::unexpected(commit_res.error());
    }

    CommitCachedModule(prep_res.value().module);
    return prep_res;
}

Result<idx_t> ModuleRegistry::LoadFromCatalog(SqlEngine& sql) {
    auto list_res = SystemCatalog::ListModules(sql);
    if (!list_res) {
        return std::unexpected(list_res.error());
    }

    idx_t count = 0;
    std::unordered_map<std::string, CachedModule> loaded;
    loaded.reserve(list_res.value().size());

    for (const auto& meta : list_res.value()) {
        auto compile_res = runtime_.CompileModule(meta.wasm_bytes);
        if (!compile_res) {
            return std::unexpected(compile_res.error());
        }

        std::vector<std::string> user_funcs;
        std::vector<std::string> test_funcs;
        PartitionExports(compile_res.value().exported_funcs, user_funcs, test_funcs);

        wasmtime_module_t* raw = compile_res.value().module.release();
        SharedWasmModule shared(raw, [](wasmtime_module_t* m) {
            if (m) {
                wasmtime_module_delete(m);
            }
        });

        CachedModule mod{
            .name = meta.name,
            .version = meta.version,
            .sha256 = meta.sha256,
            .exported_funcs = std::move(user_funcs),
            .test_funcs = std::move(test_funcs),
            .updated_at = meta.updated_at,
            .compiled = std::move(shared)
        };
        loaded[meta.name] = std::move(mod);
        ++count;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [name, mod] : loaded) {
            modules_[name] = std::move(mod);
        }
    }

    return count;
}

std::optional<CachedModule> ModuleRegistry::Get(std::string_view name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = modules_.find(std::string(name));
    if (it == modules_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<CachedModule> ModuleRegistry::List() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<CachedModule> result;
    result.reserve(modules_.size());
    for (const auto& [_, mod] : modules_) {
        result.push_back(mod);
    }
    std::sort(result.begin(), result.end(), [](const CachedModule& a, const CachedModule& b) {
        return a.name < b.name;
    });
    return result;
}

bool ModuleRegistry::Remove(std::string_view name) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = modules_.find(std::string(name));
    if (it != modules_.end()) {
        modules_.erase(it);
        return true;
    }
    return false;
}

idx_t ModuleRegistry::Size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return modules_.size();
}

} // namespace database
