#ifndef WHISKDB_WASM_MODULE_REGISTRY_HPP
#define WHISKDB_WASM_MODULE_REGISTRY_HPP

#include "common/types.hpp"
#include "errors.hpp"
#include "store/flat_hash_map.hpp"
#include "store/types.hpp"
#include "wasm/host_abi.hpp"
#include "wasm/wasm_runtime.hpp"

#include <wasmtime.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace database {

/// Typed argument metadata exported optionally via `whisk_func_meta`.
struct FuncArgMeta {
    std::string name;
    ColumnType type{ColumnType::U64};
};

/// Typed function metadata exported optionally via `whisk_func_meta`.
struct FuncMeta {
    std::string name;
    std::vector<FuncArgMeta> args;
    std::optional<ColumnType> return_type; // empty if void / raw bytes
};

/// Pre-compiled module artifact produced off the Engine Actor thread via `PreparePublish`.
struct PreparedModule {
    std::string name;
    std::string sha256;
    std::vector<uint8_t> wasm_bytes;
    CompiledModule compiled;
};

/**
 * @brief Persistent warm Wasmtime instance with cached export handles and direct guest memory offsets.
 *
 * Lives on the single-threaded Engine Actor: reused across calls with ZERO store creation,
 * ZERO memory zero-filling, and ONLY 1 unchecked trampoline per call!
 */
struct PersistentModule {
    std::string name;
    int64_t version{1};
    std::string sha256;
    std::vector<uint8_t> wasm_bytes;
    std::vector<std::string> exported_funcs;
    std::vector<std::string> test_funcs;
    std::vector<FuncMeta> func_metas;
    int64_t updated_at_us{0};

    // Compiled + pre-linked artifacts (kept for instant re-instantiation only on trap)
    WasmtimeModulePtr module{nullptr};
    WasmtimeInstancePrePtr instance_pre{nullptr};

    // Persistent warm instance state
    std::unique_ptr<WhiskCallContext> call_ctx;
    WasmtimeStorePtr store{nullptr};
    wasmtime_instance_t instance{};
    bool instantiated{false};

    // Cached user & test function handles (strictly signature-verified (i32, i32) -> i32)
    FlatHashMap<std::string, wasmtime_func_t> func_handles;
    FlatHashMap<std::string, wasmtime_func_t> test_func_handles;
    std::optional<wasmtime_func_t> init_fn;
    std::optional<wasmtime_func_t> update_fn;
    std::optional<wasmtime_func_t> on_connect_fn;
    std::optional<wasmtime_func_t> on_disconnect_fn;
    std::optional<wasmtime_func_t> tick_fn;
    uint64_t tick_interval_ms{0};
    ModuleLogBuffer logs;

    // Optional fast-path direct guest memory layout (queried & bounds-verified ONCE at instantiation)
    // Eliminates whisk_alloc / whisk_reset_heap / whisk_result_ptr / whisk_result_len trampolines!
    bool has_direct_abi_ptrs{false};
    bool has_schema_epoch{false};
    uint32_t args_buf_offset{0};
    uint32_t args_buf_cap{0};
    uint32_t result_buf_offset{0};
    uint32_t result_buf_cap{0};
    uint32_t result_len_offset{0};
    uint32_t heap_offset_addr{0};
    uint32_t schema_epoch_offset{0};
    uint64_t min_direct_mem_size{0};

    // Legacy fallback trampolines if module doesn't export direct ptr getters
    std::optional<wasmtime_func_t> alloc_fn;
    std::optional<wasmtime_func_t> reset_heap_fn;
    std::optional<wasmtime_func_t> result_ptr_fn;
    std::optional<wasmtime_func_t> result_len_fn;
};

struct LifecycleHookRun {
    bool ran{false};
    bool is_update{false};
    int64_t timestamp_us{0};
    uint64_t exec_us{0};
    ErrorCode error_code{ErrorCode::Ok};
};

struct ModuleInfo {
    std::string name;
    int64_t version{1};
    std::string sha256;
    std::vector<std::string> exported_funcs;
    int64_t updated_at_us{0};
    std::vector<std::string> test_funcs;
    std::vector<FuncMeta> func_metas;
};

/// Bit flags describing lifecycle hooks & ABI capabilities exported by a WASM module.
enum ModuleHookFlags : uint8_t {
    kHookInit         = 0x01,
    kHookUpdate       = 0x02,
    kHookOnConnect    = 0x04,
    kHookOnDisconnect = 0x08,
    kHookTick         = 0x10,
    kAbiDirectPtrs    = 0x20,
};

/// Bit flags controlling `WhiskPut` write semantics.
enum ModulePutFlags : uint8_t {
    kPutCreateOnly   = 0x01,
    kPutUpdateOnly   = 0x02,
    kPutCheckVersion = 0x04,
    kPutReturnWasm   = 0x08,
};

/// Options for direct module writes (`Engine::PutModule` / `Opcode::WhiskPut`).
struct ModulePutOptions {
    bool create_only{false};
    bool update_only{false};
    std::optional<int64_t> expected_version{};
    bool return_wasm{false};
};

/// Full runtime & binary details of a published WASM module (`WhiskGet` / `WhiskPut` / `_whisk_modules`).
struct ModuleDetails {
    std::string name;
    int64_t version{1};
    std::string sha256;
    int64_t updated_at_us{0};
    uint64_t wasm_size{0};
    uint64_t linear_memory_bytes{0};
    uint64_t tick_interval_ms{0};
    uint8_t hook_flags{0};
    std::vector<std::string> exported_funcs;
    std::vector<std::string> test_funcs;
    std::vector<FuncMeta> func_metas;
    std::vector<uint8_t> wasm_bytes; // populated when include_wasm == true
};

/**
 * @brief Single-threaded Engine Actor registry of persistent warm WASM modules.
 */
class ModuleRegistry {
public:
    explicit ModuleRegistry(const WasmRuntime& runtime) noexcept : runtime_(runtime) {}
    ~ModuleRegistry() = default;

    ModuleRegistry(const ModuleRegistry&) = delete;
    ModuleRegistry& operator=(const ModuleRegistry&) = delete;

    /// Thread-safe off-actor compilation step (SHA-256 + Cranelift / .cwasm load).
    /// Safe to invoke on any background worker thread without touching Datastore or registry state.
    Result<PreparedModule> PreparePublish(std::string_view name, std::span<const uint8_t> wasm_bytes) const;

    /// Fast actor-thread installation of a PreparedModule: instantiates, runs __init__/__update__, and caches.
    Result<ModuleInfo> InstallPrepared(Datastore& db,
                                       PreparedModule prepared,
                                       LifecycleHookRun* hook_run = nullptr);

    /// Fast actor-thread installation with optional create/update/version precondition checks.
    Result<ModuleDetails> InstallPreparedWithOptions(Datastore& db,
                                                     PreparedModule prepared,
                                                     const ModulePutOptions& opts,
                                                     LifecycleHookRun* hook_run = nullptr);

    /// Returns full details (metadata, func_metas, hooks, runtime stats, optional .wasm bytes) of a module.
    Result<ModuleDetails> GetDetails(std::string_view name, bool include_wasm = true) const;

    /// Builds ModuleDetails directly from a PersistentModule.
    static ModuleDetails BuildDetails(const PersistentModule& mod, bool include_wasm = true);

    /// Compiles, instantiates, runs __init__ / __update__ lifecycle hooks, and caches the warm module.
    Result<ModuleInfo> Publish(Datastore& db, std::string_view name, std::span<const uint8_t> wasm_bytes);

    /// Restores a module from persisted state (without re-running __init__).
    Result<void> RestoreModule(std::string name, int64_t version, std::string sha256,
                               std::vector<uint8_t> wasm_bytes, int64_t updated_at_us);

    /// Invokes a production `func_name` on a persistent warm instance using 1 unchecked trampoline.
    /// Returns NotFound for `test_*` functions.
    Result<void> Call(Datastore& db,
                      std::string_view module_name,
                      std::string_view func_name,
                      std::span<const uint8_t> args,
                      std::vector<uint8_t>& out_result,
                      SessionId session_id = 0);

    /// Invokes a `test_*` export on a persistent warm instance (isolated from production `Call`).
    Result<void> CallTest(Datastore& db,
                          std::string_view module_name,
                          std::string_view test_func_name,
                          std::vector<uint8_t>& out_result);

    /// Lists all `test_*` exports registered for `module_name`.
    std::vector<std::string> ListTestFuncs(std::string_view module_name) const;

    /// Zero-copy fast call for direct benchmarking / internal dispatch.
    Result<std::span<const uint8_t>> CallZeroCopy(Datastore& db,
                                                  PersistentModule& mod,
                                                  const wasmtime_func_t& func,
                                                  std::span<const uint8_t> args,
                                                  SessionId session_id = 0);

    /// Connection lifecycle & scheduled tick dispatch helpers.
    Result<void> CallOnConnect(Datastore& db, std::string_view module_name, SessionId session_id);
    Result<void> CallOnDisconnect(Datastore& db, std::string_view module_name, SessionId session_id);
    Result<void> CallTick(Datastore& db, std::string_view module_name, uint64_t dt_ms);

    std::vector<std::string> ModulesWithOnConnect() const;
    std::vector<std::string> ModulesWithOnDisconnect() const;
    std::vector<std::pair<std::string, uint64_t>> ListTickSchedules() const;
    std::optional<uint64_t> CommitPendingTickSchedule(std::string_view module_name);
    void DiscardPendingTickSchedule(std::string_view module_name) noexcept;

    /// Returns recent log entries captured from `whisk_log` for `module_name`.
    Result<std::vector<ModuleLogEntry>> GetLogs(std::string_view module_name, uint32_t limit = 0) const;

    struct WasmMemoryStats {
        uint64_t linear_memory_bytes{0};
        uint64_t code_bytes{0};
    };
    WasmMemoryStats MemoryStats() const noexcept;

    PersistentModule* Find(std::string_view name) noexcept;
    const PersistentModule* Find(std::string_view name) const noexcept;
    bool Remove(std::string_view name);
    std::vector<ModuleInfo> List() const;
    size_t Size() const noexcept { return modules_.Size(); }
    void Clear() noexcept { modules_.Clear(); }

private:
    Result<void> InstantiateInto(PersistentModule& mod);

    const WasmRuntime& runtime_;
    FlatHashMap<std::string, std::unique_ptr<PersistentModule>> modules_;
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_WASM_MODULE_REGISTRY_HPP
