#include "wasm/wasm_runtime.hpp"
#include "wasm/host_abi.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unistd.h>

namespace database {

namespace {

bool IsValidHexSha(std::string_view s) noexcept {
    if (s.empty() || s.size() > 128) return false;
    for (char c : s) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

} // namespace

WasmRuntime::WasmRuntime(WasmConfig config, WasmEnginePtr engine, WasmtimeLinkerPtr linker)
    : config_(std::move(config)), engine_(std::move(engine)), linker_(std::move(linker)) {
    if (config_.max_exec_ms > 0) {
        StartEpochTicker();
    }
}

WasmRuntime::~WasmRuntime() {
    StopEpochTicker();
}

void WasmRuntime::StartEpochTicker() {
    ticker_stop_.store(false, std::memory_order_relaxed);
    epoch_thread_ = std::thread([this]() {
        while (!ticker_stop_.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (engine_) {
                wasmtime_engine_increment_epoch(engine_.get());
            }
        }
    });
}

void WasmRuntime::StopEpochTicker() {
    ticker_stop_.store(true, std::memory_order_release);
    if (epoch_thread_.joinable()) {
        epoch_thread_.join();
    }
}

Result<std::unique_ptr<WasmRuntime>> WasmRuntime::Create(WasmConfig config) {
    WasmConfigPtr wasm_cfg(wasm_config_new());
    if (!wasm_cfg) {
        return MAKE_ERROR(ErrorCode::OutOfMemory, "Failed to allocate wasm_config_t");
    }

    wasmtime_config_strategy_set(wasm_cfg.get(), WASMTIME_STRATEGY_CRANELIFT);
    wasmtime_config_cranelift_opt_level_set(wasm_cfg.get(), WASMTIME_OPT_LEVEL_SPEED);
    wasmtime_config_wasm_bulk_memory_set(wasm_cfg.get(), true);
    wasmtime_config_wasm_simd_set(wasm_cfg.get(), true);
    wasmtime_config_epoch_interruption_set(wasm_cfg.get(), config.max_exec_ms > 0);
    wasmtime_config_consume_fuel_set(wasm_cfg.get(), config.enable_fuel);

    // Note: intentionally NO PoolingAllocationConfig (eliminates per-store-drop 1.62 MiB memset!)
    const size_t max_mem_bytes = std::max<size_t>(1, config.max_memory_mb) * 1024ULL * 1024ULL;
    wasmtime_config_memory_reservation_set(wasm_cfg.get(), std::max<uint64_t>(max_mem_bytes, 64ULL * 1024ULL * 1024ULL));
    wasmtime_config_memory_guard_size_set(wasm_cfg.get(), 64ULL * 1024ULL);

    wasm_engine_t* raw_engine = wasm_engine_new_with_config(wasm_cfg.release());
    if (!raw_engine) {
        return MAKE_ERROR(ErrorCode::Internal, "Failed to create wasm_engine_t");
    }
    WasmEnginePtr engine_ptr(raw_engine);

    wasmtime_linker_t* raw_linker = wasmtime_linker_new(engine_ptr.get());
    if (!raw_linker) {
        return MAKE_ERROR(ErrorCode::Internal, "Failed to create wasmtime_linker_t");
    }
    WasmtimeLinkerPtr linker_ptr(raw_linker);

    if (auto res = RegisterHostAbi(linker_ptr.get()); !res) {
        return std::unexpected(res.error());
    }

    return std::make_unique<WasmRuntime>(std::move(config), std::move(engine_ptr), std::move(linker_ptr));
}

Result<CompiledModule> WasmRuntime::CompileModule(std::span<const uint8_t> wasm_bytes,
                                                  std::string_view sha256_hex) const {
    D_ASSERT(engine_ != nullptr);
    D_ASSERT(linker_ != nullptr);

    if (wasm_bytes.size() < 4) {
        return MAKE_ERROR(ErrorCode::WasmError, "WASM binary is too small or empty");
    }
    constexpr uint8_t kWasmMagic[4] = {0x00, 0x61, 0x73, 0x6d};
    if (std::memcmp(wasm_bytes.data(), kWasmMagic, 4) != 0) {
        return MAKE_ERROR(ErrorCode::WasmError, "Invalid WASM magic header");
    }

    wasmtime_module_t* raw_module = nullptr;

    // Fast-boot path: check precompiled .cwasm disk cache first (< 1 ms load)
    std::filesystem::path cwasm_path;
    if (!config_.cache_dir.empty() && IsValidHexSha(sha256_hex)) {
        std::error_code ec;
        std::filesystem::create_directories(config_.cache_dir, ec);
        cwasm_path = std::filesystem::path(config_.cache_dir) / (std::string(sha256_hex) + ".cwasm");
        if (std::filesystem::exists(cwasm_path, ec)) {
            wasmtime_error_t* err = wasmtime_module_deserialize_file(
                engine_.get(), cwasm_path.c_str(), &raw_module);
            if (err) {
                wasmtime_error_delete(err);
                raw_module = nullptr;
                std::filesystem::remove(cwasm_path, ec);
            }
        }
    }

    if (!raw_module) {
        wasmtime_error_t* err = wasmtime_module_new(
            engine_.get(), wasm_bytes.data(), wasm_bytes.size(), &raw_module);
        if (err) {
            return std::unexpected(TranslateError(err));
        }

        // Write precompiled .cwasm atomically for instant future boots (thread-safe unique tmp suffix)
        if (!cwasm_path.empty()) {
            wasm_byte_vec_t serialized{};
            wasmtime_error_t* ser_err = wasmtime_module_serialize(raw_module, &serialized);
            if (!ser_err && serialized.size > 0) {
                static std::atomic<uint64_t> tmp_seq{0};
                const uint64_t seq = tmp_seq.fetch_add(1, std::memory_order_relaxed);
                auto tmp_path = cwasm_path;
                tmp_path += ".tmp." + std::to_string(static_cast<long long>(::getpid())) +
                            "." + std::to_string(seq);
                bool written_ok = false;
                {
                    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
                    if (ofs) {
                        ofs.write(reinterpret_cast<const char*>(serialized.data),
                                  static_cast<std::streamsize>(serialized.size));
                        ofs.flush();
                        written_ok = ofs.good();
                    }
                }
                std::error_code ec;
                if (written_ok) {
                    std::filesystem::rename(tmp_path, cwasm_path, ec);
                    if (ec) {
                        std::filesystem::remove(tmp_path, ec);
                    }
                } else {
                    std::filesystem::remove(tmp_path, ec);
                }
                wasm_byte_vec_delete(&serialized);
            } else if (ser_err) {
                wasmtime_error_delete(ser_err);
            } else {
                wasm_byte_vec_delete(&serialized);
            }
        }
    }

    WasmtimeModulePtr module(raw_module);

    // Pre-link module once via instantiate_pre (eliminates import resolution per instantiation)
    wasmtime_instance_pre_t* raw_pre = nullptr;
    if (wasmtime_error_t* err = wasmtime_linker_instantiate_pre(linker_.get(), module.get(), &raw_pre)) {
        return std::unexpected(TranslateError(err));
    }
    WasmtimeInstancePrePtr instance_pre(raw_pre);

    wasm_exporttype_vec_t exports{};
    wasmtime_module_exports(module.get(), &exports);
    std::vector<std::string> func_names;
    func_names.reserve(exports.size);
    for (idx_t i = 0; i < exports.size; ++i) {
        const wasm_exporttype_t* exp = exports.data[i];
        const wasm_externtype_t* ext_type = wasm_exporttype_type(exp);
        if (wasm_externtype_kind(ext_type) == WASM_EXTERN_FUNC) {
            const wasm_name_t* name = wasm_exporttype_name(exp);
            if (name && name->data) {
                func_names.emplace_back(name->data, name->size);
            }
        }
    }
    wasm_exporttype_vec_delete(&exports);

    return CompiledModule{
        .module = std::move(module),
        .instance_pre = std::move(instance_pre),
        .exported_funcs = std::move(func_names),
    };
}

Result<WasmtimeStorePtr> WasmRuntime::CreateStore(void* user_data,
                                                  void (*finalizer)(void*)) const {
    D_ASSERT(engine_ != nullptr);
    wasmtime_store_t* raw_store = wasmtime_store_new(engine_.get(), user_data, finalizer);
    if (!raw_store) {
        return MAKE_ERROR(ErrorCode::OutOfMemory, "Failed to create wasmtime_store_t");
    }
    WasmtimeStorePtr store(raw_store);

    const int64_t max_mem = static_cast<int64_t>(config_.max_memory_mb) * 1024LL * 1024LL;
    wasmtime_store_limiter(store.get(), max_mem, -1, -1, -1, -1);

    PrepareCall(wasmtime_store_context(store.get()));
    return store;
}

void WasmRuntime::PrepareCall(wasmtime_context_t* ctx) const noexcept {
    if (!ctx) return;
    if (config_.max_exec_ms > 0) {
        const uint64_t ticks = std::max<uint64_t>(1, (config_.max_exec_ms + 9) / 10);
        wasmtime_context_set_epoch_deadline(ctx, ticks);
    }
    if (config_.enable_fuel) {
        if (wasmtime_error_t* err = wasmtime_context_set_fuel(ctx, config_.max_fuel)) {
            wasmtime_error_delete(err);
        }
    }
}

Error WasmRuntime::TranslateError(wasmtime_error_t* err) {
    if (!err) return Error(ErrorCode::Ok);
    wasm_name_t msg{};
    wasmtime_error_message(err, &msg);
    std::string message;
    if (msg.data && msg.size > 0) {
        size_t len = msg.size;
        if (msg.data[len - 1] == '\0') --len;
        message.assign(msg.data, len);
    }
    wasm_name_delete(&msg);
    wasmtime_error_delete(err);
    return Error(ErrorCode::WasmError, std::move(message));
}

Error WasmRuntime::TranslateTrap(wasm_trap_t* trap) {
    if (!trap) return Error(ErrorCode::Ok);
    wasmtime_trap_code_t code = 0;
    const bool has_code = wasmtime_trap_code(trap, &code);

    wasm_message_t msg{};
    wasm_trap_message(trap, &msg);
    std::string message;
    if (msg.data && msg.size > 0) {
        size_t len = msg.size;
        if (msg.data[len - 1] == '\0') --len;
        message.assign(msg.data, len);
    }
    wasm_name_delete(&msg);
    wasm_trap_delete(trap);

    ErrorCode err_code = ErrorCode::WasmTrap;
    if (has_code) {
        switch (code) {
            case WASMTIME_TRAP_CODE_OUT_OF_FUEL:
            case WASMTIME_TRAP_CODE_INTERRUPT:
                err_code = ErrorCode::Timeout;
                break;
            case WASMTIME_TRAP_CODE_MEMORY_OUT_OF_BOUNDS:
                err_code = ErrorCode::WasmMemoryOutOfBounds;
                break;
            default:
                err_code = ErrorCode::WasmTrap;
                break;
        }
    }
    return Error(err_code, std::move(message));
}

} // namespace database
