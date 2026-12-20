#ifndef WHISKDB_WASM_RUN_LOG_SERVICE_HPP
#define WHISKDB_WASM_RUN_LOG_SERVICE_HPP

#include "common/types.hpp"
#include "errors.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

namespace database {

enum class RunOutcome : uint8_t {
    Success    = 0,
    Failed     = 1,
    Terminated = 2,
};

enum class RunTriggerKind : uint8_t {
    Call         = 0,
    Init         = 1,
    Update       = 2,
    OnConnect    = 3,
    OnDisconnect = 4,
    Tick         = 5,
    Test         = 6,
};

constexpr std::string_view ToString(RunOutcome outcome) noexcept {
    switch (outcome) {
        case RunOutcome::Success:    return "Success";
        case RunOutcome::Failed:     return "Failed";
        case RunOutcome::Terminated: return "Terminated";
    }
    return "Unknown";
}

constexpr std::string_view ToString(RunTriggerKind trigger) noexcept {
    switch (trigger) {
        case RunTriggerKind::Call:         return "call";
        case RunTriggerKind::Init:         return "init";
        case RunTriggerKind::Update:       return "update";
        case RunTriggerKind::OnConnect:    return "on_connect";
        case RunTriggerKind::OnDisconnect: return "on_disconnect";
        case RunTriggerKind::Tick:         return "tick";
        case RunTriggerKind::Test:         return "test";
    }
    return "unknown";
}

constexpr RunOutcome ClassifyRunOutcome(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok:
            return RunOutcome::Success;
        case ErrorCode::WasmTrap:
        case ErrorCode::Timeout:
        case ErrorCode::WasmFuelExhausted:
        case ErrorCode::WasmMemoryOutOfBounds:
            return RunOutcome::Terminated;
        default:
            return RunOutcome::Failed;
    }
}

/// Fixed-size, trivially-copyable record pushed into the lock-free SPSC ring buffer on the Engine Actor hot path.
struct RunLogRecord {
    static constexpr size_t kMaxNameLen = 64;

    int64_t timestamp_us{0};
    uint64_t exec_us{0};
    SessionId session_id{0};
    lsn_t committed_lsn{0};
    ErrorCode error_code{ErrorCode::Ok};
    RunOutcome outcome{RunOutcome::Success};
    RunTriggerKind trigger{RunTriggerKind::Call};
    uint8_t module_name_len{0};
    uint8_t func_name_len{0};
    char module_name[kMaxNameLen]{};
    char func_name[kMaxNameLen]{};
};
static_assert(std::is_trivially_copyable_v<RunLogRecord>,
              "RunLogRecord must be trivially copyable for lock-free SPSC transport");

/// Queryable run log entry returned by `Engine::GetRunLogs`.
struct RunLogEntry {
    int64_t timestamp_us{0};
    std::string module_name;
    std::string func_name;
    RunTriggerKind trigger{RunTriggerKind::Call};
    uint64_t exec_us{0};
    RunOutcome outcome{RunOutcome::Success};
    ErrorCode error_code{ErrorCode::Ok};
    SessionId session_id{0};
    lsn_t committed_lsn{0};
};

struct RunLogStats {
    bool enabled{false};
    uint64_t total_recorded{0};
    uint64_t dropped_count{0};
    uint64_t buffered_count{0};
    uint64_t ring_capacity{0};
};

struct RunLogServiceOptions {
    uint32_t ring_capacity{4096};
    std::string file_path{};
};

/**
 * @brief Opt-in, zero-allocation, lock-free SPSC module/function run logging service.
 *
 * Producer (single Engine Actor thread):
 *   - `TryPush` / `Record` writes a fixed-size `RunLogRecord` into a pre-allocated power-of-2 SPSC ring.
 *   - Never blocks, never locks, never allocates, never formats strings, never performs disk I/O.
 *   - Increments `dropped_count_` if the SPSC ring is full.
 *
 * Consumer (dedicated background thread):
 *   - Drains SPSC records into a consumer-owned recent-runs ring buffer for `Recent()` queries.
 *   - Optionally writes JSONL lines to a buffered file sink when `file_path` is configured.
 */
class RunLogService {
public:
    static Result<std::unique_ptr<RunLogService>> Create(RunLogServiceOptions opts = {});

    ~RunLogService();

    RunLogService(const RunLogService&) = delete;
    RunLogService& operator=(const RunLogService&) = delete;

    /// Non-blocking, lock-free SPSC push. Safe only from the single Engine Actor producer thread.
    bool TryPush(const RunLogRecord& rec) noexcept;

    /// Convenience hot-path helper: populates a stack `RunLogRecord` and calls `TryPush`.
    bool Record(int64_t timestamp_us,
                std::string_view module_name,
                std::string_view func_name,
                RunTriggerKind trigger,
                uint64_t exec_us,
                ErrorCode error_code,
                SessionId session_id = 0,
                lsn_t committed_lsn = 0) noexcept;

    /// Cold-path: wakes consumer and waits until all records pushed so far have been drained.
    void Flush();

    /// Cold-path: flushes pending records and returns up to `limit` most recent entries (0 = all).
    /// If `module_name` is non-empty, filters to that module. Returned in chronological order.
    std::vector<RunLogEntry> Recent(std::string_view module_name = {}, uint32_t limit = 0);

    RunLogStats Stats() const noexcept;
    uint64_t DroppedCount() const noexcept { return dropped_count_.load(std::memory_order_relaxed); }

    /// Stops the background consumer thread, draining any remaining records and closing the file sink.
    void Stop();

private:
    RunLogService(uint32_t history_capacity, uint32_t spsc_capacity, std::FILE* file_sink);

    void ConsumerLoop();
    uint64_t DrainBatch();
    void WriteJsonLine(const RunLogEntry& entry);

    const uint32_t history_capacity_;
    const uint32_t spsc_capacity_;
    const uint64_t spsc_mask_;

    std::vector<RunLogRecord> spsc_ring_;

    // Producer-owned cache line
    alignas(64) std::atomic<uint64_t> write_idx_{0};
    uint64_t cached_read_idx_{0};

    // Consumer-owned cache line
    alignas(64) std::atomic<uint64_t> read_idx_{0};
    std::atomic<uint64_t> drained_idx_{0};

    // Atomic counters for lock-free Stats()
    alignas(64) std::atomic<uint64_t> dropped_count_{0};
    std::atomic<uint64_t> total_recorded_{0};
    std::atomic<uint64_t> buffered_count_{0};

    // Consumer-owned recent history ring buffer (guarded by history_mu_ for cold queries only)
    mutable std::mutex history_mu_;
    std::vector<RunLogEntry> history_ring_;
    size_t history_head_{0};
    size_t history_size_{0};

    // Optional buffered file sink (owned exclusively by consumer thread)
    std::FILE* file_sink_{nullptr};
    std::string line_buf_;

    // Cold-path wake / flush / stop synchronization (never touched by TryPush)
    std::mutex wake_mu_;
    std::condition_variable wake_cv_;
    std::condition_variable flush_cv_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> stopped_{false};
    std::thread consumer_thread_;
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_WASM_RUN_LOG_SERVICE_HPP
