#ifndef WHISKDB_WASM_RUNTIME_HPP
#define WHISKDB_WASM_RUNTIME_HPP

#include "common/types.hpp"
#include "errors.hpp"

#include <wasmtime.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace database {

// Zero-leak RAII custom deleters for Wasmtime C API handles
struct WasmConfigDeleter {
    void operator()(wasm_config_t* ptr) const noexcept { if (ptr) wasm_config_delete(ptr); }
};
using WasmConfigPtr = std::unique_ptr<wasm_config_t, WasmConfigDeleter>;

struct WasmEngineDeleter {
    void operator()(wasm_engine_t* ptr) const noexcept { if (ptr) wasm_engine_delete(ptr); }
};
using WasmEnginePtr = std::unique_ptr<wasm_engine_t, WasmEngineDeleter>;

struct WasmtimeStoreDeleter {
    void operator()(wasmtime_store_t* ptr) const noexcept { if (ptr) wasmtime_store_delete(ptr); }
};
using WasmtimeStorePtr = std::unique_ptr<wasmtime_store_t, WasmtimeStoreDeleter>;

struct WasmtimeLinkerDeleter {
    void operator()(wasmtime_linker_t* ptr) const noexcept { if (ptr) wasmtime_linker_delete(ptr); }
};
using WasmtimeLinkerPtr = std::unique_ptr<wasmtime_linker_t, WasmtimeLinkerDeleter>;

struct WasmtimeModuleDeleter {
    void operator()(wasmtime_module_t* ptr) const noexcept { if (ptr) wasmtime_module_delete(ptr); }
};
using WasmtimeModulePtr = std::unique_ptr<wasmtime_module_t, WasmtimeModuleDeleter>;

struct WasmtimeInstancePreDeleter {
    void operator()(wasmtime_instance_pre_t* ptr) const noexcept { if (ptr) wasmtime_instance_pre_delete(ptr); }
};
using WasmtimeInstancePrePtr = std::unique_ptr<wasmtime_instance_pre_t, WasmtimeInstancePreDeleter>;

/**
 * @brief Configuration for WhiskDB v2 WasmRuntime.
 *
 * Uses epoch interruption by default (10 ms ticker, ~1% overhead) instead of
 * per-instruction fuel metering (~15-30% overhead) to stay within the 5% WASM budget.
 */
struct WasmConfig {
    idx_t max_memory_mb = 64;
    idx_t max_exec_ms = 5000;      // epoch deadline per invocation (ms)
    bool  enable_fuel = false;     // opt-in deterministic instruction metering
    idx_t max_fuel = 100'000'000;
    std::string cache_dir;         // optional directory for precompiled .cwasm artifacts
};

struct CompiledModule {
    WasmtimeModulePtr module{nullptr};
    WasmtimeInstancePrePtr instance_pre{nullptr};
    std::vector<std::string> exported_funcs;
};

/**
 * @brief Sandboxed WebAssembly runtime backed by Wasmtime Cranelift (OptLevel::Speed + SIMD + bulk-memory).
 *
 * No pooling allocator (avoids per-drop 1.62 MiB memset); instances are kept warm and persistent
 * on the Engine Actor thread and replaced only on trap.
 */
class WasmRuntime {
public:
    WasmRuntime(WasmConfig config, WasmEnginePtr engine, WasmtimeLinkerPtr linker);
    ~WasmRuntime();

    WasmRuntime(const WasmRuntime&) = delete;
    WasmRuntime& operator=(const WasmRuntime&) = delete;

    static Result<std::unique_ptr<WasmRuntime>> Create(WasmConfig config = {});

    /// Compiles WASM bytes (or loads cached .cwasm if `sha256_hex` hits cache_dir) and pre-links via instantiate_pre.
    /// Completely thread-safe and safe to invoke off the Engine Actor thread.
    Result<CompiledModule> CompileModule(std::span<const uint8_t> wasm_bytes,
                                         std::string_view sha256_hex = {}) const;

    /// Creates a store configured with memory limits and epoch deadline.
    Result<WasmtimeStorePtr> CreateStore(void* user_data = nullptr,
                                         void (*finalizer)(void*) = nullptr) const;

    /// Refreshes epoch deadline (and fuel if enabled) before each call on a persistent store.
    void PrepareCall(wasmtime_context_t* ctx) const noexcept;

    static Error TranslateError(wasmtime_error_t* err);
    static Error TranslateTrap(wasm_trap_t* trap);

    wasm_engine_t* Engine() const noexcept { return engine_.get(); }
    wasmtime_linker_t* Linker() const noexcept { return linker_.get(); }
    const WasmConfig& Config() const noexcept { return config_; }

private:
    void StartEpochTicker();
    void StopEpochTicker();

    WasmConfig config_;
    WasmEnginePtr engine_{nullptr};
    WasmtimeLinkerPtr linker_{nullptr};

    std::atomic<bool> ticker_stop_{false};
    std::thread epoch_thread_;
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_WASM_RUNTIME_HPP
