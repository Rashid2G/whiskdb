// whiskdb: WhiskDB v2 reactive in-memory state engine server.
//   whiskdb [--config <file>] [--data-dir <dir>] [--host <ip>] [--port <n>] [--durability strict|relaxed|ephemeral]
#include "config.hpp"
#include "engine.hpp"
#include "logger.hpp"
#include "network/server.hpp"

#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <thread>

#ifndef WHISKDB_VERSION
#define WHISKDB_VERSION "0.2.0"
#endif

namespace {

volatile std::sig_atomic_t g_stop = 0;

void OnSignal(int) {
    g_stop = 1;
}

void PrintUsage(std::FILE* out) {
    std::println(out, "WhiskDB {} server", WHISKDB_VERSION);
    std::println(out,
                 "usage: whiskdb [--config <file>] [--data-dir <dir>] [--host <ip>] [--port <n>] "
                 "[--durability strict|relaxed|ephemeral] [--admin-token <tok>] [-v|--version] [-h|--help]");
    std::println(out, "");
    std::println(out, "Options:");
    std::println(out, "  --config <file>          Path to TOML config file (default: ./config.toml if present)");
    std::println(out, "  --data-dir <dir>         Directory for WAL segments and snapshots (default: ./data)");
    std::println(out, "  --host <ip>              Bind address (default: 0.0.0.0)");
    std::println(out, "  --port <n>               TCP/WebSocket listen port, 0 for ephemeral (default: 8080)");
    std::println(out, "  --durability <mode>      Durability mode: strict | relaxed | ephemeral (default: relaxed)");
    std::println(out, "  --admin-token <tok>      Static admin auth token (or WHISKDB_ADMIN_TOKEN env var)");
    std::println(out, "  -v, --version            Show version information");
    std::println(out, "  -h, --help               Show this help message");
}

void SplitFlagEq(std::string_view arg,
                 std::string_view& flag_out,
                 std::optional<std::string_view>& inline_val_out) noexcept {
    if (arg.starts_with("--")) {
        const size_t eq = arg.find('=');
        if (eq != std::string_view::npos) {
            flag_out = arg.substr(0, eq);
            inline_val_out = arg.substr(eq + 1);
            return;
        }
    }
    flag_out = arg;
    inline_val_out = std::nullopt;
}

std::optional<uint64_t> ParseUintInRange(std::string_view sv, uint64_t min_val, uint64_t max_val) noexcept {
    if (sv.empty()) return std::nullopt;
    uint64_t val = 0;
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec != std::errc{} || ptr != sv.data() + sv.size() || val < min_val || val > max_val) {
        return std::nullopt;
    }
    return val;
}

} // namespace

int main(int argc, char** argv) {
    using namespace database;
    const auto boot_t0 = std::chrono::steady_clock::now();

    std::string config_path = config_file_path;
    bool explicit_config = false;
    std::optional<std::string> cli_data_dir;
    std::optional<std::string> cli_host;
    std::optional<uint16_t> cli_port;
    std::optional<DurabilityMode> cli_durability;
    std::optional<std::string> cli_admin_token;

    for (int arg_idx = 1; arg_idx < argc; ++arg_idx) {
        std::string_view flag;
        std::optional<std::string_view> inline_val;
        SplitFlagEq(argv[arg_idx], flag, inline_val);

        if (flag == "--help" || flag == "-h") {
            PrintUsage(stdout);
            return 0;
        }
        if (flag == "--version" || flag == "-v") {
            std::println("whiskdb {}", WHISKDB_VERSION);
            return 0;
        }

        auto consume_value = [&](std::string_view opt_name) -> std::optional<std::string_view> {
            if (inline_val) return *inline_val;
            if (arg_idx + 1 >= argc) {
                std::println(stderr, "error: {} requires a value", opt_name);
                return std::nullopt;
            }
            return std::string_view(argv[++arg_idx]);
        };

        if (flag == "--config") {
            auto val = consume_value(flag);
            if (!val) return 2;
            if (val->empty()) {
                std::println(stderr, "error: --config path must not be empty");
                return 2;
            }
            config_path = std::string(*val);
            explicit_config = true;
        } else if (flag == "--data-dir") {
            auto val = consume_value(flag);
            if (!val) return 2;
            if (val->empty()) {
                std::println(stderr, "error: --data-dir must not be empty");
                return 2;
            }
            cli_data_dir = std::string(*val);
        } else if (flag == "--host") {
            auto val = consume_value(flag);
            if (!val) return 2;
            if (val->empty()) {
                std::println(stderr, "error: --host must not be empty");
                return 2;
            }
            cli_host = std::string(*val);
        } else if (flag == "--port") {
            auto val = consume_value(flag);
            if (!val) return 2;
            auto parsed = ParseUintInRange(*val, 0, 65535);
            if (!parsed) {
                std::println(stderr, "error: invalid port '{}' (expected 0-65535)", *val);
                return 2;
            }
            cli_port = static_cast<uint16_t>(*parsed);
        } else if (flag == "--durability") {
            auto val = consume_value(flag);
            if (!val) return 2;
            auto mode = ParseDurabilityMode(*val);
            if (!mode) {
                std::println(stderr, "error: {} (expected: strict, relaxed, or ephemeral)",
                             mode.error().Message());
                return 2;
            }
            cli_durability = *mode;
        } else if (flag == "--admin-token") {
            auto val = consume_value(flag);
            if (!val) return 2;
            cli_admin_token = std::string(*val);
        } else {
            std::println(stderr, "error: unknown flag '{}'", argv[arg_idx]);
            PrintUsage(stderr);
            return 2;
        }
    }

    std::error_code fs_ec;
    const bool config_exists = std::filesystem::exists(config_path, fs_ec);
    if (explicit_config && !config_exists) {
        std::println(stderr, "error: config file not found: '{}'", config_path);
        return 2;
    }
    if (config_exists && std::filesystem::is_directory(config_path, fs_ec)) {
        std::println(stderr, "error: config path is a directory, not a file: '{}'", config_path);
        return 2;
    }

    Config config;
    if (explicit_config || config_exists) {
        config.LoadFromFile(config_path);
        if (!config.IsValid()) {
            std::println(stderr,
                         "error: invalid config file '{}' (check TOML syntax and ensure "
                         "durability_mode is one of: strict, relaxed, ephemeral)",
                         config_path);
            return 2;
        }
    }

    EngineOptions opts;
    opts.data_dir = cli_data_dir.value_or(config.DataDir());
    opts.durability = cli_durability.value_or(config.Durability());
    opts.checkpoint_wal_records = config.CheckpointWalRecords();
    opts.wasm_config.max_memory_mb = config.WasmMaxMemoryMb();
    opts.wasm_config.max_exec_ms = config.WasmMaxExecMs();
    opts.wasm_config.enable_fuel = config.WasmEnableFuel();
    opts.wasm_config.max_fuel = config.WasmMaxFuel();
    opts.run_log_enabled = config.RunLogEnabled();
    opts.run_log_ring_capacity = config.RunLogRingCapacity();
    opts.run_log_file = config.RunLogFile();
    if (cli_admin_token.has_value()) {
        opts.admin_token = *cli_admin_token;
    } else if (const char* env_tok = std::getenv("WHISKDB_ADMIN_TOKEN");
               env_tok != nullptr && env_tok[0] != '\0') {
        opts.admin_token = env_tok;
    } else {
        opts.admin_token = config.AdminToken();
    }

    const std::string host = cli_host.value_or(config.Host());
    const uint16_t port = cli_port.value_or(config.Port());

    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);

    auto format_err = [](const Error& err) {
        return err.Message().empty() ? err.ToString() : err.Message();
    };

    auto engine_res = Engine::Open(std::move(opts));
    if (!engine_res) {
        std::println(stderr, "error: failed to open database: {}", format_err(engine_res.error()));
        return 1;
    }

    Server server(host, port, **engine_res);
    if (auto sr = server.Start(); !sr) {
        std::println(stderr, "error: failed to start server on {}:{}: {}",
                     host, port, format_err(sr.error()));
        return 1;
    }

    const auto boot_us = std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - boot_t0)
                             .count();
    LOG_INFO("WhiskDB {} listening on {}:{} (durability={}, ready in {} us)",
             WHISKDB_VERSION, host, server.Port(), ToString((*engine_res)->Durability()), boot_us);

    while (!g_stop) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    LOG_INFO("Shutting down WhiskDB...");
    server.Stop();
    LOG_INFO("WhiskDB stopped.");
    return 0;
}
