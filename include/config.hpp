#ifndef WHISKDB_CONFIG_HPP
#define WHISKDB_CONFIG_HPP

#include "common/types.hpp"
#include "logger.hpp"
#include "storage/durability.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <toml++/toml.hpp>

namespace database {

inline const std::string config_file_path{"./config.toml"};

class Config {
public:
    Config() { ResetDefaults(); }
    explicit Config(const std::string& file_path) { LoadFromFile(file_path); }

    static Config FromString(std::string_view toml_content) {
        Config config;
        config.LoadFromString(toml_content);
        return config;
    }

    void LoadFromString(std::string_view toml_content) {
        ResetDefaults();
        try {
            config_ = toml::parse(toml_content);
            ParseTable();
        } catch (const std::exception& e) {
            LOG_WARN("Could not parse config string: {}. Using default configuration.", e.what());
            is_valid_ = false;
        }
    }

    void LoadFromFile(const std::string& file_path) {
        ResetDefaults();
        try {
            config_ = toml::parse_file(file_path);
            ParseTable();
        } catch (const std::exception& e) {
            LOG_WARN("Could not parse config '{}': {}. Using default configuration.", file_path, e.what());
            is_valid_ = false;
        }
    }

    bool IsValid() const noexcept { return is_valid_; }
    const std::string& DataDir() const noexcept { return data_dir_; }
    const std::string& Host() const noexcept { return host_; }
    uint16_t Port() const noexcept { return port_; }
    const std::string& DurabilityModeName() const noexcept { return durability_mode_; }

    DurabilityMode Durability() const noexcept {
        auto mode = ParseDurabilityMode(durability_mode_);
        return mode ? *mode : DurabilityMode::Relaxed;
    }

    idx_t CheckpointWalRecords() const noexcept { return checkpoint_wal_records_; }
    idx_t WasmMaxMemoryMb() const noexcept { return wasm_max_memory_mb_; }
    idx_t WasmMaxExecMs() const noexcept { return wasm_max_exec_ms_; }
    bool  WasmEnableFuel() const noexcept { return wasm_enable_fuel_; }
    idx_t WasmMaxFuel() const noexcept { return wasm_max_fuel_; }
    bool  RunLogEnabled() const noexcept { return run_log_enabled_; }
    uint32_t RunLogRingCapacity() const noexcept { return run_log_ring_capacity_; }
    const std::string& RunLogFile() const noexcept { return run_log_file_; }
    const std::string& AdminToken() const noexcept { return admin_token_; }

private:
    void ResetDefaults() {
        data_dir_ = "./data";
        host_ = "0.0.0.0";
        port_ = 8080;
        durability_mode_ = "relaxed";
        checkpoint_wal_records_ = 100'000;
        wasm_max_memory_mb_ = 64;
        wasm_max_exec_ms_ = 5000;
        wasm_enable_fuel_ = false;
        wasm_max_fuel_ = 100'000'000;
        run_log_enabled_ = false;
        run_log_ring_capacity_ = 4096;
        run_log_file_.clear();
        admin_token_.clear();
        is_valid_ = true;
    }

    void ParseTable() {
        const toml::table* tbl = nullptr;
        if (auto node = config_["config"]; node.is_table()) tbl = node.as_table();

        auto get_string = [&](std::string_view key) -> std::optional<std::string> {
            if (tbl) {
                if (auto val = (*tbl)[key].value<std::string>()) return *val;
            }
            if (auto val = config_[key].value<std::string>()) return *val;
            return std::nullopt;
        };

        auto get_int = [&](std::string_view key) -> std::optional<int64_t> {
            if (tbl) {
                if (auto val = (*tbl)[key].value<int64_t>()) return *val;
            }
            if (auto val = config_[key].value<int64_t>()) return *val;
            return std::nullopt;
        };

        auto get_bool = [&](std::string_view key) -> std::optional<bool> {
            if (tbl) {
                if (auto val = (*tbl)[key].value<bool>()) return *val;
            }
            if (auto val = config_[key].value<bool>()) return *val;
            return std::nullopt;
        };

        if (auto v = get_string("data_dir")) data_dir_ = *v;
        else if (auto v2 = get_string("data_directory")) data_dir_ = *v2;

        if (auto v = get_string("host")) host_ = *v;
        if (auto v = get_int("port")) port_ = static_cast<uint16_t>(*v);

        if (auto v = get_string("durability_mode")) {
            auto parsed = ParseDurabilityMode(*v);
            if (parsed) {
                durability_mode_ = std::string(ToString(*parsed));
            } else {
                LOG_WARN("Invalid durability_mode '{}' in config. Falling back to 'relaxed'.", *v);
                durability_mode_ = "relaxed";
                is_valid_ = false;
            }
        }

        if (auto v = get_int("checkpoint_wal_records")) checkpoint_wal_records_ = static_cast<idx_t>(*v);
        if (auto v = get_int("wasm_max_memory_mb")) wasm_max_memory_mb_ = static_cast<idx_t>(*v);
        else if (auto v2 = config_["wasm"]["max_memory_mb"].value<int64_t>()) wasm_max_memory_mb_ = static_cast<idx_t>(*v2);
        if (auto v = get_int("wasm_max_exec_ms")) wasm_max_exec_ms_ = static_cast<idx_t>(*v);
        else if (auto v2 = config_["wasm"]["max_exec_ms"].value<int64_t>()) wasm_max_exec_ms_ = static_cast<idx_t>(*v2);
        if (auto v = get_bool("wasm_enable_fuel")) wasm_enable_fuel_ = *v;
        if (auto v = get_int("wasm_max_fuel")) wasm_max_fuel_ = static_cast<idx_t>(*v);
        if (auto v = get_bool("run_log_enabled")) run_log_enabled_ = *v;
        else if (auto v2 = config_["run_log"]["enabled"].value<bool>()) run_log_enabled_ = *v2;
        if (auto v = get_int("run_log_ring_capacity"); v && *v > 0) run_log_ring_capacity_ = static_cast<uint32_t>(*v);
        else if (auto v2 = config_["run_log"]["ring_capacity"].value<int64_t>(); v2 && *v2 > 0) run_log_ring_capacity_ = static_cast<uint32_t>(*v2);
        if (auto v = get_string("run_log_file")) run_log_file_ = *v;
        else if (auto v2 = config_["run_log"]["file"].value<std::string>()) run_log_file_ = *v2;
        if (auto v = get_string("admin_token")) admin_token_ = *v;
    }

    toml::table config_;
    std::string data_dir_{"./data"};
    std::string host_{"0.0.0.0"};
    uint16_t port_{8080};
    std::string durability_mode_{"relaxed"};
    idx_t checkpoint_wal_records_{100'000};
    idx_t wasm_max_memory_mb_{64};
    idx_t wasm_max_exec_ms_{5000};
    bool  wasm_enable_fuel_{false};
    idx_t wasm_max_fuel_{100'000'000};
    bool  run_log_enabled_{false};
    uint32_t run_log_ring_capacity_{4096};
    std::string run_log_file_;
    std::string admin_token_;
    bool  is_valid_{true};
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_CONFIG_HPP
