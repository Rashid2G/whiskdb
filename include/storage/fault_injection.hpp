#ifndef WHISKDB_STORAGE_FAULT_INJECTION_HPP
#define WHISKDB_STORAGE_FAULT_INJECTION_HPP

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>

namespace database::posix::fault {

enum class FaultKind : uint8_t {
    None = 0,
    ShortWrite,   // Write a partial prefix (1..N-1 or configured bytes), optionally failing remainder
    WriteEio,     // Fail write() with EIO before writing
    WriteEnospc,  // Fail write() with ENOSPC before writing
    DataSyncFail, // Fail fdatasync() with EIO
    SyncDirFail,  // Fail directory fsync() with EIO
};

struct FaultRule {
    FaultKind kind{FaultKind::None};
    std::string path_substr{};   // Empty matches all paths; otherwise substring match on path.string()
    uint64_t countdown{0};       // Number of matching ops to let succeed before firing (0 = next match)
    size_t short_write_bytes{0}; // For ShortWrite: cap prefix to min(short_write_bytes, remaining-1); 0 => remaining/2
    int follow_up_errno{0};      // For ShortWrite: 0 = benign short write (WriteAll retries); EIO/ENOSPC = torn write + error
    bool one_shot{true};         // If true, disarm rule after firing once
};

struct FaultCounters {
    uint64_t short_writes{0};
    uint64_t write_eio{0};
    uint64_t write_enospc{0};
    uint64_t data_sync_fail{0};
    uint64_t sync_dir_fail{0};

    uint64_t Total() const noexcept {
        return short_writes + write_eio + write_enospc + data_sync_fail + sync_dir_fail;
    }
};

struct WriteFaultAction {
    size_t max_bytes{0};              // 0 => no cap; otherwise cap ::write() to max_bytes
    int fail_before_write_errno{0};   // Non-zero => return IoError before calling ::write()
    int fail_after_write_errno{0};    // Non-zero => return IoError immediately after partial ::write()
};

#ifdef WHISKDB_FAULT_INJECTION

class Controller {
public:
    static Controller& Instance() noexcept {
        static Controller instance;
        return instance;
    }

    static constexpr bool IsEnabled() noexcept { return true; }

    Controller(const Controller&) = delete;
    Controller& operator=(const Controller&) = delete;

    void Arm(FaultRule rule) {
        std::lock_guard<std::mutex> lk(mu_);
        rule_ = std::move(rule);
        armed_.store(rule_.kind != FaultKind::None, std::memory_order_release);
    }

    void ArmShortWrite(std::string path_substr = {},
                       size_t short_write_bytes = 0,
                       int follow_up_errno = 0,
                       uint64_t countdown = 0,
                       bool one_shot = true) {
        Arm(FaultRule{
            .kind = FaultKind::ShortWrite,
            .path_substr = std::move(path_substr),
            .countdown = countdown,
            .short_write_bytes = short_write_bytes,
            .follow_up_errno = follow_up_errno,
            .one_shot = one_shot,
        });
    }

    void ArmWriteEio(std::string path_substr = {}, uint64_t countdown = 0, bool one_shot = true) {
        Arm(FaultRule{
            .kind = FaultKind::WriteEio,
            .path_substr = std::move(path_substr),
            .countdown = countdown,
            .short_write_bytes = 0,
            .follow_up_errno = 0,
            .one_shot = one_shot,
        });
    }

    void ArmWriteEnospc(std::string path_substr = {}, uint64_t countdown = 0, bool one_shot = true) {
        Arm(FaultRule{
            .kind = FaultKind::WriteEnospc,
            .path_substr = std::move(path_substr),
            .countdown = countdown,
            .short_write_bytes = 0,
            .follow_up_errno = 0,
            .one_shot = one_shot,
        });
    }

    void ArmDataSyncFail(std::string path_substr = {}, uint64_t countdown = 0, bool one_shot = true) {
        Arm(FaultRule{
            .kind = FaultKind::DataSyncFail,
            .path_substr = std::move(path_substr),
            .countdown = countdown,
            .short_write_bytes = 0,
            .follow_up_errno = 0,
            .one_shot = one_shot,
        });
    }

    void ArmSyncDirFail(std::string path_substr = {}, uint64_t countdown = 0, bool one_shot = true) {
        Arm(FaultRule{
            .kind = FaultKind::SyncDirFail,
            .path_substr = std::move(path_substr),
            .countdown = countdown,
            .short_write_bytes = 0,
            .follow_up_errno = 0,
            .one_shot = one_shot,
        });
    }

    void Clear() noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        rule_ = FaultRule{};
        armed_.store(false, std::memory_order_release);
    }

    void ResetCounters() noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        counters_ = FaultCounters{};
    }

    void Reset() noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        rule_ = FaultRule{};
        counters_ = FaultCounters{};
        armed_.store(false, std::memory_order_release);
    }

    bool IsArmed() const noexcept { return armed_.load(std::memory_order_acquire); }

    FaultCounters Counters() const noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        return counters_;
    }

    WriteFaultAction CheckWrite(const std::filesystem::path& path, size_t remaining) {
        if (!armed_.load(std::memory_order_acquire)) {
            return {};
        }

        std::lock_guard<std::mutex> lk(mu_);
        if (rule_.kind != FaultKind::ShortWrite &&
            rule_.kind != FaultKind::WriteEio &&
            rule_.kind != FaultKind::WriteEnospc) {
            return {};
        }
        if (!MatchesPathLocked(path)) {
            return {};
        }
        if (rule_.countdown > 0) {
            --rule_.countdown;
            return {};
        }

        WriteFaultAction action{};
        switch (rule_.kind) {
            case FaultKind::WriteEio:
                action.fail_before_write_errno = EIO;
                ++counters_.write_eio;
                DisarmIfOneShotLocked();
                return action;

            case FaultKind::WriteEnospc:
                action.fail_before_write_errno = ENOSPC;
                ++counters_.write_enospc;
                DisarmIfOneShotLocked();
                return action;

            case FaultKind::ShortWrite: {
                if (remaining <= 1) {
                    if (rule_.follow_up_errno != 0) {
                        action.fail_before_write_errno = rule_.follow_up_errno;
                        RecordWriteErrnoLocked(rule_.follow_up_errno);
                        DisarmIfOneShotLocked();
                    }
                    return action;
                }
                size_t chunk = (rule_.short_write_bytes > 0) ? rule_.short_write_bytes : (remaining / 2);
                if (chunk == 0) {
                    chunk = 1;
                }
                if (chunk >= remaining) {
                    chunk = remaining - 1;
                }
                action.max_bytes = chunk;
                action.fail_after_write_errno = rule_.follow_up_errno;
                ++counters_.short_writes;
                if (rule_.follow_up_errno != 0) {
                    RecordWriteErrnoLocked(rule_.follow_up_errno);
                }
                DisarmIfOneShotLocked();
                return action;
            }

            case FaultKind::None:
            case FaultKind::DataSyncFail:
            case FaultKind::SyncDirFail:
                return {};
        }
        return {};
    }

    int CheckDataSync(const std::filesystem::path& path) {
        if (!armed_.load(std::memory_order_acquire)) {
            return 0;
        }
        std::lock_guard<std::mutex> lk(mu_);
        if (rule_.kind != FaultKind::DataSyncFail || !MatchesPathLocked(path)) {
            return 0;
        }
        if (rule_.countdown > 0) {
            --rule_.countdown;
            return 0;
        }
        ++counters_.data_sync_fail;
        DisarmIfOneShotLocked();
        return EIO;
    }

    int CheckSyncDir(const std::filesystem::path& dir) {
        if (!armed_.load(std::memory_order_acquire)) {
            return 0;
        }
        std::lock_guard<std::mutex> lk(mu_);
        if (rule_.kind != FaultKind::SyncDirFail || !MatchesPathLocked(dir)) {
            return 0;
        }
        if (rule_.countdown > 0) {
            --rule_.countdown;
            return 0;
        }
        ++counters_.sync_dir_fail;
        DisarmIfOneShotLocked();
        return EIO;
    }

private:
    Controller() = default;

    bool MatchesPathLocked(const std::filesystem::path& path) const {
        if (rule_.path_substr.empty()) {
            return true;
        }
        return path.string().find(rule_.path_substr) != std::string::npos;
    }

    void RecordWriteErrnoLocked(int err) noexcept {
        if (err == EIO) {
            ++counters_.write_eio;
        } else if (err == ENOSPC) {
            ++counters_.write_enospc;
        }
    }

    void DisarmIfOneShotLocked() noexcept {
        if (rule_.one_shot) {
            rule_.kind = FaultKind::None;
            armed_.store(false, std::memory_order_release);
        }
    }

    std::atomic<bool> armed_{false};
    mutable std::mutex mu_;
    FaultRule rule_{};
    FaultCounters counters_{};
};

class ScopedFaultReset {
public:
    explicit ScopedFaultReset(bool reset_counters = true) noexcept
        : reset_counters_(reset_counters) {
        if (reset_counters_) {
            Controller::Instance().Reset();
        } else {
            Controller::Instance().Clear();
        }
    }

    ~ScopedFaultReset() {
        if (reset_counters_) {
            Controller::Instance().Reset();
        } else {
            Controller::Instance().Clear();
        }
    }

    ScopedFaultReset(const ScopedFaultReset&) = delete;
    ScopedFaultReset& operator=(const ScopedFaultReset&) = delete;

private:
    bool reset_counters_;
};

#else // !WHISKDB_FAULT_INJECTION

class Controller {
public:
    static Controller& Instance() noexcept {
        static Controller instance;
        return instance;
    }

    static constexpr bool IsEnabled() noexcept { return false; }

    void Arm(const FaultRule&) noexcept {}
    void ArmShortWrite(const std::string& = {}, size_t = 0, int = 0, uint64_t = 0, bool = true) noexcept {}
    void ArmWriteEio(const std::string& = {}, uint64_t = 0, bool = true) noexcept {}
    void ArmWriteEnospc(const std::string& = {}, uint64_t = 0, bool = true) noexcept {}
    void ArmDataSyncFail(const std::string& = {}, uint64_t = 0, bool = true) noexcept {}
    void ArmSyncDirFail(const std::string& = {}, uint64_t = 0, bool = true) noexcept {}
    void Clear() noexcept {}
    void ResetCounters() noexcept {}
    void Reset() noexcept {}
    bool IsArmed() const noexcept { return false; }
    FaultCounters Counters() const noexcept { return {}; }
    WriteFaultAction CheckWrite(const std::filesystem::path&, size_t) const noexcept { return {}; }
    int CheckDataSync(const std::filesystem::path&) const noexcept { return 0; }
    int CheckSyncDir(const std::filesystem::path&) const noexcept { return 0; }

private:
    Controller() = default;
};

class ScopedFaultReset {
public:
    explicit ScopedFaultReset(bool = true) noexcept {}
    ~ScopedFaultReset() = default;
    ScopedFaultReset(const ScopedFaultReset&) = delete;
    ScopedFaultReset& operator=(const ScopedFaultReset&) = delete;
};

#endif // WHISKDB_FAULT_INJECTION

} // namespace database::posix::fault

#endif // WHISKDB_STORAGE_FAULT_INJECTION_HPP
