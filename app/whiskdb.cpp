// whiskdb: server executable.
//   whiskdb [--config <file>] [--data-dir <dir>] [--host <ip>] [--port <n>] [--durability <mode>] [--io-threads <n>]
#include "config.hpp"
#include "engine.hpp"
#include "logger.hpp"

#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <thread>

#ifndef WHISKDB_VERSION
#define WHISKDB_VERSION "0.1.0"
#endif

namespace {

std::atomic<bool> g_stop{false};

void OnSignal(int) {
    g_stop.store(true);
}

void PrintUsage(std::FILE* out) {
    std::println(out,
                 "usage: whiskdb [--config f] [--data-dir d] [--host ip] [--port n] "
                 "[--durability strict|group_commit|relaxed|memory_only] [--io-threads n] "
                 "[-v|--version] [-h|--help]");
}

std::optional<uint64_t> ParseUintInRange(std::string_view sv, uint64_t min_val, uint64_t max_val) {
    if (sv.empty()) {
        return std::nullopt;
    }
    uint64_t val = 0;
    const char* begin = sv.data();
    const char* end = sv.data() + sv.size();
    auto [ptr, ec] = std::from_chars(begin, end, val);
    if (ec != std::errc{} || ptr != end || val < min_val || val > max_val) {
        return std::nullopt;
    }
    return val;
}

} // namespace

int main(int argc, char** argv) {
    using namespace database;

    std::string config_path = config_file_path;
    bool explicit_config = false;
    std::optional<std::string> cli_data_dir;
    std::optional<std::string> cli_host;
    std::optional<uint16_t> cli_port;
    std::optional<DurabilityMode> cli_durability;
    std::optional<idx_t> cli_io_threads;

    for (int arg_idx = 1; arg_idx < argc; ++arg_idx) {
        const std::string_view flag = argv[arg_idx];
        if (flag == "--help" || flag == "-h") {
            PrintUsage(stdout);
            return 0;
        }
        if (flag == "--version" || flag == "-v") {
            std::println("whiskdb {}", WHISKDB_VERSION);
            return 0;
        }

        auto consume_value = [&](std::string_view opt_name) -> std::optional<std::string_view> {
            if (arg_idx + 1 >= argc) {
                std::println(stderr, "error: {} requires a value", opt_name);
                return std::nullopt;
            }
            return std::string_view(argv[++arg_idx]);
        };

        if (flag == "--config") {
            auto val = consume_value(flag);
            if (!val) return 2;
            config_path = std::string(*val);
            explicit_config = true;
        } else if (flag == "--data-dir") {
            auto val = consume_value(flag);
            if (!val) return 2;
            cli_data_dir = std::string(*val);
        } else if (flag == "--host") {
            auto val = consume_value(flag);
            if (!val) return 2;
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
                std::println(stderr, "error: {}", mode.error().Message());
                return 2;
            }
            cli_durability = *mode;
        } else if (flag == "--io-threads") {
            auto val = consume_value(flag);
            if (!val) return 2;
            auto parsed = ParseUintInRange(*val, 1, 1024);
            if (!parsed) {
                std::println(stderr, "error: invalid --io-threads '{}' (expected 1-1024)", *val);
                return 2;
            }
            cli_io_threads = static_cast<idx_t>(*parsed);
        } else {
            std::println(stderr, "error: unknown flag '{}'", flag);
            PrintUsage(stderr);
            return 2;
        }
    }

    if (explicit_config && !std::filesystem::exists(config_path)) {
        std::println(stderr, "error: config file not found: '{}'", config_path);
        return 2;
    }

    Config config(config_path);
    if ((explicit_config || std::filesystem::exists(config_path)) && !config.IsValid()) {
        std::println(stderr, "error: invalid config file: '{}'", config_path);
        return 2;
    }

    auto options = EngineOptions::FromConfig(config);
    if (!options) {
        std::println(stderr, "error: {}", options.error().Message());
        return 2;
    }

    if (cli_data_dir) {
        options->data_dir = *cli_data_dir;
    }
    if (cli_host) {
        options->host = *cli_host;
    }
    if (cli_port) {
        options->port = *cli_port;
    }
    if (cli_durability) {
        options->durability = *cli_durability;
    }
    if (cli_io_threads) {
        options->io_threads = *cli_io_threads;
    }

    auto engine = Engine::Open(*options);
    if (!engine) {
        std::println(stderr, "failed to open database: {}", engine.error());
        return 1;
    }
    auto started = (*engine)->StartServer();
    if (!started) {
        std::println(stderr, "failed to start server: {}", started.error());
        return 1;
    }

    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);
    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    LOG_INFO("Shutting down");
    (*engine)->StopServer();
    return 0;
}
