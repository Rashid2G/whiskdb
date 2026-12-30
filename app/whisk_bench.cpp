// whisk_bench: WhiskDB v2 Thesis-Grade Benchmark Suite
// Honest, apples-to-apples performance evaluation across 6 sections:
//   1. Raw In-Memory Datastore (SpacetimeDB generic.rs parity, CommitTx(true) with full TxDiff)
//   2. Direct-ABI WASM vs. Native C++ Gate (CallZeroCopy + full Engine::CallWhisk)
//   3. Isolated SQL Frontend vs. Direct Binary API
//   4. 3 Durability Modes (ephemeral / relaxed / strict) Over Live TCP
//   5. End-to-End Live TCP Co-Location (4-RTT vs 1-RTT) & 10-Subscriber Real-Time Fan-Out
//   6. Boot Time & Memory Footprint (/proc/self/status VmRSS)
#include "engine.hpp"
#include "client/whisk_client.hpp"
#include "network/server.hpp"
#ifndef WHISKDB_DISABLE_SQL
#include "sql/sql_frontend.hpp"
#endif
#include "store/datastore.hpp"
#include "store/wbin.hpp"
#include "wasm/module_registry.hpp"
#include "wasm/wasm_runtime.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <numeric>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace database;
using Clock = std::chrono::steady_clock;

namespace {

// -----------------------------------------------------------------------------
// CLI Options & Portable Helpers
// -----------------------------------------------------------------------------
struct BenchOptions {
    bool quick{false};
    bool markdown{false};
    bool json_enabled{false};
    std::string json_path{}; // empty => stdout when json_enabled
    std::string mode_filter{"all"}; // all | ephemeral | relaxed | strict
    int ops_override{0};
    int threads_override{0};
};

void PrintHelp(const char* argv0) {
    std::cout << "Usage: " << argv0 << " [OPTIONS]\n"
              << "  --quick                         Run fast benchmark profile (<3s total)\n"
              << "  --all                           Run full benchmark profile (default)\n"
              << "  --markdown                      Output GitHub-flavored Markdown tables\n"
              << "  --json [PATH]                   Output structured JSON (to PATH or stdout)\n"
              << "  --mode <ephemeral|relaxed|strict|all>  Filter Section 4 durability mode (default: all)\n"
              << "  --ops <N>                       Override op count for Section 4\n"
              << "  --threads <N>                   Override concurrent client count for Section 4\n"
              << "  -h, --help                      Show this help message\n";
}

std::string NormalizeModeFilter(std::string_view m) {
    std::string s;
    s.reserve(m.size());
    for (char c : m) {
        s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (s == "memory_only" || s == "ram" || s == "ephemeral") return "ephemeral";
    if (s == "async" || s == "relaxed") return "relaxed";
    if (s == "sync" || s == "strict") return "strict";
    if (s == "all") return "all";
    return s;
}

BenchOptions ParseArgs(int argc, char** argv) {
    BenchOptions opts;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "-h" || arg == "--help") {
            PrintHelp(argv[0]);
            std::exit(0);
        } else if (arg == "--quick") {
            opts.quick = true;
        } else if (arg == "--all") {
            opts.quick = false;
        } else if (arg == "--markdown") {
            opts.markdown = true;
        } else if (arg == "--json") {
            opts.json_enabled = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                opts.json_path = argv[++i];
            }
        } else if (arg == "--mode" && i + 1 < argc) {
            opts.mode_filter = NormalizeModeFilter(argv[++i]);
            if (opts.mode_filter != "all" && opts.mode_filter != "ephemeral" &&
                opts.mode_filter != "relaxed" && opts.mode_filter != "strict") {
                std::cerr << "Invalid --mode: " << argv[i]
                          << " (expected ephemeral|relaxed|strict|all)\n";
                std::exit(1);
            }
        } else if (arg == "--ops" && i + 1 < argc) {
            opts.ops_override = std::atoi(argv[++i]);
        } else if (arg == "--threads" && i + 1 < argc) {
            opts.threads_override = std::atoi(argv[++i]);
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            PrintHelp(argv[0]);
            std::exit(1);
        }
    }
    return opts;
}

std::string FindWasmClangxx() {
#ifdef WHISKDB_WASM_CLANGXX
    if (std::string_view(WHISKDB_WASM_CLANGXX).size() > 0 &&
        std::filesystem::exists(WHISKDB_WASM_CLANGXX)) {
        return WHISKDB_WASM_CLANGXX;
    }
#endif
    if (const char* home = std::getenv("HOME")) {
        auto p = std::filesystem::path(home) / ".whisk-tools/bin/clang++";
        if (std::filesystem::exists(p)) {
            return p.string();
        }
    }
    return "clang++";
}

double ReadVmRssMb() {
    std::ifstream ifs("/proc/self/status");
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            std::istringstream iss(line.substr(6));
            double kb = 0.0;
            if (iss >> kb) {
                return kb / 1024.0;
            }
        }
    }
    return 0.0;
}

std::string JsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:   out.push_back(c); break;
        }
    }
    return out;
}

// -----------------------------------------------------------------------------
// Row Types & Data Generators
// -----------------------------------------------------------------------------
#pragma pack(push, 1)
struct RowU32U64U64 {
    uint32_t a;
    uint64_t b;
    uint64_t c;
};
static_assert(sizeof(RowU32U64U64) == 20);

struct RowU64U64U64 {
    uint64_t id;
    uint64_t score;
    uint64_t val;
};
static_assert(sizeof(RowU64U64U64) == 24);

struct Ball {
    uint64_t id;
    float x, y, vx, vy, r;
};
static_assert(sizeof(Ball) == 28);
#pragma pack(pop)

std::vector<RowU32U64U64> MakeSeqU32U64U64(uint32_t n, uint64_t mod_c = 1000) {
    std::mt19937_64 rng(0xdeadbeefULL);
    std::vector<RowU32U64U64> out(n);
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = RowU32U64U64{i, rng(), rng() % mod_c};
    }
    return out;
}

std::vector<std::vector<uint8_t>> MakeSeqU32U64Str(uint32_t n, uint64_t mod_s = 1000) {
    std::mt19937_64 rng(0xdeadbeefULL);
    std::vector<std::vector<uint8_t>> out;
    out.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
        std::vector<uint8_t> row;
        WbinWriter w(row);
        w.WriteU32(i);
        w.WriteU64(rng());
        const uint64_t bucket = rng() % mod_s;
        w.WriteString("str_bucket_" + std::to_string(bucket));
        out.push_back(std::move(row));
    }
    return out;
}

std::vector<uint8_t> FlattenRows(const std::vector<std::vector<uint8_t>>& rows, size_t start, size_t count) {
    std::vector<uint8_t> out;
    for (size_t i = start; i < start + count; ++i) {
        out.insert(out.end(), rows[i].begin(), rows[i].end());
    }
    return out;
}

// -----------------------------------------------------------------------------
// Timing & Result Recording
// -----------------------------------------------------------------------------
struct BenchStats {
    double median_us{0};
    double mean_us{0};
    double p99_us{0};
    double ops_per_sec{0};
    uint64_t total_ops{0};
};

struct MetricRecord {
    std::string section;
    std::string mode;
    std::string workload;
    uint64_t total_ops{0};
    double ops_per_sec{0};
    double avg_lat_us{0};
    double p50_lat_us{0};
    double p99_lat_us{0};
    std::string unit{"us"};
};

struct BenchReport {
    const BenchOptions& opts;
    std::vector<MetricRecord> metrics;
    bool quiet_stdout{false};

    void Record(std::string section, std::string mode, std::string workload,
                const BenchStats& st, std::string unit = "us") {
        const double ops_s = (st.ops_per_sec > 0.0)
                                 ? st.ops_per_sec
                                 : (st.mean_us > 0.0 ? (1e6 / st.mean_us) : 0.0);
        metrics.push_back(MetricRecord{
            .section = std::move(section),
            .mode = std::move(mode),
            .workload = std::move(workload),
            .total_ops = st.total_ops,
            .ops_per_sec = ops_s,
            .avg_lat_us = st.mean_us,
            .p50_lat_us = st.median_us,
            .p99_lat_us = st.p99_us,
            .unit = std::move(unit),
        });
    }
};

BenchStats ComputeStats(std::vector<double>& samples, double total_wall_sec = 0.0) {
    if (samples.empty()) return {};
    std::sort(samples.begin(), samples.end());
    const double sum = std::accumulate(samples.begin(), samples.end(), 0.0);
    const double mean = sum / static_cast<double>(samples.size());
    const size_t p99_idx = std::min(samples.size() - 1, static_cast<size_t>(samples.size() * 0.99));
    const double ops_sec = (total_wall_sec > 0.0)
                               ? (static_cast<double>(samples.size()) / total_wall_sec)
                               : (mean > 0.0 ? (1e6 / mean) : 0.0);
    return BenchStats{
        .median_us = samples[samples.size() / 2],
        .mean_us = mean,
        .p99_us = samples[p99_idx],
        .ops_per_sec = ops_sec,
        .total_ops = static_cast<uint64_t>(samples.size()),
    };
}

template <typename PrepareFn, typename RoutineFn>
BenchStats RunBench(int warmup, int iters, PrepareFn&& prepare, RoutineFn&& routine) {
    for (int i = 0; i < warmup; ++i) {
        prepare();
        routine();
    }
    std::vector<double> samples;
    samples.reserve(static_cast<size_t>(iters));
    for (int i = 0; i < iters; ++i) {
        prepare();
        const auto t0 = Clock::now();
        routine();
        const auto t1 = Clock::now();
        samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    return ComputeStats(samples);
}

int ScaleIters(const BenchOptions& opts, int full_iters, int quick_iters) {
    return opts.quick ? quick_iters : full_iters;
}

void PrintSectionHeader(const BenchReport& rep, const std::string& title,
                        const std::vector<std::string>& cols,
                        const std::vector<int>& widths) {
    if (rep.quiet_stdout) return;
    std::cout << "\n";
    if (rep.opts.markdown) {
        std::cout << "### " << title << "\n\n| ";
        for (const auto& c : cols) std::cout << c << " | ";
        std::cout << "\n|";
        for (size_t i = 0; i < cols.size(); ++i) {
            std::cout << (i == 0 ? " :--- |" : " ---: |");
        }
        std::cout << "\n";
    } else {
        std::cout << "=== " << title << " ===\n";
        int total_w = 0;
        for (size_t i = 0; i < cols.size(); ++i) {
            if (i == 0) {
                std::cout << std::left << std::setw(widths[i]) << cols[i];
            } else {
                std::cout << std::right << std::setw(widths[i]) << cols[i];
            }
            total_w += widths[i];
        }
        std::cout << "\n" << std::string(static_cast<size_t>(total_w), '-') << "\n";
    }
}

void PrintDatastoreRow(const BenchReport& rep, const std::string& name, const BenchStats& st) {
    if (rep.quiet_stdout) return;
    if (rep.opts.markdown) {
        std::cout << "| `" << name << "` | "
                  << std::fixed << std::setprecision(2) << st.median_us << " us | "
                  << st.mean_us << " us | "
                  << st.p99_us << " us |\n";
    } else {
        std::cout << std::left << std::setw(54) << name
                  << std::right << std::setw(10) << std::fixed << std::setprecision(2) << st.median_us << " us"
                  << std::setw(10) << st.mean_us << " us"
                  << std::setw(10) << st.p99_us << " us\n";
    }
}

std::vector<uint8_t> CompileGuestWasm(const std::string& cpp_code, const std::string& name) {
    namespace fs = std::filesystem;
    const fs::path tmp_dir = fs::temp_directory_path() / "whiskdb_v2_bench_wasm";
    fs::create_directories(tmp_dir);
    const fs::path src_path = tmp_dir / (name + ".cpp");
    const fs::path wasm_path = tmp_dir / (name + ".wasm");
    {
        std::ofstream ofs(src_path, std::ios::trunc);
        ofs << cpp_code;
    }

    const std::string clang = FindWasmClangxx();
    const std::string cmd =
        "\"" + clang + "\" --target=wasm32 -std=c++23 -O3 -mbulk-memory -msimd128 -nostdlib "
        "-fno-exceptions -fno-rtti -Wl,--no-entry -Wl,--export-dynamic "
        "-I\"" + std::string(WHISKDB_SOURCE_DIR) + "/include/sdk\" "
        "\"" + src_path.string() + "\" -o \"" + wasm_path.string() + "\"";
    if (std::system(cmd.c_str()) != 0) {
        std::cerr << "Failed to compile bench WASM: " << cmd << "\n";
        std::exit(1);
    }
    std::ifstream ifs(wasm_path, std::ios::binary | std::ios::ate);
    std::vector<uint8_t> bytes(static_cast<size_t>(ifs.tellg()));
    ifs.seekg(0);
    ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return bytes;
}

const std::string& GetPhysicsGuestSource() {
    static const std::string src = R"CPP(
#include "whisk_guest.hpp"

#pragma pack(push, 1)
struct Ball {
    uint64_t id;
    float x, y, vx, vy, r;
};
#pragma pack(pop)

static whisk::Table<Ball> g_balls("balls", "pk_id");
static Ball g_scratch[512];

WHISK_FUNC(noop) {
    return 0;
}

WHISK_FUNC(iterate_256) {
    const int32_t n = g_balls.LoadAllInto(g_scratch, 256);
    if (n <= 0) return -1;
    whisk::SetResultPod(n);
    return 0;
}

WHISK_FUNC(insert_256_batch) {
    const int32_t ins = g_balls.InsertBatch(reinterpret_cast<const Ball*>(_args_ptr),
                                            static_cast<size_t>(_args_len) / sizeof(Ball));
    return ins >= 0 ? 0 : ins;
}

WHISK_FUNC(update_one) {
    whisk::Reader r(_args_ptr, _args_len);
    uint64_t id = 0;
    float dt = 0.016f;
    if (!r.Read(id) || !r.Read(dt)) return -1;
    Ball b{};
    if (!g_balls.GetByPk(id, b)) return -2;
    b.x += b.vx * dt;
    b.y += b.vy * dt;
    if (b.x < 0.0f || b.x > 1000.0f) b.vx = -b.vx;
    if (b.y < 0.0f || b.y > 1000.0f) b.vy = -b.vy;
    if (g_balls.UpdateByIndex(g_balls.PkIndexId(), b) < 0) return -3;
    return 0;
}

WHISK_FUNC(update_two) {
    whisk::Reader r(_args_ptr, _args_len);
    uint64_t id1 = 0;
    uint64_t id2 = 1;
    float dt = 0.016f;
    if (!r.Read(id1) || !r.Read(id2) || !r.Read(dt)) return -1;
    Ball b1{};
    Ball b2{};
    if (!g_balls.GetByPk(id1, b1) || !g_balls.GetByPk(id2, b2)) return -2;
    b1.x += b1.vx * dt;
    b2.x += b2.vx * dt;
    if (g_balls.UpdateByIndex(g_balls.PkIndexId(), b1) < 0) return -3;
    if (g_balls.UpdateByIndex(g_balls.PkIndexId(), b2) < 0) return -4;
    return 0;
}

WHISK_FUNC(update_256_batch) {
    const int32_t n = g_balls.LoadAllInto(g_scratch, 256);
    if (n <= 0) return -1;
    for (int32_t i = 0; i < n; ++i) {
        g_scratch[i].x += g_scratch[i].vx * 0.016f;
        g_scratch[i].y += g_scratch[i].vy * 0.016f;
    }
    return g_balls.UpdateBatch(g_balls.PkIndexId(), g_scratch, static_cast<size_t>(n)) >= 0 ? 0 : -2;
}

WHISK_FUNC(physics_tick_256) {
    const int32_t n = g_balls.LoadAllInto(g_scratch, 256);
    if (n <= 0) return -1;
    for (int32_t i = 0; i < n; ++i) {
        g_scratch[i].x += g_scratch[i].vx * 0.016f;
        g_scratch[i].y += g_scratch[i].vy * 0.016f;
        if (g_scratch[i].x < 0.0f || g_scratch[i].x > 1000.0f) g_scratch[i].vx = -g_scratch[i].vx;
        if (g_scratch[i].y < 0.0f || g_scratch[i].y > 1000.0f) g_scratch[i].vy = -g_scratch[i].vy;
    }
    for (int32_t i = 0; i < n; ++i) {
        for (int32_t j = i + 1; j < n; ++j) {
            const float dx = g_scratch[j].x - g_scratch[i].x;
            const float dy = g_scratch[j].y - g_scratch[i].y;
            const float rsum = g_scratch[i].r + g_scratch[j].r;
            if (dx * dx + dy * dy < rsum * rsum) {
                const float tvx = g_scratch[i].vx;
                const float tvy = g_scratch[i].vy;
                g_scratch[i].vx = g_scratch[j].vx;
                g_scratch[i].vy = g_scratch[j].vy;
                g_scratch[j].vx = tvx;
                g_scratch[j].vy = tvy;
            }
        }
    }
    return g_balls.UpdateBatch(g_balls.PkIndexId(), g_scratch, static_cast<size_t>(n)) >= 0 ? 0 : -2;
}
)CPP";
    return src;
}

// =============================================================================
// Section 1: Fair Apples-to-Apples Datastore Benchmarks (CommitTx(true) + TxDiff)
// =============================================================================
void RunSection1Datastore(BenchReport& rep) {
    PrintSectionHeader(rep,
        "1. Raw In-Memory Datastore (SpacetimeDB generic.rs Parity, CommitTx(true))",
        {"Benchmark", "Median", "Mean", "p99"}, {54, 13, 13, 13});

    Datastore ds;
    const auto& o = rep.opts;

    auto record_ds = [&](const std::string& name, const BenchStats& st) {
        PrintDatastoreRow(rep, name, st);
        rep.Record("datastore", "ephemeral", name, st);
    };

    // 1. empty transaction (BeginTx + CommitTx(true))
    record_ds("whisk_raw/mem/empty",
              RunBench(ScaleIters(o, 500, 100), ScaleIters(o, 10000, 1000), []() {}, [&]() {
                  ds.BeginTx();
                  auto r = ds.CommitTx(true);
                  (void)r;
              }));

    // Fixed u32_u64_u64 tables: UniqueDirect, UniqueBTree, BTreeEachColumn
    const TableId t_fixed_ud = *ds.CreateTable("u32_u64_u64_ud", {
        {"a", ColumnType::U32, false, true, false},
        {"b", ColumnType::U64, false, false, false},
        {"c", ColumnType::U64, false, false, false},
    });
    const IndexId t_fixed_ud_pk = *ds.GetTable(t_fixed_ud)->Schema().primary_key_index;

    const TableId t_fixed_ubt = *ds.CreateTable("u32_u64_u64_ubt", {
        {"a", ColumnType::U32, false, false, false},
        {"b", ColumnType::U64, false, false, false},
        {"c", ColumnType::U64, false, false, false},
    }, {
        {kInvalidIndexId, "ubt_a", 0, IndexKind::UniqueBTree},
    });
    const IndexId t_fixed_ubt_pk = *ds.FindIndexId(t_fixed_ubt, "ubt_a");

    const TableId t_fixed_bt = *ds.CreateTable("u32_u64_u64_bt", {
        {"a", ColumnType::U32, false, false, false},
        {"b", ColumnType::U64, false, false, false},
        {"c", ColumnType::U64, false, false, false},
    }, {
        {kInvalidIndexId, "bt_a", 0, IndexKind::BTree},
        {kInvalidIndexId, "bt_b", 1, IndexKind::BTree},
        {kInvalidIndexId, "bt_c", 2, IndexKind::BTree},
    });
    const IndexId t_fixed_bt_c = *ds.FindIndexId(t_fixed_bt, "bt_c");

    // String u32_u64_str tables: UniqueDirect, UniqueBTree, BTreeEachColumn
    const TableId t_str_ud = *ds.CreateTable("u32_u64_str_ud", {
        {"a", ColumnType::U32, false, true, false},
        {"b", ColumnType::U64, false, false, false},
        {"c", ColumnType::String, false, false, false},
    });
    const IndexId t_str_ud_pk = *ds.GetTable(t_str_ud)->Schema().primary_key_index;

    const TableId t_str_ubt = *ds.CreateTable("u32_u64_str_ubt", {
        {"a", ColumnType::U32, false, false, false},
        {"b", ColumnType::U64, false, false, false},
        {"c", ColumnType::String, false, false, false},
    }, {
        {kInvalidIndexId, "ubt_a", 0, IndexKind::UniqueBTree},
    });
    const IndexId t_str_ubt_pk = *ds.FindIndexId(t_str_ubt, "ubt_a");

    const TableId t_str_bt = *ds.CreateTable("u32_u64_str_bt", {
        {"a", ColumnType::U32, false, false, false},
        {"b", ColumnType::U64, false, false, false},
        {"c", ColumnType::String, false, false, false},
    }, {
        {kInvalidIndexId, "bt_a", 0, IndexKind::BTree},
        {kInvalidIndexId, "bt_b", 1, IndexKind::BTree},
        {kInvalidIndexId, "bt_c", 2, IndexKind::BTree},
    });
    const IndexId t_str_bt_c = *ds.FindIndexId(t_str_bt, "bt_c");

    const auto fixed_rows = MakeSeqU32U64U64(2048 + 256, 1000);
    const std::span<const uint8_t> fixed_load_bytes(
        reinterpret_cast<const uint8_t*>(fixed_rows.data()), 2048 * sizeof(RowU32U64U64));
    const std::span<const uint8_t> fixed_add_bytes(
        reinterpret_cast<const uint8_t*>(fixed_rows.data() + 2048), 256 * sizeof(RowU32U64U64));

    // insert_bulk u32_u64_u64 UniqueBTree (exact SpacetimeDB parity)
    record_ds("whisk_raw/mem/insert_bulk/u32_u64_u64/ubt/2048+256",
              RunBench(ScaleIters(o, 10, 3), ScaleIters(o, 100, 20),
                  [&]() {
                      (void)ds.ClearTable(t_fixed_ubt);
                      (void)ds.InsertBatch(t_fixed_ubt, fixed_load_bytes);
                  },
                  [&]() {
                      ds.BeginTx();
                      (void)ds.InsertBatch(t_fixed_ubt, fixed_add_bytes);
                      (void)ds.CommitTx(true);
                  }));

    // insert_bulk u32_u64_u64 UniqueDirect (dense-PK specialization)
    record_ds("whisk_raw/mem/insert_bulk/u32_u64_u64/ud/2048+256",
              RunBench(ScaleIters(o, 10, 3), ScaleIters(o, 100, 20),
                  [&]() {
                      (void)ds.ClearTable(t_fixed_ud);
                      (void)ds.InsertBatch(t_fixed_ud, fixed_load_bytes);
                  },
                  [&]() {
                      ds.BeginTx();
                      (void)ds.InsertBatch(t_fixed_ud, fixed_add_bytes);
                      (void)ds.CommitTx(true);
                  }));

    // insert_bulk u32_u64_u64 BTreeEachColumn
    record_ds("whisk_raw/mem/insert_bulk/u32_u64_u64/bt/2048+256",
              RunBench(ScaleIters(o, 5, 2), ScaleIters(o, 50, 15),
                  [&]() {
                      (void)ds.ClearTable(t_fixed_bt);
                      (void)ds.InsertBatch(t_fixed_bt, fixed_load_bytes);
                  },
                  [&]() {
                      ds.BeginTx();
                      (void)ds.InsertBatch(t_fixed_bt, fixed_add_bytes);
                      (void)ds.CommitTx(true);
                  }));

    // update_bulk u32_u64_u64 UniqueBTree 2048/256 (scan + mutate b+=1 + update inside timer)
    std::vector<uint8_t> upd_fixed_buf(256 * sizeof(RowU32U64U64));
    auto run_fixed_update_bulk = [&](TableId tid, IndexId pk_idx) {
        return RunBench(ScaleIters(o, 10, 3), ScaleIters(o, 100, 20),
            [&]() {
                (void)ds.ClearTable(tid);
                (void)ds.InsertBatch(tid, fixed_load_bytes);
            },
            [&]() {
                ds.BeginTx();
                size_t scanned = 0;
                (void)ds.ScanTable(tid, [&](const Table& tbl, RowPointer ptr) {
                    RowU32U64U64 row{};
                    tbl.ReadRowWbinInto(ptr, ds.Blobs(), reinterpret_cast<uint8_t*>(&row), sizeof(row));
                    row.b += 1;
                    std::memcpy(upd_fixed_buf.data() + scanned * sizeof(RowU32U64U64),
                                &row, sizeof(RowU32U64U64));
                    return ++scanned < 256;
                });
                (void)ds.UpdateBatchByUniqueIndex(tid, pk_idx, upd_fixed_buf);
                (void)ds.CommitTx(true);
            });
    };

    record_ds("whisk_raw/mem/update_bulk/u32_u64_u64/ubt/2048/256",
              run_fixed_update_bulk(t_fixed_ubt, t_fixed_ubt_pk));
    record_ds("whisk_raw/mem/update_bulk/u32_u64_u64/ud/2048/256",
              run_fixed_update_bulk(t_fixed_ud, t_fixed_ud_pk));

    // iterate u32_u64_u64 256 rows (wrapped in BeginTx / CommitTx(true))
    (void)ds.ClearTable(t_fixed_ud);
    (void)ds.InsertBatch(t_fixed_ud, std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(fixed_rows.data()), 256 * sizeof(RowU32U64U64)));
    std::vector<uint8_t> scan_out;
    record_ds("whisk_raw/mem/iterate/u32_u64_u64/count=256",
              RunBench(ScaleIters(o, 50, 10), ScaleIters(o, 2000, 250), []() {}, [&]() {
                  ds.BeginTx();
                  scan_out.clear();
                  (void)ds.ScanTableToWbin(t_fixed_ud, scan_out);
                  (void)ds.CommitTx(true);
              }));

    // filter u64 BTree index load=2048 ~256 hits (wrapped in BeginTx/CommitTx(true), materializing via ReadRowWbinInto)
    const auto filter_fixed = MakeSeqU32U64U64(2048, 8);
    (void)ds.ClearTable(t_fixed_bt);
    (void)ds.InsertBatch(t_fixed_bt, std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(filter_fixed.data()), 2048 * sizeof(RowU32U64U64)));
    uint64_t bucket_i = 0;
    volatile size_t sink_acc = 0;
    record_ds("whisk_raw/mem/filter/u64/index/load=2048/cnt=256",
              RunBench(ScaleIters(o, 50, 10), ScaleIters(o, 1000, 150), []() {}, [&]() {
                  ds.BeginTx();
                  const uint64_t target = bucket_i++ & 7ULL;
                  uint8_t row_sink[64];
                  (void)ds.ScanIndexPoint(t_fixed_bt, t_fixed_bt_c, KeyView::FromU64(target),
                      [&](const Table& tbl, RowPointer ptr) {
                          sink_acc = sink_acc + tbl.ReadRowWbinInto(ptr, ds.Blobs(), row_sink, sizeof(row_sink));
                          return true;
                      });
                  (void)ds.CommitTx(true);
              }));

    // find_unique u32 PK lookup load=2048 (UniqueDirect & UniqueBTree)
    (void)ds.ClearTable(t_fixed_ud);
    (void)ds.InsertBatch(t_fixed_ud, fixed_load_bytes);
    (void)ds.ClearTable(t_fixed_ubt);
    (void)ds.InsertBatch(t_fixed_ubt, fixed_load_bytes);
    uint8_t pk_buf[64]{};
    uint32_t pk_cursor = 0;
    record_ds("whisk_raw/mem/find_unique/u32/ud/load=2048",
              RunBench(ScaleIters(o, 200, 50), ScaleIters(o, 10000, 1000), []() {}, [&]() {
                  const size_t n = ds.GetRowByPkU64(t_fixed_ud, pk_cursor++ & 2047U, pk_buf, sizeof(pk_buf));
                  sink_acc = sink_acc + n;
              }));
    record_ds("whisk_raw/mem/find_unique/u32/ubt/load=2048",
              RunBench(ScaleIters(o, 200, 50), ScaleIters(o, 5000, 500), []() {}, [&]() {
                  const uint32_t key = pk_cursor++ & 2047U;
                  (void)ds.ScanIndexPoint(t_fixed_ubt, t_fixed_ubt_pk, KeyView::FromU32(key),
                      [&](const Table& tbl, RowPointer ptr) {
                          sink_acc = sink_acc + tbl.ReadRowWbinInto(ptr, ds.Blobs(), pk_buf, sizeof(pk_buf));
                          return false;
                      });
              }));

    // String schema variants (u32_u64_str)
    const auto str_rows = MakeSeqU32U64Str(2048 + 256, 1000);
    const auto str_load = FlattenRows(str_rows, 0, 2048);
    const auto str_add = FlattenRows(str_rows, 2048, 256);

    record_ds("whisk_raw/mem/insert_bulk/u32_u64_str/ubt/2048+256",
              RunBench(ScaleIters(o, 10, 3), ScaleIters(o, 100, 20),
                  [&]() {
                      (void)ds.ClearTable(t_str_ubt);
                      (void)ds.InsertBatch(t_str_ubt, str_load);
                  },
                  [&]() {
                      ds.BeginTx();
                      (void)ds.InsertBatch(t_str_ubt, str_add);
                      (void)ds.CommitTx(true);
                  }));

    record_ds("whisk_raw/mem/insert_bulk/u32_u64_str/ud/2048+256",
              RunBench(ScaleIters(o, 10, 3), ScaleIters(o, 100, 20),
                  [&]() {
                      (void)ds.ClearTable(t_str_ud);
                      (void)ds.InsertBatch(t_str_ud, str_load);
                  },
                  [&]() {
                      ds.BeginTx();
                      (void)ds.InsertBatch(t_str_ud, str_add);
                      (void)ds.CommitTx(true);
                  }));

    record_ds("whisk_raw/mem/insert_bulk/u32_u64_str/bt/2048+256",
              RunBench(ScaleIters(o, 5, 2), ScaleIters(o, 50, 15),
                  [&]() {
                      (void)ds.ClearTable(t_str_bt);
                      (void)ds.InsertBatch(t_str_bt, str_load);
                  },
                  [&]() {
                      ds.BeginTx();
                      (void)ds.InsertBatch(t_str_bt, str_add);
                      (void)ds.CommitTx(true);
                  }));

    // iterate u32_u64_str 256 rows (wrapped in BeginTx / CommitTx(true))
    (void)ds.ClearTable(t_str_ud);
    (void)ds.InsertBatch(t_str_ud, FlattenRows(str_rows, 0, 256));
    record_ds("whisk_raw/mem/iterate/u32_u64_str/count=256",
              RunBench(ScaleIters(o, 50, 10), ScaleIters(o, 2000, 250), []() {}, [&]() {
                  ds.BeginTx();
                  scan_out.clear();
                  (void)ds.ScanTableToWbin(t_str_ud, scan_out);
                  (void)ds.CommitTx(true);
              }));

    // update_bulk u32_u64_str 2048/256 (scan + mutate b+=1 + update inside timer)
    std::vector<uint8_t> str_upd_buf;
    str_upd_buf.reserve(256 * 48);
    std::vector<uint8_t> str_row_scratch(256);
    auto run_str_update_bulk = [&](TableId tid, IndexId pk_idx) {
        return RunBench(ScaleIters(o, 10, 3), ScaleIters(o, 100, 20),
            [&]() {
                (void)ds.ClearTable(tid);
                (void)ds.InsertBatch(tid, str_load);
            },
            [&]() {
                ds.BeginTx();
                str_upd_buf.clear();
                size_t scanned = 0;
                (void)ds.ScanTable(tid, [&](const Table& tbl, RowPointer ptr) {
                    const size_t n = tbl.ReadRowWbinInto(ptr, ds.Blobs(),
                                                         str_row_scratch.data(), str_row_scratch.size());
                    WbinReader r(str_row_scratch.data(), n);
                    uint32_t a = 0;
                    uint64_t b = 0;
                    std::string_view c;
                    (void)r.ReadU32(a);
                    (void)r.ReadU64(b);
                    (void)r.ReadStringView(c);
                    WbinWriter w(str_upd_buf);
                    w.WriteU32(a);
                    w.WriteU64(b + 1);
                    w.WriteString(c);
                    return ++scanned < 256;
                });
                (void)ds.UpdateBatchByUniqueIndex(tid, pk_idx, str_upd_buf);
                (void)ds.CommitTx(true);
            });
    };

    record_ds("whisk_raw/mem/update_bulk/u32_u64_str/ubt/2048/256",
              run_str_update_bulk(t_str_ubt, t_str_ubt_pk));
    record_ds("whisk_raw/mem/update_bulk/u32_u64_str/ud/2048/256",
              run_str_update_bulk(t_str_ud, t_str_ud_pk));

    // filter string BTree index load=2048 ~256 hits (wrapped in BeginTx/CommitTx(true), ReadRowWbinInto)
    const auto filter_str_rows = MakeSeqU32U64Str(2048, 8);
    (void)ds.ClearTable(t_str_bt);
    (void)ds.InsertBatch(t_str_bt, FlattenRows(filter_str_rows, 0, 2048));
    std::vector<std::string> bucket_strs;
    for (int b = 0; b < 8; ++b) bucket_strs.push_back("str_bucket_" + std::to_string(b));
    record_ds("whisk_raw/mem/filter/string/index/load=2048/cnt=256",
              RunBench(ScaleIters(o, 50, 10), ScaleIters(o, 1000, 150), []() {}, [&]() {
                  ds.BeginTx();
                  const std::string& target = bucket_strs[bucket_i++ & 7ULL];
                  uint8_t row_sink[256];
                  (void)ds.ScanIndexPoint(t_str_bt, t_str_bt_c, KeyView::FromString(target),
                      [&](const Table& tbl, RowPointer ptr) {
                          sink_acc = sink_acc + tbl.ReadRowWbinInto(ptr, ds.Blobs(), row_sink, sizeof(row_sink));
                          return true;
                      });
                  (void)ds.CommitTx(true);
              }));
}

// =============================================================================
// Section 2: Direct-ABI WASM vs. Native C++ Gate (CallZeroCopy + Engine::CallWhisk)
// =============================================================================
void RunSection2WasmGate(BenchReport& rep, const std::vector<uint8_t>& wasm_bytes) {
    PrintSectionHeader(rep,
        "2. Direct-ABI WASM vs. Native C++ Gate (CallZeroCopy & Engine::CallWhisk)",
        {"Workload", "Native C++", "CallZeroCopy", "ZC Overhead", "CallWhisk", "Engine Ovhd"},
        {36, 13, 13, 13, 13, 13});

    const auto& o = rep.opts;

    // 1. Direct CallZeroCopy setup
    WasmConfig wcfg;
    wcfg.max_memory_mb = 64;
    wcfg.max_exec_ms = 5000;
    auto rt = WasmRuntime::Create(wcfg);
    ModuleRegistry reg(**rt);

    Datastore ds;
    const TableId tid = *ds.CreateTable("balls", {
        {"id", ColumnType::U64, false, true, false},
        {"x", ColumnType::F32, false, false, false},
        {"y", ColumnType::F32, false, false, false},
        {"vx", ColumnType::F32, false, false, false},
        {"vy", ColumnType::F32, false, false, false},
        {"r", ColumnType::F32, false, false, false},
    });
    const IndexId pk_idx = *ds.GetTable(tid)->Schema().primary_key_index;

    std::vector<Ball> init_balls(256);
    for (uint64_t i = 0; i < 256; ++i) {
        init_balls[i] = Ball{i, static_cast<float>((i % 16) * 50), static_cast<float>((i / 16) * 50),
                             10.0f, -8.0f, 5.0f};
    }
    const std::span<const uint8_t> init_b(
        reinterpret_cast<const uint8_t*>(init_balls.data()), init_balls.size() * sizeof(Ball));
    (void)ds.InsertBatch(tid, init_b);

    (void)reg.Publish(ds, "phys", wasm_bytes);
    PersistentModule* mod = reg.Find("phys");
    const auto* fn_noop = mod->func_handles.Find(std::string_view("noop"));
    const auto* fn_iter256 = mod->func_handles.Find(std::string_view("iterate_256"));
    const auto* fn_ins256 = mod->func_handles.Find(std::string_view("insert_256_batch"));
    const auto* fn_u1 = mod->func_handles.Find(std::string_view("update_one"));
    const auto* fn_u256 = mod->func_handles.Find(std::string_view("update_256_batch"));
    const auto* fn_phys = mod->func_handles.Find(std::string_view("physics_tick_256"));

    // 2. Full Engine::CallWhisk setup
    auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral, .wasm_config = wcfg});
    auto eng = std::move(*eng_res);
    const TableId eng_tid = *eng->CreateTable("balls", {
        {"id", ColumnType::U64, false, true, false},
        {"x", ColumnType::F32, false, false, false},
        {"y", ColumnType::F32, false, false, false},
        {"vx", ColumnType::F32, false, false, false},
        {"vy", ColumnType::F32, false, false, false},
        {"r", ColumnType::F32, false, false, false},
    });
    (void)eng->InsertBatch(eng_tid, init_b);
    (void)eng->PublishModule("phys", wasm_bytes);

    auto emit_cmp = [&](const std::string& label, const BenchStats& nat_st,
                        const BenchStats& zc_st, const BenchStats& eng_st) {
        const double zc_pct = (nat_st.median_us > 1e-6)
                                  ? ((zc_st.median_us - nat_st.median_us) / nat_st.median_us) * 100.0
                                  : 0.0;
        const double eng_pct = (nat_st.median_us > 1e-6)
                                   ? ((eng_st.median_us - nat_st.median_us) / nat_st.median_us) * 100.0
                                   : 0.0;
        if (!rep.quiet_stdout) {
            if (rep.opts.markdown) {
                std::cout << "| `" << label << "` | " << std::fixed << std::setprecision(2)
                          << nat_st.median_us << " us | " << zc_st.median_us << " us | "
                          << std::showpos << zc_pct << "%" << std::noshowpos << " | "
                          << eng_st.median_us << " us | "
                          << std::showpos << eng_pct << "%" << std::noshowpos << " |\n";
            } else {
                std::cout << std::left << std::setw(36) << label
                          << std::right << std::setw(10) << std::fixed << std::setprecision(2) << nat_st.median_us << " us"
                          << std::setw(10) << zc_st.median_us << " us"
                          << std::setw(12) << std::showpos << zc_pct << "%" << std::noshowpos
                          << std::setw(10) << eng_st.median_us << " us"
                          << std::setw(12) << std::showpos << eng_pct << "%" << std::noshowpos << "\n";
            }
        }
        rep.Record("wasm_gate", "native_cpp", label, nat_st);
        rep.Record("wasm_gate", "wasm_zerocopy", label, zc_st);
        rep.Record("wasm_gate", "wasm_engine_call", label, eng_st);
    };

    // 1. noop
    auto nat_noop = RunBench(ScaleIters(o, 500, 100), ScaleIters(o, 10000, 1000), []() {}, [&]() {
        ds.BeginTx();
        (void)ds.CommitTx(false);
    });
    auto zc_noop = RunBench(ScaleIters(o, 500, 100), ScaleIters(o, 10000, 1000), []() {}, [&]() {
        ds.BeginTx();
        (void)reg.CallZeroCopy(ds, *mod, *fn_noop, {});
        (void)ds.CommitTx(false);
    });
    auto eng_noop = RunBench(ScaleIters(o, 500, 100), ScaleIters(o, 10000, 1000), []() {}, [&]() {
        auto r = eng->CallWhisk("phys", "noop", {});
        (void)r;
    });
    emit_cmp("noop", nat_noop, zc_noop, eng_noop);

    // 2. update_one
    std::vector<uint8_t> u1_args;
    { WbinWriter w(u1_args); w.WriteU64(42); w.WriteF32(0.016f); }
    auto nat_u1 = RunBench(ScaleIters(o, 200, 50), ScaleIters(o, 5000, 500), []() {}, [&]() {
        ds.BeginTx();
        Ball b{};
        if (ds.GetRowByPkU64(tid, 42, reinterpret_cast<uint8_t*>(&b), sizeof(b)) == sizeof(b)) {
            b.x += b.vx * 0.016f;
            b.y += b.vy * 0.016f;
            if (b.x < 0.0f || b.x > 1000.0f) b.vx = -b.vx;
            if (b.y < 0.0f || b.y > 1000.0f) b.vy = -b.vy;
            (void)ds.UpdateByUniqueIndex(tid, pk_idx,
                std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&b), sizeof(b)));
        }
        (void)ds.CommitTx(false);
    });
    auto zc_u1 = RunBench(ScaleIters(o, 200, 50), ScaleIters(o, 5000, 500), []() {}, [&]() {
        ds.BeginTx();
        (void)reg.CallZeroCopy(ds, *mod, *fn_u1, u1_args);
        (void)ds.CommitTx(false);
    });
    auto eng_u1 = RunBench(ScaleIters(o, 200, 50), ScaleIters(o, 5000, 500), []() {}, [&]() {
        auto r = eng->CallWhisk("phys", "update_one", u1_args);
        (void)r;
    });
    emit_cmp("update_one", nat_u1, zc_u1, eng_u1);

    // 3. iterate_256
    std::vector<uint8_t> nat_scan_buf;
    auto nat_iter256 = RunBench(ScaleIters(o, 50, 10), ScaleIters(o, 2000, 300), []() {}, [&]() {
        nat_scan_buf.clear();
        (void)ds.ScanTableToWbin(tid, nat_scan_buf);
    });
    auto zc_iter256 = RunBench(ScaleIters(o, 50, 10), ScaleIters(o, 2000, 300), []() {}, [&]() {
        (void)reg.CallZeroCopy(ds, *mod, *fn_iter256, {});
    });
    auto eng_iter256 = RunBench(ScaleIters(o, 50, 10), ScaleIters(o, 2000, 300), []() {}, [&]() {
        auto r = eng->CallWhisk("phys", "iterate_256", {});
        (void)r;
    });
    emit_cmp("iterate_256", nat_iter256, zc_iter256, eng_iter256);

    // 4. insert_256_batch (on 2048 load)
    std::vector<Ball> load_balls(2048);
    for (uint64_t i = 0; i < 2048; ++i) load_balls[i] = Ball{i, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f};
    std::vector<Ball> add_balls(256);
    for (uint64_t i = 0; i < 256; ++i) add_balls[i] = Ball{2048 + i, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f};
    const std::span<const uint8_t> load_b(reinterpret_cast<const uint8_t*>(load_balls.data()), load_balls.size() * sizeof(Ball));
    const std::span<const uint8_t> add_b(reinterpret_cast<const uint8_t*>(add_balls.data()), add_balls.size() * sizeof(Ball));

    auto nat_ins256 = RunBench(ScaleIters(o, 5, 2), ScaleIters(o, 50, 15),
        [&]() { (void)ds.ClearTable(tid); (void)ds.InsertBatch(tid, load_b); },
        [&]() { ds.BeginTx(); (void)ds.InsertBatch(tid, add_b); (void)ds.CommitTx(false); });
    auto zc_ins256 = RunBench(ScaleIters(o, 5, 2), ScaleIters(o, 50, 15),
        [&]() { (void)ds.ClearTable(tid); (void)ds.InsertBatch(tid, load_b); },
        [&]() { ds.BeginTx(); (void)reg.CallZeroCopy(ds, *mod, *fn_ins256, add_b); (void)ds.CommitTx(false); });
    auto eng_ins256 = RunBench(ScaleIters(o, 5, 2), ScaleIters(o, 50, 15),
        [&]() { (void)eng->ClearTable(eng_tid); (void)eng->InsertBatch(eng_tid, load_b); },
        [&]() { auto r = eng->CallWhisk("phys", "insert_256_batch", add_b); (void)r; });
    emit_cmp("insert_256_batch (load=2048)", nat_ins256, zc_ins256, eng_ins256);

    // 5. update_256_batch (on 2048 load, scanning + mutating + updating 256 rows)
    std::vector<Ball> upd256_scratch(256);
    const std::span<const uint8_t> upd256_bytes(
        reinterpret_cast<const uint8_t*>(upd256_scratch.data()), upd256_scratch.size() * sizeof(Ball));
    auto nat_u256 = RunBench(ScaleIters(o, 10, 3), ScaleIters(o, 100, 20),
        [&]() { (void)ds.ClearTable(tid); (void)ds.InsertBatch(tid, load_b); },
        [&]() {
            ds.BeginTx();
            size_t n = 0;
            (void)ds.ScanTable(tid, [&](const Table& tbl, RowPointer ptr) {
                tbl.ReadRowWbinInto(ptr, ds.Blobs(),
                                    reinterpret_cast<uint8_t*>(&upd256_scratch[n]), sizeof(Ball));
                upd256_scratch[n].x += upd256_scratch[n].vx * 0.016f;
                upd256_scratch[n].y += upd256_scratch[n].vy * 0.016f;
                return ++n < 256;
            });
            (void)ds.UpdateBatchByUniqueIndex(tid, pk_idx, upd256_bytes);
            (void)ds.CommitTx(false);
        });
    auto zc_u256 = RunBench(ScaleIters(o, 10, 3), ScaleIters(o, 100, 20),
        [&]() { (void)ds.ClearTable(tid); (void)ds.InsertBatch(tid, load_b); },
        [&]() {
            ds.BeginTx();
            (void)reg.CallZeroCopy(ds, *mod, *fn_u256, {});
            (void)ds.CommitTx(false);
        });
    auto eng_u256 = RunBench(ScaleIters(o, 10, 3), ScaleIters(o, 100, 20),
        [&]() { (void)eng->ClearTable(eng_tid); (void)eng->InsertBatch(eng_tid, load_b); },
        [&]() {
            auto r = eng->CallWhisk("phys", "update_256_batch", {});
            (void)r;
        });
    emit_cmp("update_256_batch (load=2048)", nat_u256, zc_u256, eng_u256);

    // 6. physics_tick_256 (restore 256 balls)
    (void)ds.ClearTable(tid);
    (void)ds.InsertBatch(tid, init_b);
    (void)eng->ClearTable(eng_tid);
    (void)eng->InsertBatch(eng_tid, init_b);

    auto nat_phys = RunBench(ScaleIters(o, 10, 3), ScaleIters(o, 200, 30), []() {}, [&]() {
        ds.BeginTx();
        nat_scan_buf.clear();
        (void)ds.ScanTableToWbin(tid, nat_scan_buf);
        const size_t n = nat_scan_buf.size() / sizeof(Ball);
        auto* balls = reinterpret_cast<Ball*>(nat_scan_buf.data());
        for (size_t i = 0; i < n; ++i) {
            balls[i].x += balls[i].vx * 0.016f;
            balls[i].y += balls[i].vy * 0.016f;
            if (balls[i].x < 0.0f || balls[i].x > 1000.0f) balls[i].vx = -balls[i].vx;
            if (balls[i].y < 0.0f || balls[i].y > 1000.0f) balls[i].vy = -balls[i].vy;
        }
        for (size_t i = 0; i < n; ++i) {
            for (size_t j = i + 1; j < n; ++j) {
                const float dx = balls[j].x - balls[i].x;
                const float dy = balls[j].y - balls[i].y;
                const float rsum = balls[i].r + balls[j].r;
                if (dx * dx + dy * dy < rsum * rsum) {
                    std::swap(balls[i].vx, balls[j].vx);
                    std::swap(balls[i].vy, balls[j].vy);
                }
            }
        }
        (void)ds.UpdateBatchByUniqueIndex(tid, pk_idx, nat_scan_buf);
        (void)ds.CommitTx(false);
    });
    auto zc_phys = RunBench(ScaleIters(o, 10, 3), ScaleIters(o, 200, 30), []() {}, [&]() {
        ds.BeginTx();
        (void)reg.CallZeroCopy(ds, *mod, *fn_phys, {});
        (void)ds.CommitTx(false);
    });
    auto eng_phys = RunBench(ScaleIters(o, 10, 3), ScaleIters(o, 200, 30), []() {}, [&]() {
        auto r = eng->CallWhisk("phys", "physics_tick_256", {});
        (void)r;
    });
    emit_cmp("physics_tick_256 (32k pairs)", nat_phys, zc_phys, eng_phys);
}

#ifndef WHISKDB_DISABLE_SQL
// =============================================================================
// Section 3: Isolated SQL Frontend vs. Direct Binary API
// =============================================================================
void RunSection3SqlVsBinary(BenchReport& rep) {
    PrintSectionHeader(rep,
        "3. Isolated SQL Frontend vs. Direct Binary API",
        {"Operation", "Direct Binary", "SQL Frontend", "Ratio"},
        {42, 14, 14, 10});

    const auto& o = rep.opts;
    Datastore ds;
    const TableId tid = *ds.CreateTable("items", {
        {"id", ColumnType::U64, false, true, false},
        {"score", ColumnType::U64, false, false, false},
        {"val", ColumnType::U64, false, false, false},
    }, {
        {kInvalidIndexId, "idx_score", 1, IndexKind::BTree},
    });
    const IndexId pk_idx = *ds.GetTable(tid)->Schema().primary_key_index;
    const IndexId score_idx = *ds.FindIndexId(tid, "idx_score");

    std::vector<RowU64U64U64> rows(2048);
    for (uint64_t i = 0; i < 2048; ++i) {
        rows[i] = RowU64U64U64{i, i % 1000ULL, i * 10ULL};
    }
    (void)ds.InsertBatch(tid, std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(rows.data()), rows.size() * sizeof(RowU64U64U64)));

    auto emit_sql_cmp = [&](const std::string& label, const BenchStats& bin_st, const BenchStats& sql_st) {
        const double ratio = (bin_st.median_us > 1e-6) ? (sql_st.median_us / bin_st.median_us) : 0.0;
        if (!rep.quiet_stdout) {
            if (rep.opts.markdown) {
                std::cout << "| `" << label << "` | " << std::fixed << std::setprecision(2)
                          << bin_st.median_us << " us | " << sql_st.median_us << " us | "
                          << std::setprecision(1) << ratio << "x |\n";
            } else {
                std::cout << std::left << std::setw(42) << label
                          << std::right << std::setw(11) << std::fixed << std::setprecision(2) << bin_st.median_us << " us"
                          << std::setw(11) << sql_st.median_us << " us"
                          << std::setw(9) << std::setprecision(1) << ratio << "x\n";
            }
        }
        rep.Record("sql_vs_binary", "binary_api", label, bin_st);
        rep.Record("sql_vs_binary", "sql_frontend", label, sql_st);
    };

    // 1. Point lookup: SELECT * FROM items WHERE id = 42 vs GetRowByPkU64
    volatile size_t sink = 0;
    uint8_t pk_buf[64]{};
    auto bin_pk = RunBench(ScaleIters(o, 100, 20), ScaleIters(o, 5000, 500), []() {}, [&]() {
        sink = sink + ds.GetRowByPkU64(tid, 42, pk_buf, sizeof(pk_buf));
    });
    auto sql_pk = RunBench(ScaleIters(o, 50, 10), ScaleIters(o, 1000, 200), []() {}, [&]() {
        auto r = SqlFrontend::Execute(ds, "SELECT * FROM items WHERE id = 42");
        if (!r || r->rows.size() != 1) { std::cerr << "SQL PK lookup failed\n"; std::exit(1); }
    });
    emit_sql_cmp("point_lookup (WHERE id = 42)", bin_pk, sql_pk);

    // 2. BTree range scan: SELECT * FROM items WHERE score BETWEEN 100 AND 200 vs ScanIndexRange
    const KeyView lo = KeyView::FromU64(100);
    const KeyView hi = KeyView::FromU64(200);
    auto bin_rng = RunBench(ScaleIters(o, 50, 10), ScaleIters(o, 1000, 150), []() {}, [&]() {
        (void)ds.ScanIndexRange(tid, score_idx, &lo, true, &hi, true,
            [&](const Table& tbl, RowPointer ptr) {
                sink = sink + tbl.ReadRowWbinInto(ptr, ds.Blobs(), pk_buf, sizeof(pk_buf));
                return true;
            });
    });
    auto sql_rng = RunBench(ScaleIters(o, 20, 5), ScaleIters(o, 500, 100), []() {}, [&]() {
        auto r = SqlFrontend::Execute(ds, "SELECT * FROM items WHERE score BETWEEN 100 AND 200");
        if (!r || r->rows.empty()) { std::cerr << "SQL range lookup failed\n"; std::exit(1); }
    });
    emit_sql_cmp("range_scan (score BETWEEN 100 AND 200)", bin_rng, sql_rng);

    // 3. Single-row INSERT
    const RowU64U64U64 ins_row{5000, 150, 999};
    const std::span<const uint8_t> ins_bytes(reinterpret_cast<const uint8_t*>(&ins_row), sizeof(ins_row));
    auto bin_ins = RunBench(ScaleIters(o, 50, 10), ScaleIters(o, 1000, 200),
        [&]() { (void)ds.DeleteByIndexPoint(tid, pk_idx, KeyView::FromU64(5000)); },
        [&]() {
            ds.BeginTx();
            (void)ds.InsertRow(tid, ins_bytes);
            (void)ds.CommitTx(false);
        });
    auto sql_ins = RunBench(ScaleIters(o, 20, 5), ScaleIters(o, 500, 100),
        [&]() { (void)ds.DeleteByIndexPoint(tid, pk_idx, KeyView::FromU64(5000)); },
        [&]() {
            auto r = SqlFrontend::Execute(ds, "INSERT INTO items (id, score, val) VALUES (5000, 150, 999)");
            if (!r) { std::cerr << "SQL INSERT failed\n"; std::exit(1); }
        });
    emit_sql_cmp("single_insert (id=5000)", bin_ins, sql_ins);

    // 4. Single-row UPDATE
    const RowU64U64U64 upd_row{42, 42, 12345};
    const std::span<const uint8_t> upd_bytes(reinterpret_cast<const uint8_t*>(&upd_row), sizeof(upd_row));
    auto bin_upd = RunBench(ScaleIters(o, 50, 10), ScaleIters(o, 1000, 200), []() {}, [&]() {
        ds.BeginTx();
        (void)ds.UpdateByUniqueIndex(tid, pk_idx, upd_bytes);
        (void)ds.CommitTx(false);
    });
    auto sql_upd = RunBench(ScaleIters(o, 20, 5), ScaleIters(o, 500, 100), []() {}, [&]() {
        auto r = SqlFrontend::Execute(ds, "UPDATE items SET val = 12345 WHERE id = 42");
        if (!r) { std::cerr << "SQL UPDATE failed\n"; std::exit(1); }
    });
    emit_sql_cmp("single_update (WHERE id = 42)", bin_upd, sql_upd);
}
#endif // WHISKDB_DISABLE_SQL

// =============================================================================
// Section 4: 3 Durability Modes (ephemeral / relaxed / strict) Over Live TCP
// =============================================================================
void RunSection4TcpDurability(BenchReport& rep, const std::vector<uint8_t>& wasm_bytes) {
    PrintSectionHeader(rep,
        "4. Durability Modes Over Live TCP (Server 127.0.0.1:0, 1 & 4 Clients)",
        {"Mode", "Workload", "Ops", "Throughput", "p50 (us)", "p99 (us)"},
        {12, 24, 8, 16, 12, 12});

    const auto& o = rep.opts;
    const std::vector<DurabilityMode> all_modes = {
        DurabilityMode::Ephemeral,
        DurabilityMode::Relaxed,
        DurabilityMode::Strict,
    };

    for (DurabilityMode dm : all_modes) {
        const std::string mode_name(ToString(dm));
        if (o.mode_filter != "all" && o.mode_filter != mode_name) continue;

        const std::filesystem::path data_dir =
            std::filesystem::temp_directory_path() / ("whiskdb_bench_s4_" + mode_name);
        std::filesystem::remove_all(data_dir);
        std::filesystem::create_directories(data_dir);

        EngineOptions eopts;
        eopts.data_dir = data_dir;
        eopts.durability = dm;
        eopts.checkpoint_wal_records = 0; // disable background checkpointing during short bench
        auto eng_res = Engine::Open(eopts);
        if (!eng_res) {
            std::cerr << "Section 4 Engine::Open failed: " << eng_res.error().Message() << "\n";
            std::exit(1);
        }
        auto eng = std::move(*eng_res);

        // Create tables: "items" for RowInsert, "balls" for WhiskCall(update_one)
        const TableId items_tid = *eng->CreateTable("items", {
            {"id", ColumnType::U64, false, true, false},
            {"score", ColumnType::U64, false, false, false},
            {"val", ColumnType::U64, false, false, false},
        });
        const TableId balls_tid = *eng->CreateTable("balls", {
            {"id", ColumnType::U64, false, true, false},
            {"x", ColumnType::F32, false, false, false},
            {"y", ColumnType::F32, false, false, false},
            {"vx", ColumnType::F32, false, false, false},
            {"vy", ColumnType::F32, false, false, false},
            {"r", ColumnType::F32, false, false, false},
        });
        std::vector<Ball> balls(64);
        for (uint64_t i = 0; i < 64; ++i) {
            balls[i] = Ball{i, 100.0f, 100.0f, 10.0f, 5.0f, 5.0f};
        }
        (void)eng->InsertBatch(balls_tid, std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(balls.data()), balls.size() * sizeof(Ball)));
        (void)eng->PublishModule("phys", wasm_bytes);

        Server srv("127.0.0.1", 0, *eng);
        if (auto sr = srv.Start(); !sr) {
            std::cerr << "Section 4 Server::Start failed: " << sr.error().Message() << "\n";
            std::exit(1);
        }
        const uint16_t port = srv.Port();

        auto run_tcp_bench = [&](const std::string& workload_label, int num_clients,
                                 int ops_per_client, bool is_whisk_call) {
            std::vector<WhiskClient> clients(static_cast<size_t>(num_clients));
            for (int c = 0; c < num_clients; ++c) {
                if (auto cr = clients[static_cast<size_t>(c)].Connect("127.0.0.1", port); !cr) {
                    std::cerr << "Client connect failed: " << cr.error().Message() << "\n";
                    std::exit(1);
                }
            }
            if (!is_whisk_call) {
                (void)clients[0].TableClear(items_tid);
            }

            // Warmup 5 ops per client
            for (int c = 0; c < num_clients; ++c) {
                for (int w = 0; w < 5; ++w) {
                    if (is_whisk_call) {
                        std::vector<uint8_t> args;
                        WbinWriter wr(args);
                        wr.WriteU64(static_cast<uint64_t>(c));
                        wr.WriteF32(0.016f);
                        (void)clients[static_cast<size_t>(c)].CallWhisk("phys", "update_one", args);
                    } else {
                        RowU64U64U64 row{static_cast<uint64_t>(c) * 1000000ULL + static_cast<uint64_t>(w),
                                         100ULL, 200ULL};
                        (void)clients[static_cast<size_t>(c)].RowInsert(items_tid,
                            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&row), sizeof(row)));
                    }
                }
            }

            std::vector<std::vector<double>> thread_samples(static_cast<size_t>(num_clients));
            int ready = 0;
            std::mutex start_mu;
            std::condition_variable ready_cv;
            std::condition_variable start_cv;
            bool go = false;

            std::vector<std::thread> workers;
            workers.reserve(static_cast<size_t>(num_clients));
            for (int c = 0; c < num_clients; ++c) {
                workers.emplace_back([&, c]() {
                    auto& cli = clients[static_cast<size_t>(c)];
                    auto& samples = thread_samples[static_cast<size_t>(c)];
                    samples.reserve(static_cast<size_t>(ops_per_client));

                    std::vector<uint8_t> args;
                    if (is_whisk_call) {
                        WbinWriter wr(args);
                        wr.WriteU64(static_cast<uint64_t>(c));
                        wr.WriteF32(0.016f);
                    }

                    {
                        std::unique_lock<std::mutex> lk(start_mu);
                        if (++ready == num_clients) {
                            ready_cv.notify_one();
                        }
                        start_cv.wait(lk, [&]() { return go; });
                    }

                    for (int i = 0; i < ops_per_client; ++i) {
                        const auto t0 = Clock::now();
                        if (is_whisk_call) {
                            auto r = cli.CallWhisk("phys", "update_one", args);
                            if (!r) { std::cerr << "CallWhisk failed: " << r.error().Message() << "\n"; std::exit(1); }
                        } else {
                            RowU64U64U64 row{
                                static_cast<uint64_t>(c) * 1000000ULL + 1000ULL + static_cast<uint64_t>(i),
                                static_cast<uint64_t>(i),
                                static_cast<uint64_t>(i * 2)};
                            auto r = cli.RowInsert(items_tid,
                                std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&row), sizeof(row)));
                            if (!r) { std::cerr << "RowInsert failed: " << r.error().Message() << "\n"; std::exit(1); }
                        }
                        const auto t1 = Clock::now();
                        samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
                    }
                });
            }

            Clock::time_point wall0;
            {
                std::unique_lock<std::mutex> lk(start_mu);
                ready_cv.wait(lk, [&]() { return ready == num_clients; });
                wall0 = Clock::now();
                go = true;
            }
            start_cv.notify_all();
            for (auto& th : workers) th.join();
            const auto wall1 = Clock::now();
            const double wall_sec = std::chrono::duration<double>(wall1 - wall0).count();

            for (auto& cli : clients) cli.Close();

            std::vector<double> all_samples;
            all_samples.reserve(static_cast<size_t>(num_clients * ops_per_client));
            for (const auto& ts : thread_samples) {
                all_samples.insert(all_samples.end(), ts.begin(), ts.end());
            }
            const BenchStats st = ComputeStats(all_samples, wall_sec);

            if (!rep.quiet_stdout) {
                if (rep.opts.markdown) {
                    std::cout << "| `" << mode_name << "` | `" << workload_label << "` | "
                              << st.total_ops << " | " << std::fixed << std::setprecision(1)
                              << st.ops_per_sec << " ops/s | " << st.median_us << " | "
                              << st.p99_us << " |\n";
                } else {
                    std::cout << std::left << std::setw(12) << mode_name
                              << std::setw(24) << workload_label
                              << std::right << std::setw(8) << st.total_ops
                              << std::setw(11) << std::fixed << std::setprecision(1) << st.ops_per_sec << " op/s"
                              << std::setw(12) << st.median_us
                              << std::setw(12) << st.p99_us << "\n";
                }
            }
            rep.Record("tcp_durability", mode_name, workload_label, st);
        };

        const int default_1c = (dm == DurabilityMode::Strict)
                                   ? ScaleIters(o, 200, 40)
                                   : ScaleIters(o, 2000, 300);
        const int default_4c = (dm == DurabilityMode::Strict)
                                   ? ScaleIters(o, 100, 25)
                                   : ScaleIters(o, 1000, 150);
        const int ops_1c = (o.ops_override > 0) ? o.ops_override : default_1c;
        const int ops_4c = (o.ops_override > 0) ? std::max(10, o.ops_override / 4) : default_4c;
        const int multi_threads = (o.threads_override > 1) ? o.threads_override : 4;

        run_tcp_bench("RowInsert_1c", 1, ops_1c, false);
        run_tcp_bench("RowInsert_" + std::to_string(multi_threads) + "c", multi_threads, ops_4c, false);
        run_tcp_bench("WhiskCall_1c", 1, ops_1c, true);
        run_tcp_bench("WhiskCall_" + std::to_string(multi_threads) + "c", multi_threads, ops_4c, true);

        srv.Stop();
        eng.reset();
        std::filesystem::remove_all(data_dir);
    }
}

// =============================================================================
// Section 5: Live TCP Co-Location (4-RTT vs 1-RTT) & 10-Subscriber Fan-Out
// =============================================================================
void RunSection5TcpColocationAndFanout(BenchReport& rep, const std::vector<uint8_t>& wasm_bytes) {
    PrintSectionHeader(rep,
        "5. Live TCP Co-Location (4-RTT CRUD vs 1-RTT WhiskCall) & 10-Subscriber Fan-Out",
        {"Workload", "Median", "Mean", "p99"},
        {54, 13, 13, 13});

    const auto& o = rep.opts;
    auto eng = std::move(*Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral}));
    const TableId tid = *eng->CreateTable("balls", {
        {"id", ColumnType::U64, false, true, false},
        {"x", ColumnType::F32, false, false, false},
        {"y", ColumnType::F32, false, false, false},
        {"vx", ColumnType::F32, false, false, false},
        {"vy", ColumnType::F32, false, false, false},
        {"r", ColumnType::F32, false, false, false},
    });
    const IndexId pk = *eng->Store().GetTable(tid)->Schema().primary_key_index;

    std::vector<Ball> balls(256);
    for (uint64_t i = 0; i < 256; ++i) balls[i] = Ball{i, 10.0f, 20.0f, 5.0f, -3.0f, 4.0f};
    const std::span<const uint8_t> ball_bytes(
        reinterpret_cast<const uint8_t*>(balls.data()), balls.size() * sizeof(Ball));
    (void)eng->InsertBatch(tid, ball_bytes);
    (void)eng->PublishModule("phys", wasm_bytes);

    Server srv("127.0.0.1", 0, *eng);
    if (auto sr = srv.Start(); !sr) {
        std::cerr << "Section 5 Server::Start failed: " << sr.error().Message() << "\n";
        std::exit(1);
    }
    const uint16_t port = srv.Port();

    WhiskClient cli;
    if (auto cr = cli.Connect("127.0.0.1", port); !cr) {
        std::cerr << "Section 5 client connect failed: " << cr.error().Message() << "\n";
        std::exit(1);
    }

    // 1. 4-RTT TCP CRUD (RowGet + RowUpdate x2)
    auto st_4rtt = RunBench(ScaleIters(o, 20, 5), ScaleIters(o, 500, 100), []() {}, [&]() {
        for (uint64_t target : {uint64_t{0}, uint64_t{1}}) {
            auto gr = cli.RowGet(tid, target);
            if (!gr || !gr->has_value()) { std::cerr << "4-RTT RowGet failed\n"; std::exit(1); }
            Ball b{};
            std::memcpy(&b, (*gr)->data(), sizeof(Ball));
            b.x += b.vx * 0.016f;
            auto ur = cli.RowUpdate(tid, pk,
                std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&b), sizeof(Ball)));
            if (!ur || !*ur) { std::cerr << "4-RTT RowUpdate failed\n"; std::exit(1); }
        }
    });
    PrintDatastoreRow(rep, "tcp/colocation/4rtt_crud (RowGet+RowUpdate x2)", st_4rtt);
    rep.Record("tcp_colocation", "ephemeral", "4rtt_crud", st_4rtt);

    // 2. 1-RTT WhiskCall ("update_two")
    std::vector<uint8_t> u2_args;
    { WbinWriter w(u2_args); w.WriteU64(0); w.WriteU64(1); w.WriteF32(0.016f); }
    auto st_1rtt = RunBench(ScaleIters(o, 20, 5), ScaleIters(o, 500, 100), []() {}, [&]() {
        auto cr = cli.CallWhisk("phys", "update_two", u2_args);
        if (!cr) { std::cerr << "1-RTT WhiskCall failed\n"; std::exit(1); }
    });
    PrintDatastoreRow(rep, "tcp/colocation/1rtt_whisk_call (update_two)", st_1rtt);
    rep.Record("tcp_colocation", "ephemeral", "1rtt_whisk_call", st_1rtt);

    // 3. 10 live TCP WhiskClient subscribers receiving 256-row TableDelta push frames end-to-end
    constexpr int kSubs = 10;
    std::vector<WhiskClient> sub_clients(kSubs);
    for (int i = 0; i < kSubs; ++i) {
        if (auto cr = sub_clients[static_cast<size_t>(i)].Connect("127.0.0.1", port); !cr) {
            std::cerr << "Subscriber connect failed\n"; std::exit(1);
        }
        auto sr = sub_clients[static_cast<size_t>(i)].Subscribe(tid, false);
        if (!sr) { std::cerr << "Subscribe failed: " << sr.error().Message() << "\n"; std::exit(1); }
    }

    const int fan_warmup = ScaleIters(o, 5, 2);
    const int fan_iters = ScaleIters(o, 100, 20);
    const int total_fan_rounds = fan_warmup + fan_iters;
    std::atomic<uint64_t> pushes_verified{0};

    std::vector<double> fan_samples;
    fan_samples.reserve(static_cast<size_t>(fan_iters));

    // Synchronize 10 subscriber reader threads per round
    std::mutex round_mu;
    std::condition_variable round_cv;
    int round_ready = 0;
    int round_done = 0;
    int current_round = 0;
    bool stop_subs = false;

    std::vector<std::thread> sub_threads;
    sub_threads.reserve(kSubs);
    for (int s = 0; s < kSubs; ++s) {
        sub_threads.emplace_back([&, s]() {
            auto& sc = sub_clients[static_cast<size_t>(s)];
            for (int r = 1; r <= total_fan_rounds; ++r) {
                {
                    std::unique_lock<std::mutex> lk(round_mu);
                    ++round_ready;
                    round_cv.notify_all();
                    round_cv.wait(lk, [&]() { return stop_subs || current_round >= r; });
                    if (stop_subs) return;
                }
                auto pf = sc.ReadPush();
                if (!pf || pf->event_type != PushEventType::TableDelta || pf->table_id != tid) {
                    std::cerr << "Subscriber " << s << " ReadPush mismatch\n";
                    std::exit(1);
                }
                pushes_verified.fetch_add(1, std::memory_order_relaxed);
                {
                    std::lock_guard<std::mutex> lk(round_mu);
                    ++round_done;
                    round_cv.notify_all();
                }
            }
        });
    }

    for (int r = 1; r <= total_fan_rounds; ++r) {
        {
            std::unique_lock<std::mutex> lk(round_mu);
            round_cv.wait(lk, [&]() { return round_ready == kSubs; });
            round_ready = 0;
            round_done = 0;
            current_round = r;
        }
        const auto t0 = Clock::now();
        round_cv.notify_all();
        auto ur = cli.RowsUpdateBatch(tid, pk, ball_bytes);
        if (!ur || *ur != 256) { std::cerr << "Fan-out RowsUpdateBatch failed\n"; std::exit(1); }
        {
            std::unique_lock<std::mutex> lk(round_mu);
            round_cv.wait(lk, [&]() { return round_done == kSubs; });
        }
        const auto t1 = Clock::now();
        if (r > fan_warmup) {
            fan_samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
        }
    }

    {
        std::lock_guard<std::mutex> lk(round_mu);
        stop_subs = true;
        round_cv.notify_all();
    }
    for (auto& th : sub_threads) th.join();
    for (auto& sc : sub_clients) sc.Close();
    cli.Close();
    srv.Stop();

    const uint64_t expected_pushes = static_cast<uint64_t>(total_fan_rounds) * kSubs;
    if (pushes_verified.load() != expected_pushes) {
        std::cerr << "Expected " << expected_pushes << " pushes, got " << pushes_verified.load() << "\n";
        std::exit(1);
    }

    const BenchStats fan_st = ComputeStats(fan_samples);
    PrintDatastoreRow(rep, "tcp/fanout/256_rows_10_subs (real sockets)", fan_st);
    rep.Record("tcp_fanout", "ephemeral", "256_rows_10_subs", fan_st);
}

// =============================================================================
// Section 6: Boot Time & Memory Footprint (/proc/self/status VmRSS)
// =============================================================================
void RunSection6BootAndMemory(BenchReport& rep, const std::vector<uint8_t>& wasm_bytes) {
    PrintSectionHeader(rep,
        "6. Boot Time & Memory Footprint (/proc/self/status VmRSS)",
        {"Metric", "Value", "Unit", "Notes"},
        {42, 14, 10, 32});

    const auto& o = rep.opts;

    auto emit_boot = [&](const std::string& label, double val, const std::string& unit, const std::string& note) {
        if (!rep.quiet_stdout) {
            if (rep.opts.markdown) {
                std::cout << "| `" << label << "` | " << std::fixed << std::setprecision(2)
                          << val << " | " << unit << " | " << note << " |\n";
            } else {
                std::cout << std::left << std::setw(42) << label
                          << std::right << std::setw(14) << std::fixed << std::setprecision(2) << val
                          << std::setw(10) << unit << "  "
                          << std::left << note << "\n";
            }
        }
        const double as_us = (unit == "ms") ? (val * 1000.0) : val;
        BenchStats st{.median_us = as_us, .mean_us = as_us, .p99_us = as_us, .ops_per_sec = 0.0, .total_ops = 1};
        rep.Record("boot_memory", "ephemeral", label, st, unit);
    };

    // 1. Cold ephemeral boot (us)
    std::vector<double> cold_samples;
    const int boot_iters = ScaleIters(o, 20, 5);
    for (int i = 0; i < boot_iters; ++i) {
        const auto t0 = Clock::now();
        auto eng = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
        const auto t1 = Clock::now();
        if (!eng) { std::cerr << "Cold boot failed\n"; std::exit(1); }
        cold_samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    const BenchStats cold_st = ComputeStats(cold_samples);
    emit_boot("cold_ephemeral_boot", cold_st.median_us, "us", "median of " + std::to_string(boot_iters) + " boots");

    // 2. Cached .cwasm reload (us)
    const std::filesystem::path cwasm_dir =
        std::filesystem::temp_directory_path() / "whiskdb_bench_s6_cwasm";
    std::filesystem::remove_all(cwasm_dir);
    std::filesystem::create_directories(cwasm_dir);
    {
        WasmConfig wcfg;
        wcfg.cache_dir = cwasm_dir.string();
        auto rt = *WasmRuntime::Create(wcfg);
        ModuleRegistry reg(*rt);
        Datastore ds;
        (void)ds.CreateTable("balls", {
            {"id", ColumnType::U64, false, true, false},
            {"x", ColumnType::F32, false, false, false},
            {"y", ColumnType::F32, false, false, false},
            {"vx", ColumnType::F32, false, false, false},
            {"vy", ColumnType::F32, false, false, false},
            {"r", ColumnType::F32, false, false, false},
        });
        (void)reg.Publish(ds, "phys", wasm_bytes);
    }
    std::vector<double> cwasm_samples;
    for (int i = 0; i < boot_iters; ++i) {
        WasmConfig wcfg;
        wcfg.cache_dir = cwasm_dir.string();
        auto rt = *WasmRuntime::Create(wcfg);
        ModuleRegistry reg(*rt);
        Datastore ds;
        (void)ds.CreateTable("balls", {
            {"id", ColumnType::U64, false, true, false},
            {"x", ColumnType::F32, false, false, false},
            {"y", ColumnType::F32, false, false, false},
            {"vx", ColumnType::F32, false, false, false},
            {"vy", ColumnType::F32, false, false, false},
            {"r", ColumnType::F32, false, false, false},
        });
        const auto t0 = Clock::now();
        auto pub = reg.Publish(ds, "phys", wasm_bytes);
        const auto t1 = Clock::now();
        if (!pub) { std::cerr << "Cached .cwasm reload failed\n"; std::exit(1); }
        cwasm_samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    std::filesystem::remove_all(cwasm_dir);
    const BenchStats cwasm_st = ComputeStats(cwasm_samples);
    emit_boot("cached_cwasm_reload", cwasm_st.median_us, "us", "deserialize .cwasm + instantiate");

    // 3. Durable recovery boot (5,000-row snapshot + 500-tx WAL tail + bulk index rebuild, ms)
    const std::filesystem::path rec_dir =
        std::filesystem::temp_directory_path() / "whiskdb_bench_s6_recovery";
    std::filesystem::remove_all(rec_dir);
    std::filesystem::create_directories(rec_dir);
    {
        auto eng = *Engine::Open(EngineOptions{
            .data_dir = rec_dir,
            .durability = DurabilityMode::Relaxed,
            .checkpoint_wal_records = 0,
        });
        const TableId tid = *eng->CreateTable("items", {
            {"id", ColumnType::U64, false, true, false},
            {"score", ColumnType::U64, false, false, false},
            {"val", ColumnType::U64, false, false, false},
        }, {
            {kInvalidIndexId, "idx_score", 1, IndexKind::BTree},
        });
        std::vector<RowU64U64U64> snap_rows(5000);
        for (uint64_t i = 0; i < 5000; ++i) snap_rows[i] = RowU64U64U64{i, i % 500ULL, i};
        (void)eng->InsertBatch(tid, std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(snap_rows.data()), snap_rows.size() * sizeof(RowU64U64U64)));
        (void)eng->Checkpoint();

        for (uint64_t i = 5000; i < 5500; ++i) {
            RowU64U64U64 r{i, i % 500ULL, i};
            (void)eng->InsertRow(tid, std::span<const uint8_t>(
                reinterpret_cast<const uint8_t*>(&r), sizeof(r)));
        }
    }
    const auto r0 = Clock::now();
    auto rec_eng = *Engine::Open(EngineOptions{
        .data_dir = rec_dir,
        .durability = DurabilityMode::Relaxed,
        .checkpoint_wal_records = 0,
    });
    const auto r1 = Clock::now();
    const double rec_ms = std::chrono::duration<double, std::milli>(r1 - r0).count();
    const auto rec_tid = rec_eng->Store().FindTableId("items");
    if (!rec_tid || rec_eng->Store().TableRowCount(*rec_tid) != 5500) {
        std::cerr << "Recovery row count mismatch!\n";
        std::exit(1);
    }
    rec_eng.reset();
    std::filesystem::remove_all(rec_dir);
    emit_boot("durable_recovery_boot", rec_ms, "ms", "5000-row snap + 500-tx WAL + rebuild");

    // 4. VmRSS (MB): idle vs 10,000 rows + 1 WASM module
    const double rss_idle = ReadVmRssMb();
    emit_boot("vm_rss_idle", rss_idle, "MB", "/proc/self/status VmRSS");

    auto mem_eng = *Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
    const TableId mem_tid = *mem_eng->CreateTable("balls", {
        {"id", ColumnType::U64, false, true, false},
        {"x", ColumnType::F32, false, false, false},
        {"y", ColumnType::F32, false, false, false},
        {"vx", ColumnType::F32, false, false, false},
        {"vy", ColumnType::F32, false, false, false},
        {"r", ColumnType::F32, false, false, false},
    });
    std::vector<Ball> ten_k(10000);
    for (uint64_t i = 0; i < 10000; ++i) ten_k[i] = Ball{i, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f};
    (void)mem_eng->InsertBatch(mem_tid, std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(ten_k.data()), ten_k.size() * sizeof(Ball)));
    (void)mem_eng->PublishModule("phys", wasm_bytes);

    const double rss_loaded = ReadVmRssMb();
    emit_boot("vm_rss_10k_rows_1_wasm", rss_loaded, "MB", "10,000 rows + 1 warm WASM module");
}

void WriteJsonReport(const BenchReport& rep) {
    std::ostringstream js;
    js << "{\n"
       << "  \"profile\": \"" << (rep.opts.quick ? "quick" : "all") << "\",\n"
       << "  \"mode_filter\": \"" << JsonEscape(rep.opts.mode_filter) << "\",\n"
       << "  \"metrics\": [\n";
    for (size_t i = 0; i < rep.metrics.size(); ++i) {
        const auto& m = rep.metrics[i];
        js << "    {\n"
           << "      \"section\": \"" << JsonEscape(m.section) << "\",\n"
           << "      \"mode\": \"" << JsonEscape(m.mode) << "\",\n"
           << "      \"workload\": \"" << JsonEscape(m.workload) << "\",\n"
           << "      \"total_ops\": " << m.total_ops << ",\n"
           << "      \"ops_per_sec\": " << std::fixed << std::setprecision(2) << m.ops_per_sec << ",\n"
           << "      \"avg_lat_us\": " << m.avg_lat_us << ",\n"
           << "      \"p50_lat_us\": " << m.p50_lat_us << ",\n"
           << "      \"p99_lat_us\": " << m.p99_lat_us << ",\n"
           << "      \"unit\": \"" << JsonEscape(m.unit) << "\"\n"
           << "    }" << (i + 1 < rep.metrics.size() ? "," : "") << "\n";
    }
    js << "  ]\n"
       << "}\n";

    if (rep.opts.json_path.empty()) {
        std::cout << js.str();
    } else {
        std::ofstream ofs(rep.opts.json_path, std::ios::trunc);
        if (!ofs) {
            std::cerr << "Failed to open JSON output file: " << rep.opts.json_path << "\n";
            std::exit(1);
        }
        ofs << js.str();
    }
}

} // namespace

int main(int argc, char** argv) {
    const BenchOptions opts = ParseArgs(argc, argv);
    BenchReport rep{
        .opts = opts,
        .metrics = {},
        .quiet_stdout = (opts.json_enabled && opts.json_path.empty()),
    };

    const auto wasm_bytes = CompileGuestWasm(GetPhysicsGuestSource(), "physics_bench");

    RunSection1Datastore(rep);
    RunSection2WasmGate(rep, wasm_bytes);
#ifndef WHISKDB_DISABLE_SQL
    RunSection3SqlVsBinary(rep);
#endif
    RunSection4TcpDurability(rep, wasm_bytes);
    RunSection5TcpColocationAndFanout(rep, wasm_bytes);
    RunSection6BootAndMemory(rep, wasm_bytes);

    if (opts.json_enabled) {
        WriteJsonReport(rep);
    }
    return 0;
}
