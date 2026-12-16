#ifndef WHISKDB_WASM_HOST_ABI_HPP
#define WHISKDB_WASM_HOST_ABI_HPP

#include "common/types.hpp"
#include "errors.hpp"
#include "store/datastore.hpp"

#include <wasmtime.h>

#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace database {

inline constexpr int32_t kIterEofBit  = 0x40000000;
inline constexpr int32_t kIterLenMask = 0x3FFFFFFF;

inline constexpr size_t kMaxOpenIterators              = 64;
inline constexpr size_t kMaxIterMaterializedBytes      = 16ULL * 1024ULL * 1024ULL; // 16 MiB per iterator
inline constexpr size_t kMaxTotalIterMaterializedBytes = 64ULL * 1024ULL * 1024ULL; // 64 MiB across all open iterators
inline constexpr size_t kMaxGuestErrorMsgBytes         = 4096;
inline constexpr size_t kDefaultModuleLogCapacity      = 1000;

struct ModuleLogEntry {
    int64_t timestamp_ms{0};
    uint8_t level{2}; // 0=TRACE, 1=DEBUG, 2=INFO, 3=WARN, 4=ERROR
    std::string message;
};

class ModuleLogBuffer {
public:
    explicit ModuleLogBuffer(size_t capacity = kDefaultModuleLogCapacity) noexcept
        : capacity_(capacity > 0 ? capacity : 1) {}

    void Push(int64_t timestamp_ms, uint8_t level, std::string_view message) {
        if (entries_.size() >= capacity_) {
            entries_.pop_front();
        }
        entries_.push_back(ModuleLogEntry{timestamp_ms, level, std::string(message)});
    }

    std::vector<ModuleLogEntry> Recent(size_t limit = 0) const {
        const size_t total = entries_.size();
        const size_t count = (limit == 0 || limit >= total) ? total : limit;
        std::vector<ModuleLogEntry> out;
        out.reserve(count);
        const size_t start = total - count;
        for (size_t i = start; i < total; ++i) {
            out.push_back(entries_[i]);
        }
        return out;
    }

    size_t Size() const noexcept { return entries_.size(); }
    void Clear() noexcept { entries_.clear(); }

private:
    size_t capacity_{kDefaultModuleLogCapacity};
    std::deque<ModuleLogEntry> entries_;
};

/**
 * @brief Host-side row iterator delivering complete WBIN rows in bounded chunks.
 *
 * Supports two modes:
 *  - LazyTableScan: zero-allocation page/bitset streaming directly into guest RAM.
 *  - Materialized: bounded WBIN buffer with per-row end offsets (never splits varlen rows).
 */
struct RowIterState {
    enum class Kind : uint8_t {
        Materialized = 0,
        LazyTableScan = 1,
    };

    bool active{false};
    Kind kind{Kind::Materialized};

    // Materialized mode state
    std::vector<uint8_t> data;      // contiguous packed WBIN rows
    std::vector<uint32_t> row_ends; // cumulative end byte offset for each row
    size_t read_pos{0};
    size_t row_idx{0};

    // LazyTableScan mode state (zero host-RAM streaming over committed pages)
    TableId tid{kInvalidTableId};
    size_t page_idx{0};
    size_t word_idx{0};
    uint64_t remaining_bits{0};
    bool word_loaded{false};

    void Reset() noexcept {
        active = false;
        kind = Kind::Materialized;
        data.clear();
        row_ends.clear();
        // Release oversized buffers to prevent permanent host RSS pinning after large scans
        if (data.capacity() > 256ULL * 1024ULL) {
            std::vector<uint8_t>().swap(data);
            std::vector<uint32_t>().swap(row_ends);
        }
        read_pos = 0;
        row_idx = 0;
        tid = kInvalidTableId;
        page_idx = 0;
        word_idx = 0;
        remaining_bits = 0;
        word_loaded = false;
    }
};

/**
 * @brief Per-instance call context stored in wasmtime_store_t data.
 *
 * Caches raw linear memory pointer/size directly to avoid per-host-call
 * `wasmtime_caller_export_get("memory")` string lookups.
 */
struct WhiskCallContext {
    Datastore* db{nullptr};
    std::string module_name;
    SessionId session_id{0};
    ModuleLogBuffer* logs{nullptr};
    bool has_tick_fn{false};
    std::optional<uint64_t> pending_tick_interval_ms;
    wasmtime_memory_t memory{};
    bool has_memory{false};
    uint8_t* mem_data{nullptr};
    size_t mem_size{0};
    std::optional<Error> last_error;

    // Pooled row iterators (capped at kMaxOpenIterators to prevent host RAM DoS)
    std::vector<RowIterState> iterators;

    void RefreshMemory(wasmtime_context_t* store_ctx) noexcept {
        if (has_memory) {
            mem_data = wasmtime_memory_data(store_ctx, &memory);
            mem_size = wasmtime_memory_data_size(store_ctx, &memory);
        }
    }

    int32_t AllocIterator() {
        for (size_t i = 0; i < iterators.size(); ++i) {
            if (!iterators[i].active) {
                iterators[i].Reset();
                iterators[i].active = true;
                return static_cast<int32_t>(i + 1); // 1-based handle (0 = invalid)
            }
        }
        if (iterators.size() >= kMaxOpenIterators) {
            return -1;
        }
        iterators.emplace_back();
        iterators.back().active = true;
        return static_cast<int32_t>(iterators.size());
    }

    size_t TotalIterMaterializedBytes() const noexcept {
        size_t total = 0;
        for (const auto& it : iterators) {
            if (it.active && it.kind == RowIterState::Kind::Materialized) {
                total += it.data.size();
            }
        }
        return total;
    }

    RowIterState* GetIterator(int32_t handle) noexcept {
        if (handle <= 0 || static_cast<size_t>(handle) > iterators.size()) return nullptr;
        auto& it = iterators[static_cast<size_t>(handle - 1)];
        return it.active ? &it : nullptr;
    }

    void CloseAllIterators() noexcept {
        for (auto& it : iterators) {
            it.Reset();
        }
    }
};

/// Registers all zero-SQL direct `"whisk"` host imports using `wasmtime_linker_define_func_unchecked`.
Result<void> RegisterHostAbi(wasmtime_linker_t* linker);

} // namespace database

namespace Database = database;

#endif // WHISKDB_WASM_HOST_ABI_HPP
