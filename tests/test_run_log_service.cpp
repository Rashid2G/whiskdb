#include "client/whisk_client.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "network/server.hpp"
#include "store/wbin.hpp"
#include "wasm/run_log_service.hpp"
#include "wasm_test_helper.hpp"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace database;

namespace {

int ReadProcessThreadCount() {
    std::ifstream ifs("/proc/self/status");
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.rfind("Threads:", 0) == 0) {
            std::istringstream iss(line.substr(8));
            int n = 0;
            if (iss >> n) return n;
        }
    }
    return -1;
}

int WaitForProcessThreadCount(int expected, int timeout_ms = 500) {
    int current = ReadProcessThreadCount();
    if (current < 0 || current == expected) return current;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        current = ReadProcessThreadCount();
        if (current < 0 || current == expected) return current;
    }
    return current;
}

std::filesystem::path MakeTempPath(std::string_view suffix) {
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::filesystem::temp_directory_path() /
           ("whiskdb_run_log_test_" + std::to_string(static_cast<long long>(::getpid())) +
            "_" + std::to_string(ts) + "_" + std::string(suffix));
}

void TestDisabledByDefaultAndNoThreadSpawned() {
    Config default_cfg;
    assert(default_cfg.IsValid());
    assert(!default_cfg.RunLogEnabled());
    assert(default_cfg.RunLogRingCapacity() == 4096);
    assert(default_cfg.RunLogFile().empty());

    EngineOptions default_opts;
    assert(!default_opts.run_log_enabled);
    assert(default_opts.run_log_ring_capacity == 4096);
    assert(default_opts.run_log_file.empty());

#if defined(__has_feature)
#  define WHISKDB_TEST_TSAN_ACTIVE __has_feature(thread_sanitizer)
#else
#  define WHISKDB_TEST_TSAN_ACTIVE 0
#endif
#if defined(__SANITIZE_THREAD__) || WHISKDB_TEST_TSAN_ACTIVE
    // TSan lazily spawns its own internal background thread on the first pthread_create;
    // warm it up once and wait for the dummy thread to be reaped from /proc/self/status.
    {
        const int pre_warmup = ReadProcessThreadCount();
        std::thread([] {}).join();
        if (pre_warmup > 0) {
            (void)WaitForProcessThreadCount(pre_warmup + 1, 200);
        }
    }
#endif
#undef WHISKDB_TEST_TSAN_ACTIVE

    const int threads_before = ReadProcessThreadCount();
    {
        auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
        assert(eng_res.has_value());
        auto& eng = **eng_res;
        assert(!eng.RunLogEnabled());
        assert(eng.RunLogDroppedCount() == 0);
        auto st = eng.GetRunLogStats();
        assert(!st.enabled);
        assert(st.total_recorded == 0);
        assert(st.dropped_count == 0);
        assert(eng.GetRunLogs().empty());

        const int threads_during_disabled = ReadProcessThreadCount();
        if (threads_before > 0 && threads_during_disabled > 0) {
            assert(threads_during_disabled == threads_before);
        }
    }

    // Enabling run_log_enabled spawns exactly 1 background consumer thread, joined on destruction
    {
        auto eng_res = Engine::Open(EngineOptions{
            .durability = DurabilityMode::Ephemeral,
            .run_log_enabled = true,
            .run_log_ring_capacity = 64,
        });
        assert(eng_res.has_value());
        auto& eng = **eng_res;
        assert(eng.RunLogEnabled());
        auto st = eng.GetRunLogStats();
        assert(st.enabled);
        assert(st.ring_capacity == 64);

        if (threads_before > 0) {
            const int threads_during_enabled = WaitForProcessThreadCount(threads_before + 1);
            assert(threads_during_enabled == threads_before + 1);
        }
    }
    if (threads_before > 0) {
        // On Linux, pthread_join() can return slightly before the kernel decrements
        // signal->nr_threads in /proc/self/status; wait briefly for reaping to complete.
        const int threads_after = WaitForProcessThreadCount(threads_before);
        assert(threads_after == threads_before);
    }

    std::cout << "[PASS] TestDisabledByDefaultAndNoThreadSpawned\n";
}

void TestConfigParsing() {
    // 1. Flat keys inside [config]
    const std::string flat_toml = R"TOML(
[config]
durability_mode = "ephemeral"
run_log_enabled = true
run_log_ring_capacity = 256
run_log_file = "/tmp/whisk_flat_runs.jsonl"
)TOML";
    Config c1 = Config::FromString(flat_toml);
    assert(c1.IsValid());
    assert(c1.RunLogEnabled());
    assert(c1.RunLogRingCapacity() == 256);
    assert(c1.RunLogFile() == "/tmp/whisk_flat_runs.jsonl");

    // 2. Subtable [run_log]
    const std::string sub_toml = R"TOML(
[config]
durability_mode = "ephemeral"

[run_log]
enabled = true
ring_capacity = 128
file = "/tmp/whisk_sub_runs.jsonl"
)TOML";
    Config c2 = Config::FromString(sub_toml);
    assert(c2.IsValid());
    assert(c2.RunLogEnabled());
    assert(c2.RunLogRingCapacity() == 128);
    assert(c2.RunLogFile() == "/tmp/whisk_sub_runs.jsonl");

    // 3. Engine::Open(const Config&) propagates options
    const std::string eng_toml = R"TOML(
[config]
durability_mode = "ephemeral"
run_log_enabled = true
run_log_ring_capacity = 64
)TOML";
    Config c3 = Config::FromString(eng_toml);
    auto eng_res = Engine::Open(c3);
    assert(eng_res.has_value());
    assert((*eng_res)->RunLogEnabled());
    assert((*eng_res)->GetRunLogStats().ring_capacity == 64);

    std::cout << "[PASS] TestConfigParsing\n";
}

void TestBurstDropAccounting() {
    auto svc_res = RunLogService::Create(RunLogServiceOptions{.ring_capacity = 8});
    assert(svc_res.has_value());
    auto& svc = **svc_res;

    constexpr uint64_t kBurst = 25'000;
    uint64_t accepted = 0;
    uint64_t rejected = 0;
    for (uint64_t i = 0; i < kBurst; ++i) {
        const bool ok = svc.Record(1000 + static_cast<int64_t>(i),
                                   "burst_mod", "hot_fn",
                                   RunTriggerKind::Call, 5, ErrorCode::Ok, 1, i + 1);
        if (ok) ++accepted;
        else ++rejected;
    }

    svc.Flush();
    const RunLogStats st = svc.Stats();
    assert(st.enabled);
    assert(st.ring_capacity == 8);
    assert(st.dropped_count == rejected);
    assert(st.dropped_count > 0);
    assert(st.total_recorded == accepted);
    assert(st.total_recorded + st.dropped_count == kBurst);

    auto recent = svc.Recent();
    assert(recent.size() == 8);
    assert(recent.back().module_name == "burst_mod");
    assert(recent.back().func_name == "hot_fn");

    std::cout << "[PASS] TestBurstDropAccounting (accepted=" << accepted
              << ", dropped=" << rejected << ")\n";
}

void TestOutcomesLifecycleHooksAndFileSink() {
    const std::string mod_src = R"CPP(
#include "whisk_guest.hpp"

#pragma pack(push, 1)
struct EventRow {
    uint64_t id;
    uint64_t tag;
};
#pragma pack(pop)

static whisk::Table<EventRow> g_events("events", "pk_id");

WHISK_INIT() {
    EventRow r{1, 10};
    return g_events.Insert(r) >= 0 ? whisk::ok() : -1;
}

WHISK_UPDATE() {
    EventRow r{2, 20};
    return g_events.Insert(r) >= 0 ? whisk::ok() : -1;
}

WHISK_ON_CONNECT() {
    whisk::Reader rd(_args_ptr, _args_len);
    uint64_t sid = 0;
    if (!rd.Read(sid)) return -1;
    EventRow r{100 + sid, 30};
    return g_events.Insert(r) >= 0 ? whisk::ok() : -1;
}

WHISK_ON_DISCONNECT() {
    whisk::Reader rd(_args_ptr, _args_len);
    uint64_t sid = 0;
    if (!rd.Read(sid)) return -1;
    EventRow r{200 + sid, 40};
    return g_events.Insert(r) >= 0 ? whisk::ok() : -1;
}

WHISK_TICK() {
    whisk::Reader rd(_args_ptr, _args_len);
    uint64_t dt_ms = 0;
    if (!rd.Read(dt_ms)) return -1;
    EventRow r{300 + dt_ms, 50};
    return g_events.Insert(r) >= 0 ? whisk::ok() : -1;
}

WHISK_FUNC(ok_write) {
    whisk::Reader rd(_args_ptr, _args_len);
    uint64_t id = 0;
    if (!rd.Read(id)) return -1;
    EventRow r{id, 99};
    return g_events.Insert(r) >= 0 ? whisk::ok() : -1;
}

WHISK_FUNC(fail_rc) {
    return -42;
}

WHISK_FUNC(do_trap) {
    __builtin_trap();
    return 0;
}

WHISK_FUNC(do_timeout) {
    volatile uint64_t spin = 0;
    while (true) {
        spin = spin + 1;
    }
    return 0;
}
)CPP";

    auto wasm_res = test_util::CompileWasmFromSource(mod_src, "run_log_mod");
    assert(wasm_res.has_value());

    const auto log_file = MakeTempPath("runs.jsonl");
    std::error_code ec;
    std::filesystem::remove(log_file, ec);

    {
        WasmConfig wcfg;
        wcfg.max_exec_ms = 50;
        auto eng_res = Engine::Open(EngineOptions{
            .durability = DurabilityMode::Ephemeral,
            .wasm_config = wcfg,
            .run_log_enabled = true,
            .run_log_ring_capacity = 256,
            .run_log_file = log_file.string(),
        });
        assert(eng_res.has_value());
        auto& eng = **eng_res;

        auto tid = eng.CreateTable("events", {
            {"id", ColumnType::U64, false, true, false},
            {"tag", ColumnType::U64, false, false, false},
        });
        assert(tid.has_value());

        // 1. Publish -> runs __init__
        auto pub1 = eng.PublishModule("app", *wasm_res);
        assert(pub1.has_value());

        // 2. Republish -> runs __update__
        auto pub2 = eng.PublishModule("app", *wasm_res);
        assert(pub2.has_value());

        // 3. Lifecycle hooks: __on_connect__, __tick__, __on_disconnect__
        eng.OnSessionOpened(7);
        auto tick_res = eng.RunScheduledTick("app", 16);
        assert(tick_res.has_value());
        eng.OnSessionClosed(7);

        // 4. Success call with write -> committed_lsn > 0
        std::vector<uint8_t> args;
        WbinWriter(args).WriteU64(501);
        auto ok_res = eng.CallWhisk("app", "ok_write", args, 42);
        assert(ok_res.has_value());

        // 5. Failed call (guest error return) -> Failed + WasmError + committed_lsn == 0
        auto fail_res = eng.CallWhisk("app", "fail_rc", {}, 42);
        assert(!fail_res.has_value());
        assert(fail_res.error().Code() == ErrorCode::WasmError);

        // 6. Terminated call (WASM trap) -> Terminated + WasmTrap + committed_lsn == 0
        auto trap_res = eng.CallWhisk("app", "do_trap", {}, 42);
        assert(!trap_res.has_value());
        assert(trap_res.error().Code() == ErrorCode::WasmTrap);

        // 7. Terminated call (epoch timeout) -> Terminated + Timeout + exec_us > 0
        auto timeout_res = eng.CallWhisk("app", "do_timeout", {}, 42);
        assert(!timeout_res.has_value());
        assert(timeout_res.error().Code() == ErrorCode::Timeout);

        auto runs = eng.GetRunLogs("app");
        assert(runs.size() == 9);

        // Verify __init__
        assert(runs[0].trigger == RunTriggerKind::Init);
        assert(runs[0].func_name == "__init__");
        assert(runs[0].outcome == RunOutcome::Success);
        assert(runs[0].error_code == ErrorCode::Ok);
        assert(runs[0].committed_lsn > 0);
        assert(runs[0].timestamp_us > 0);

        // Verify __update__
        assert(runs[1].trigger == RunTriggerKind::Update);
        assert(runs[1].func_name == "__update__");
        assert(runs[1].outcome == RunOutcome::Success);
        assert(runs[1].committed_lsn > runs[0].committed_lsn);

        // Verify __on_connect__
        assert(runs[2].trigger == RunTriggerKind::OnConnect);
        assert(runs[2].func_name == "__on_connect__");
        assert(runs[2].session_id == 7);
        assert(runs[2].outcome == RunOutcome::Success);
        assert(runs[2].committed_lsn > 0);

        // Verify __tick__
        assert(runs[3].trigger == RunTriggerKind::Tick);
        assert(runs[3].func_name == "__tick__");
        assert(runs[3].outcome == RunOutcome::Success);
        assert(runs[3].committed_lsn > 0);

        // Verify __on_disconnect__
        assert(runs[4].trigger == RunTriggerKind::OnDisconnect);
        assert(runs[4].func_name == "__on_disconnect__");
        assert(runs[4].session_id == 7);
        assert(runs[4].outcome == RunOutcome::Success);
        assert(runs[4].committed_lsn > 0);

        // Verify ok_write
        assert(runs[5].trigger == RunTriggerKind::Call);
        assert(runs[5].func_name == "ok_write");
        assert(runs[5].outcome == RunOutcome::Success);
        assert(runs[5].error_code == ErrorCode::Ok);
        assert(runs[5].session_id == 42);
        assert(runs[5].committed_lsn > 0);

        // Verify fail_rc
        assert(runs[6].trigger == RunTriggerKind::Call);
        assert(runs[6].func_name == "fail_rc");
        assert(runs[6].outcome == RunOutcome::Failed);
        assert(runs[6].error_code == ErrorCode::WasmError);
        assert(runs[6].session_id == 42);
        assert(runs[6].committed_lsn == 0);

        // Verify do_trap
        assert(runs[7].trigger == RunTriggerKind::Call);
        assert(runs[7].func_name == "do_trap");
        assert(runs[7].outcome == RunOutcome::Terminated);
        assert(runs[7].error_code == ErrorCode::WasmTrap);
        assert(runs[7].session_id == 42);
        assert(runs[7].committed_lsn == 0);

        // Verify do_timeout
        assert(runs[8].trigger == RunTriggerKind::Call);
        assert(runs[8].func_name == "do_timeout");
        assert(runs[8].outcome == RunOutcome::Terminated);
        assert(runs[8].error_code == ErrorCode::Timeout);
        assert(runs[8].exec_us >= 10'000);
        assert(runs[8].committed_lsn == 0);

        // Verify limit filtering
        auto last3 = eng.GetRunLogs("app", 3);
        assert(last3.size() == 3);
        assert(last3[0].func_name == "fail_rc");
        assert(last3[1].func_name == "do_trap");
        assert(last3[2].func_name == "do_timeout");

        // Verify non-matching module returns empty
        assert(eng.GetRunLogs("other_mod").empty());
    }

    // Verify optional JSONL file sink persisted all 9 runs
    std::ifstream ifs(log_file);
    assert(ifs.is_open());
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty()) lines.push_back(line);
    }
    assert(lines.size() == 9);
    assert(lines[0].find("\"func\":\"__init__\"") != std::string::npos);
    assert(lines[0].find("\"outcome\":\"Success\"") != std::string::npos);
    assert(lines[6].find("\"func\":\"fail_rc\"") != std::string::npos);
    assert(lines[6].find("\"outcome\":\"Failed\"") != std::string::npos);
    assert(lines[7].find("\"func\":\"do_trap\"") != std::string::npos);
    assert(lines[7].find("\"outcome\":\"Terminated\"") != std::string::npos);
    assert(lines[8].find("\"error_code\":\"Timeout\"") != std::string::npos);

    std::filesystem::remove(log_file, ec);
    std::cout << "[PASS] TestOutcomesLifecycleHooksAndFileSink\n";
}

void TestWireProtocolE2E() {
    const std::string mod_src = R"CPP(
#include "whisk_guest.hpp"

WHISK_FUNC(ping) {
    return whisk::ok();
}

WHISK_FUNC(fail_fn) {
    return -7;
}
)CPP";

    auto wasm_res = test_util::CompileWasmFromSource(mod_src, "run_log_wire_mod");
    assert(wasm_res.has_value());

    // 1. Enabled server
    {
        auto eng_res = Engine::Open(EngineOptions{
            .durability = DurabilityMode::Ephemeral,
            .run_log_enabled = true,
            .run_log_ring_capacity = 128,
        });
        assert(eng_res.has_value());
        Server srv("127.0.0.1", 0, **eng_res);
        assert(srv.Start().has_value());

        WhiskClient cli;
        assert(cli.Connect("127.0.0.1", srv.Port()).has_value());
        assert(cli.PublishModule("wiremod", *wasm_res).has_value());
        assert(cli.CallWhisk("wiremod", "ping").has_value());
        auto fr = cli.CallWhisk("wiremod", "fail_fn");
        assert(!fr.has_value());

        auto reply_res = cli.GetRunLogs("wiremod", 10);
        assert(reply_res.has_value());
        assert(reply_res->enabled);
        assert(reply_res->dropped_count == 0);
        assert(reply_res->entries.size() == 2);
        assert(reply_res->entries[0].module_name == "wiremod");
        assert(reply_res->entries[0].func_name == "ping");
        assert(reply_res->entries[0].outcome == RunOutcome::Success);
        assert(reply_res->entries[0].session_id != 0);
        assert(reply_res->entries[1].func_name == "fail_fn");
        assert(reply_res->entries[1].outcome == RunOutcome::Failed);
        assert(reply_res->entries[1].error_code == ErrorCode::WasmError);

        cli.Close();
        srv.Stop();
    }

    // 2. Disabled server returns enabled=false and empty list
    {
        auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
        assert(eng_res.has_value());
        Server srv("127.0.0.1", 0, **eng_res);
        assert(srv.Start().has_value());

        WhiskClient cli;
        assert(cli.Connect("127.0.0.1", srv.Port()).has_value());
        auto reply_res = cli.GetRunLogs("", 10);
        assert(reply_res.has_value());
        assert(!reply_res->enabled);
        assert(reply_res->entries.empty());

        cli.Close();
        srv.Stop();
    }

    std::cout << "[PASS] TestWireProtocolE2E\n";
}

} // namespace

int main() {
    TestDisabledByDefaultAndNoThreadSpawned();
    TestConfigParsing();
    TestBurstDropAccounting();
    TestOutcomesLifecycleHooksAndFileSink();
    TestWireProtocolE2E();
    std::cout << "All RunLogService tests passed!\n";
    return 0;
}
