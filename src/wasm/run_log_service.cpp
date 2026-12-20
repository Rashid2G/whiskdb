#include "wasm/run_log_service.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>

namespace database {

namespace {

uint32_t NextPowerOfTwo(uint32_t v) noexcept {
    if (v <= 2) return 2;
    if (v > (1u << 24)) return (1u << 24);
    --v;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1;
}

void AppendJsonEscaped(std::string& out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += std::format("\\u{:04x}", static_cast<unsigned>(c));
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

} // namespace

Result<std::unique_ptr<RunLogService>> RunLogService::Create(RunLogServiceOptions opts) {
    const uint32_t effective_cap = (opts.ring_capacity == 0) ? 4096u : opts.ring_capacity;
    const uint32_t history_cap = std::min<uint32_t>(effective_cap, 1u << 24);
    const uint32_t spsc_cap = NextPowerOfTwo(history_cap);

    std::FILE* fp = nullptr;
    if (!opts.file_path.empty()) {
        std::filesystem::path p(opts.file_path);
        if (p.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(p.parent_path(), ec);
            if (ec) {
                return MAKE_ERROR(ErrorCode::IoError,
                                  "Failed to create directory for run_log_file '{}': {}",
                                  opts.file_path, ec.message());
            }
        }
        fp = std::fopen(opts.file_path.c_str(), "ab");
        if (!fp) {
            return MAKE_ERROR(ErrorCode::IoError,
                              "Failed to open run_log_file '{}'", opts.file_path);
        }
        // 64 KiB full buffering for batched background writes
        (void)std::setvbuf(fp, nullptr, _IOFBF, 64 * 1024);
    }

    return std::unique_ptr<RunLogService>(new RunLogService(history_cap, spsc_cap, fp));
}

RunLogService::RunLogService(uint32_t history_capacity, uint32_t spsc_capacity, std::FILE* file_sink)
    : history_capacity_(history_capacity),
      spsc_capacity_(spsc_capacity),
      spsc_mask_(static_cast<uint64_t>(spsc_capacity) - 1ULL),
      spsc_ring_(spsc_capacity),
      history_ring_(history_capacity),
      file_sink_(file_sink) {
    line_buf_.reserve(512);
    consumer_thread_ = std::thread([this]() { ConsumerLoop(); });
}

RunLogService::~RunLogService() {
    Stop();
}

bool RunLogService::TryPush(const RunLogRecord& rec) noexcept {
    const uint64_t w = write_idx_.load(std::memory_order_relaxed);
    if (w - cached_read_idx_ >= spsc_capacity_) [[unlikely]] {
        cached_read_idx_ = read_idx_.load(std::memory_order_acquire);
        if (w - cached_read_idx_ >= spsc_capacity_) [[unlikely]] {
            dropped_count_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    spsc_ring_[w & spsc_mask_] = rec;
    write_idx_.store(w + 1, std::memory_order_release);
    return true;
}

bool RunLogService::Record(int64_t timestamp_us,
                           std::string_view module_name,
                           std::string_view func_name,
                           RunTriggerKind trigger,
                           uint64_t exec_us,
                           ErrorCode error_code,
                           SessionId session_id,
                           lsn_t committed_lsn) noexcept {
    RunLogRecord rec{};
    rec.timestamp_us = timestamp_us;
    rec.exec_us = exec_us;
    rec.session_id = session_id;
    rec.committed_lsn = committed_lsn;
    rec.error_code = error_code;
    rec.outcome = ClassifyRunOutcome(error_code);
    rec.trigger = trigger;

    const size_t mlen = std::min(module_name.size(), RunLogRecord::kMaxNameLen);
    rec.module_name_len = static_cast<uint8_t>(mlen);
    if (mlen > 0) {
        std::memcpy(rec.module_name, module_name.data(), mlen);
    }

    const size_t flen = std::min(func_name.size(), RunLogRecord::kMaxNameLen);
    rec.func_name_len = static_cast<uint8_t>(flen);
    if (flen > 0) {
        std::memcpy(rec.func_name, func_name.data(), flen);
    }

    return TryPush(rec);
}

void RunLogService::WriteJsonLine(const RunLogEntry& entry) {
    if (!file_sink_) return;
    line_buf_.clear();
    line_buf_ += "{\"timestamp_us\":";
    line_buf_ += std::to_string(entry.timestamp_us);
    line_buf_ += ",\"module\":";
    AppendJsonEscaped(line_buf_, entry.module_name);
    line_buf_ += ",\"func\":";
    AppendJsonEscaped(line_buf_, entry.func_name);
    line_buf_ += ",\"trigger\":";
    AppendJsonEscaped(line_buf_, ToString(entry.trigger));
    line_buf_ += ",\"exec_us\":";
    line_buf_ += std::to_string(entry.exec_us);
    line_buf_ += ",\"outcome\":";
    AppendJsonEscaped(line_buf_, ToString(entry.outcome));
    line_buf_ += ",\"error_code\":";
    AppendJsonEscaped(line_buf_, ToString(entry.error_code));
    line_buf_ += ",\"session_id\":";
    line_buf_ += std::to_string(entry.session_id);
    line_buf_ += ",\"committed_lsn\":";
    line_buf_ += std::to_string(entry.committed_lsn);
    line_buf_ += "}\n";

    (void)std::fwrite(line_buf_.data(), 1, line_buf_.size(), file_sink_);
}

uint64_t RunLogService::DrainBatch() {
    uint64_t r = read_idx_.load(std::memory_order_relaxed);
    const uint64_t w = write_idx_.load(std::memory_order_acquire);
    if (r == w) return 0;

    uint64_t drained = 0;
    // Drain in bounded chunks so we don't hold history_mu_ too long during massive bursts
    constexpr uint64_t kMaxChunk = 1024;
    while (r < w) {
        const uint64_t chunk_start = r;
        const uint64_t chunk_end = std::min(w, r + kMaxChunk);
        {
            std::lock_guard<std::mutex> lk(history_mu_);
            while (r < chunk_end) {
                const RunLogRecord& rec = spsc_ring_[r & spsc_mask_];
                RunLogEntry entry{
                    .timestamp_us = rec.timestamp_us,
                    .module_name = std::string(rec.module_name, rec.module_name_len),
                    .func_name = std::string(rec.func_name, rec.func_name_len),
                    .trigger = rec.trigger,
                    .exec_us = rec.exec_us,
                    .outcome = rec.outcome,
                    .error_code = rec.error_code,
                    .session_id = rec.session_id,
                    .committed_lsn = rec.committed_lsn,
                };

                if (file_sink_) {
                    WriteJsonLine(entry);
                }

                history_ring_[history_head_] = std::move(entry);
                history_head_ = (history_head_ + 1) % history_capacity_;
                if (history_size_ < history_capacity_) {
                    ++history_size_;
                }
                ++r;
                ++drained;
            }
            buffered_count_.store(history_size_, std::memory_order_relaxed);
        }
        read_idx_.store(r, std::memory_order_release);
        total_recorded_.fetch_add(chunk_end - chunk_start, std::memory_order_relaxed);
    }

    if (file_sink_) {
        (void)std::fflush(file_sink_);
    }

    drained_idx_.store(r, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(wake_mu_);
        flush_cv_.notify_all();
    }
    return drained;
}

void RunLogService::ConsumerLoop() {
    while (true) {
        const uint64_t drained = DrainBatch();
        if (stop_requested_.load(std::memory_order_acquire)) {
            // Final drain pass before exiting
            (void)DrainBatch();
            break;
        }
        if (drained == 0) {
            std::unique_lock<std::mutex> lk(wake_mu_);
            wake_cv_.wait_for(lk, std::chrono::milliseconds(2), [this]() {
                return stop_requested_.load(std::memory_order_acquire) ||
                       read_idx_.load(std::memory_order_relaxed) != write_idx_.load(std::memory_order_acquire);
            });
        }
    }

    if (file_sink_) {
        (void)std::fflush(file_sink_);
        (void)std::fclose(file_sink_);
        file_sink_ = nullptr;
    }

    stopped_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(wake_mu_);
        flush_cv_.notify_all();
    }
}

void RunLogService::Flush() {
    if (stopped_.load(std::memory_order_acquire)) return;
    const uint64_t target = write_idx_.load(std::memory_order_acquire);
    if (drained_idx_.load(std::memory_order_acquire) >= target) return;

    std::unique_lock<std::mutex> lk(wake_mu_);
    wake_cv_.notify_one();
    flush_cv_.wait(lk, [this, target]() {
        return stopped_.load(std::memory_order_acquire) ||
               drained_idx_.load(std::memory_order_acquire) >= target;
    });
}

std::vector<RunLogEntry> RunLogService::Recent(std::string_view module_name, uint32_t limit) {
    Flush();

    std::lock_guard<std::mutex> lk(history_mu_);
    std::vector<RunLogEntry> out;
    if (history_size_ == 0) return out;

    const size_t oldest = (history_size_ < history_capacity_) ? 0 : history_head_;
    if (module_name.empty()) {
        const size_t take = (limit == 0 || limit >= history_size_) ? history_size_ : static_cast<size_t>(limit);
        const size_t start_offset = history_size_ - take;
        out.reserve(take);
        for (size_t i = start_offset; i < history_size_; ++i) {
            out.push_back(history_ring_[(oldest + i) % history_capacity_]);
        }
        return out;
    }

    // Filter by module_name, keeping up to `limit` most recent matches in chronological order
    out.reserve(limit == 0 ? history_size_ : std::min<size_t>(limit, history_size_));
    for (size_t i = 0; i < history_size_; ++i) {
        const auto& e = history_ring_[(oldest + i) % history_capacity_];
        if (e.module_name == module_name) {
            out.push_back(e);
        }
    }
    if (limit > 0 && out.size() > limit) {
        out.erase(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(out.size() - limit));
    }
    return out;
}

RunLogStats RunLogService::Stats() const noexcept {
    return RunLogStats{
        .enabled = true,
        .total_recorded = total_recorded_.load(std::memory_order_relaxed),
        .dropped_count = dropped_count_.load(std::memory_order_relaxed),
        .buffered_count = buffered_count_.load(std::memory_order_relaxed),
        .ring_capacity = history_capacity_,
    };
}

void RunLogService::Stop() {
    bool expected = false;
    if (!stop_requested_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        if (consumer_thread_.joinable()) {
            consumer_thread_.join();
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lk(wake_mu_);
        wake_cv_.notify_all();
    }
    if (consumer_thread_.joinable()) {
        consumer_thread_.join();
    }
}

} // namespace database
