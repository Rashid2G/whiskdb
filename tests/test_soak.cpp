#include "engine.hpp"
#include "store/wbin.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

using namespace database;

namespace {

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kRunningUnderSanitizer = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr bool kRunningUnderSanitizer = true;
#else
constexpr bool kRunningUnderSanitizer = false;
#endif
#else
constexpr bool kRunningUnderSanitizer = false;
#endif

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::string& prefix) {
        static uint64_t counter = 0;
        const auto name = prefix + "_" + std::to_string(static_cast<uint64_t>(::getpid())) +
                          "_" + std::to_string(++counter);
        path_ = std::filesystem::temp_directory_path() / name;
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    const std::filesystem::path& Path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

uint64_t ParsePositiveU64(std::string_view s, uint64_t fallback) {
    if (s.empty()) return fallback;
    try {
        size_t pos = 0;
        const std::string copy(s);
        const uint64_t v = std::stoull(copy, &pos);
        if (pos == copy.size() && v > 0) return v;
    } catch (...) {
    }
    return fallback;
}

uint64_t ParseSoakSeconds(int argc, char** argv) {
    uint64_t seconds = 2;
    if (const char* env = std::getenv("WHISKDB_SOAK_SECONDS"); env != nullptr) {
        seconds = ParsePositiveU64(env, seconds);
    }
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        constexpr std::string_view kPrefix = "--seconds=";
        if (arg.starts_with(kPrefix)) {
            seconds = ParsePositiveU64(arg.substr(kPrefix.size()), seconds);
        } else if (arg == "--seconds" && i + 1 < argc) {
            seconds = ParsePositiveU64(argv[++i], seconds);
        }
    }
    return seconds;
}

size_t CountOpenFds() {
    std::error_code ec;
    const std::filesystem::path fd_dir("/proc/self/fd");
    if (!std::filesystem::exists(fd_dir, ec)) return 0;
    size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(fd_dir, ec)) {
        (void)entry;
        ++count;
    }
    return count;
}

uint64_t ReadVmRssKb() {
    std::ifstream ifs("/proc/self/status");
    if (!ifs.is_open()) return 0;
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.starts_with("VmRSS:")) {
            std::istringstream iss(line.substr(6));
            uint64_t kb = 0;
            if (iss >> kb) return kb;
            break;
        }
    }
    return 0;
}

/// Builds a minimal valid WebAssembly 1.0 module exporting `noop(i32, i32) -> i32` returning 0,
/// plus a tiny custom section carrying `variant_tag` so each variant has a distinct SHA-256.
std::vector<uint8_t> MakeMinimalWasmVariant(uint8_t variant_tag) {
    return {
        // Magic + version 1
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
        // Type section (id=1, size=7): 1 func type (i32, i32) -> i32
        0x01, 0x07, 0x01, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f,
        // Function section (id=3, size=2): 1 function of type 0
        0x03, 0x02, 0x01, 0x00,
        // Export section (id=7, size=8): export "noop" -> func 0
        0x07, 0x08, 0x01, 0x04, 'n', 'o', 'o', 'p', 0x00, 0x00,
        // Code section (id=10, size=6): 1 body, 0 locals, i32.const 0, end
        0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x00, 0x0b,
        // Custom section (id=0, size=5): name="tag" (3B), payload=1B variant_tag
        0x00, 0x05, 0x03, 't', 'a', 'g', variant_tag,
    };
}

std::vector<uint8_t> EncodeSoakRow(uint64_t id, uint64_t counter, std::string_view payload) {
    std::vector<uint8_t> buf;
    buf.reserve(20 + payload.size());
    WbinWriter w(buf);
    w.WriteU64(id);
    w.WriteU64(counter);
    w.WriteString(payload);
    return buf;
}

} // namespace

int main(int argc, char** argv) {
    const uint64_t soak_seconds = ParseSoakSeconds(argc, argv);

    ScopedTempDir data_dir("whiskdb_soak_data");
    ScopedTempDir cache_dir("whiskdb_soak_cwasm");

    // Pre-encoded valid WASM variants (runs unconditionally even without clang++)
    const std::vector<std::vector<uint8_t>> wasm_variants = {
        MakeMinimalWasmVariant(0),
        MakeMinimalWasmVariant(1),
        MakeMinimalWasmVariant(2),
        MakeMinimalWasmVariant(3),
    };

    TableId tid = kInvalidTableId;
    IndexId pk_idx = kInvalidIndexId;

    {
        EngineOptions opts;
        opts.data_dir = data_dir.Path();
        opts.durability = DurabilityMode::Relaxed;
        opts.checkpoint_wal_records = 0; // Explicit periodic checkpoints below
        opts.wasm_config.cache_dir = cache_dir.Path().string();
        opts.wasm_config.max_exec_ms = 2000;

        auto eng_res = Engine::Open(opts);
        assert(eng_res.has_value());
        auto& eng = **eng_res;

        auto tid_res = eng.CreateTable("soak_kv", {
            ColumnDef{"id", ColumnType::U64, false, true, false},
            ColumnDef{"counter", ColumnType::U64, false, false, false},
            ColumnDef{"payload", ColumnType::String, false, false, false},
        });
        assert(tid_res.has_value());
        tid = *tid_res;
        pk_idx = *eng.Store().GetTable(tid)->Schema().primary_key_index;

        constexpr uint64_t kKeySpace = 256;
        const std::string big_blob(1400, 'B'); // > 992B to exercise BlobStore spill & GC

        auto run_one_iteration = [&](uint64_t iter,
                                     uint64_t& writes_done,
                                     uint64_t& checkpoints_done,
                                     uint64_t& sub_churns_done,
                                     uint64_t& wasm_reloads_done,
                                     uint64_t& pushes_delivered) {
            // 1. Subscriber subscribe/unsubscribe churn
            const SessionId s1 = 1000 + (iter * 2);
            const SessionId s2 = s1 + 1;
            PushSink sink = [&](SharedPayload body) {
                assert(body != nullptr && !body->empty());
                ++pushes_delivered;
            };
            eng.Subscriptions().Subscribe(s1, tid, sink);
            eng.Subscriptions().Subscribe(s2, tid, sink);

            // 2. Sustained writes: update + delete + re-insert across bounded key space
            const uint64_t k_upd = iter % kKeySpace;
            const uint64_t k_del = (iter + 128) % kKeySpace;

            const std::string val_upd = ((iter % 16) == 0)
                                            ? big_blob
                                            : ("soak_val_" + std::to_string(iter));
            auto upd_res = eng.UpdateByUniqueIndex(tid, pk_idx, EncodeSoakRow(k_upd, iter, val_upd));
            assert(upd_res.has_value());
            if (!*upd_res) {
                assert(eng.InsertRow(tid, EncodeSoakRow(k_upd, iter, val_upd)).has_value());
            }
            ++writes_done;

            if ((iter % 4) == 0) {
                auto del_res = eng.DeleteByIndexPoint(tid, pk_idx, KeyView::FromU64(k_del));
                assert(del_res.has_value());
                assert(eng.InsertRow(tid, EncodeSoakRow(k_del, iter, "reinserted_" + std::to_string(iter))).has_value());
                writes_done += 2;
            }

            // Unsubscribe via both per-table Unsubscribe and disconnect UnsubscribeSession
            assert(eng.Subscriptions().Unsubscribe(s1, tid));
            eng.Subscriptions().UnsubscribeSession(s2);
            assert(eng.Subscriptions().TotalSubscriptions() == 0);
            ++sub_churns_done;

            // 3. Periodic WASM module reload + invocation
            if ((iter % 50) == 0) {
                const auto& wasm = wasm_variants[(iter / 50) % wasm_variants.size()];
                auto pub = eng.PublishModule("soak_mod", wasm);
                assert(pub.has_value());
                auto call = eng.CallWhisk("soak_mod", "noop", {});
                assert(call.has_value());
                ++wasm_reloads_done;
            }

            // 4. Periodic checkpoint (snapshot + WAL rotation/compaction + orphan sweep)
            if ((iter % 100) == 0) {
                auto cp = eng.Checkpoint();
                assert(cp.has_value());
                ++checkpoints_done;
            }
        };

        // Seed initial bounded working set
        for (uint64_t k = 0; k < kKeySpace; ++k) {
            assert(eng.InsertRow(tid, EncodeSoakRow(k, 0, "seed_" + std::to_string(k))).has_value());
        }

        // Warmup: initialize Wasmtime JIT, .cwasm cache, WAL, snapshot, and subscription paths
        uint64_t warmup_writes = 0;
        uint64_t warmup_cps = 0;
        uint64_t warmup_subs = 0;
        uint64_t warmup_wasm = 0;
        uint64_t warmup_pushes = 0;
        for (uint64_t i = 0; i < 4; ++i) {
            assert(eng.PublishModule("soak_mod", wasm_variants[i]).has_value());
            assert(eng.CallWhisk("soak_mod", "noop", {}).has_value());
        }
        for (uint64_t i = 0; i < 101; ++i) {
            run_one_iteration(i, warmup_writes, warmup_cps, warmup_subs, warmup_wasm, warmup_pushes);
        }

        // Sample post-warmup resource baseline
        const size_t baseline_fds = CountOpenFds();
        const uint64_t baseline_rss_kb = ReadVmRssKb();

        // Sustained soak loop
        uint64_t writes_done = 0;
        uint64_t checkpoints_done = 0;
        uint64_t sub_churns_done = 0;
        uint64_t wasm_reloads_done = 0;
        uint64_t pushes_delivered = 0;

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(soak_seconds);
        uint64_t iter = 0;
        do {
            run_one_iteration(iter, writes_done, checkpoints_done, sub_churns_done,
                              wasm_reloads_done, pushes_delivered);
            ++iter;
        } while (std::chrono::steady_clock::now() < deadline);

        // Final checkpoint to verify clean WAL compaction + snapshot GC at end
        auto final_cp = eng.Checkpoint();
        assert(final_cp.has_value());
        ++checkpoints_done;

        assert(eng.Subscriptions().TotalSubscriptions() == 0);
        assert(eng.Store().TableRowCount(tid) == kKeySpace);
        assert(writes_done > 0);
        assert(checkpoints_done >= 2);
        assert(sub_churns_done > 0);
        assert(wasm_reloads_done >= 1);
        assert(pushes_delivered > 0);

        const size_t end_fds = CountOpenFds();
        const uint64_t end_rss_kb = ReadVmRssKb();
        const int64_t fd_delta = static_cast<int64_t>(end_fds) - static_cast<int64_t>(baseline_fds);
        const uint64_t rss_growth_kb =
            (end_rss_kb > baseline_rss_kb) ? (end_rss_kb - baseline_rss_kb) : 0;

        constexpr int64_t kMaxFdGrowth = 16;
        constexpr uint64_t kMaxRssGrowthKb = kRunningUnderSanitizer ? (256ULL * 1024ULL) : (128ULL * 1024ULL);

        std::cout << "Soak completed (" << soak_seconds << "s): iters=" << iter
                  << " writes=" << writes_done
                  << " checkpoints=" << checkpoints_done
                  << " sub_churns=" << sub_churns_done
                  << " wasm_reloads=" << wasm_reloads_done
                  << " pushes=" << pushes_delivered
                  << " fds=" << baseline_fds << "->" << end_fds << " (delta=" << fd_delta << ")"
                  << " rss_kb=" << baseline_rss_kb << "->" << end_rss_kb
                  << " (growth_kb=" << rss_growth_kb << ")\n";

        assert(fd_delta <= kMaxFdGrowth);
        assert(rss_growth_kb < kMaxRssGrowthKb);
    }

    // Post-soak restart recovery verification
    {
        EngineOptions opts;
        opts.data_dir = data_dir.Path();
        opts.durability = DurabilityMode::Relaxed;
        opts.wasm_config.cache_dir = cache_dir.Path().string();

        auto eng_res = Engine::Open(opts);
        assert(eng_res.has_value());
        auto& eng = **eng_res;

        auto found_tid = eng.Store().FindTableId("soak_kv");
        assert(found_tid.has_value() && *found_tid == tid);
        assert(eng.Store().TableRowCount(tid) == 256);

        auto mods = eng.ListModules();
        assert(mods.size() == 1 && mods[0].name == "soak_mod");
        auto call = eng.CallWhisk("soak_mod", "noop", {});
        assert(call.has_value());
    }

    std::cout << "All test_soak tests passed!\n";
    return 0;
}
