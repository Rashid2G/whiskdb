#include "client/whisk_client.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "network/server.hpp"
#include "store/wbin.hpp"
#include "wasm_test_helper.hpp"

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace database;

namespace {

std::optional<std::filesystem::path> FindSiblingBinary(const char* name) {
    std::error_code ec;
    auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec) return std::nullopt;
    auto p = self.parent_path() / name;
    if (std::filesystem::exists(p, ec)) return p;
    auto p2 = self.parent_path().parent_path() / name;
    if (std::filesystem::exists(p2, ec)) return p2;
    return std::nullopt;
}

struct CmdOutput {
    int exit_code{-1};
    std::string stdout_str;
};

CmdOutput RunCliWithEnv(const std::filesystem::path& bin,
                        const std::vector<std::string>& args,
                        std::optional<std::pair<std::string, std::string>> env_var = std::nullopt) {
    int pipefd[2]{-1, -1};
    assert(::pipe(pipefd) == 0);

    pid_t pid = ::fork();
    assert(pid >= 0);
    if (pid == 0) {
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[1]);
        if (env_var) {
            ::setenv(env_var->first.c_str(), env_var->second.c_str(), 1);
        }

        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        std::string bin_s = bin.string();
        argv.push_back(bin_s.data());
        std::vector<std::string> copy = args;
        for (auto& a : copy) argv.push_back(a.data());
        argv.push_back(nullptr);
        ::execv(bin_s.c_str(), argv.data());
        ::_exit(127);
    }

    ::close(pipefd[1]);
    std::string out;
    char buf[4096];
    ssize_t n = 0;
    while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
    }
    ::close(pipefd[0]);

    int status = 0;
    assert(::waitpid(pid, &status, 0) == pid);
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return CmdOutput{code, std::move(out)};
}

std::vector<uint8_t> EncodeU64Arg(uint64_t v) {
    std::vector<uint8_t> b(8);
    std::memcpy(b.data(), &v, 8);
    return b;
}

std::vector<uint8_t> EncodeU32Arg(uint32_t v) {
    std::vector<uint8_t> b(4);
    std::memcpy(b.data(), &v, 4);
    return b;
}

uint64_t DecodeU64Res(std::span<const uint8_t> bytes) {
    assert(bytes.size() == 8);
    uint64_t v = 0;
    std::memcpy(&v, bytes.data(), 8);
    return v;
}

void TestConfigAndAdminAuth() {
    auto cfg = Config::FromString(R"(
[config]
host = "127.0.0.1"
port = 9091
admin_token = "top-secret"
)");
    assert(cfg.IsValid());
    assert(cfg.AdminToken() == "top-secret");

    const std::string kNoopSrc = R"cpp(
#include "whisk_guest.hpp"
WHISK_FUNC(ping_mod) { return whisk::ok(uint64_t{7}); }
)cpp";
    auto wasm_res = test_util::CompileWasmFromSource(kNoopSrc, "auth_noop");
    assert(wasm_res.has_value());

    // 1. Protected server
    {
        auto eng_res = Engine::Open(EngineOptions{
            .durability = DurabilityMode::Ephemeral,
            .admin_token = "top-secret",
        });
        assert(eng_res.has_value());
        Server srv("127.0.0.1", 0, **eng_res);
        assert(srv.Start().has_value());
        const uint16_t port = srv.Port();

        WhiskClient unauth;
        WhiskClient wrong;
        WhiskClient admin;
        assert(unauth.Connect("127.0.0.1", port).has_value());
        assert(wrong.Connect("127.0.0.1", port).has_value());
        assert(admin.Connect("127.0.0.1", port).has_value());

        // Non-admin operations work without authentication
        auto tbl = unauth.CreateTable("items", {
            {"id", ColumnType::U64, false, true, false},
            {"name", ColumnType::String, false, false, false},
        });
        assert(tbl.has_value());
        assert(unauth.ExecuteSql("INSERT INTO items VALUES (1, 'ok');").has_value());

        // Admin/destructive operations fail with AccessDenied when unauthenticated
        auto drop_r = unauth.DropTable(tbl->id);
        assert(!drop_r.has_value() && drop_r.error().Code() == ErrorCode::AccessDenied);

        auto snap_r = unauth.Snapshot();
        assert(!snap_r.has_value() && snap_r.error().Code() == ErrorCode::AccessDenied);

        auto pub_r = unauth.PublishModule("m", *wasm_res);
        assert(!pub_r.has_value() && pub_r.error().Code() == ErrorCode::AccessDenied);

        auto del_r = unauth.DeleteModule("m");
        assert(!del_r.has_value() && del_r.error().Code() == ErrorCode::AccessDenied);

        auto sql_drop = unauth.ExecuteSql("DROP TABLE items;");
        assert(!sql_drop.has_value() && sql_drop.error().Code() == ErrorCode::AccessDenied);

        // Multi-statement SQL batch containing DROP TABLE must fail atomically before executing INSERT
        auto sql_batch = unauth.ExecuteSql("INSERT INTO items VALUES (2, 'blocked'); DROP TABLE items;");
        assert(!sql_batch.has_value() && sql_batch.error().Code() == ErrorCode::AccessDenied);
        auto scan_after = unauth.TableScan(tbl->id);
        assert(scan_after.has_value() && scan_after->row_count == 1);

        // Wrong token rejected
        auto bad_auth = wrong.Authenticate("wrong-token");
        assert(!bad_auth.has_value() && bad_auth.error().Code() == ErrorCode::AccessDenied);
        auto bad_pub = wrong.PublishModule("m", *wasm_res);
        assert(!bad_pub.has_value() && bad_pub.error().Code() == ErrorCode::AccessDenied);

        // Valid admin token succeeds
        assert(admin.Authenticate("top-secret").has_value());
        assert(admin.PublishModule("m", *wasm_res).has_value());
        assert(admin.Snapshot().has_value());
        assert(admin.DeleteModule("m").has_value());
        assert(admin.ExecuteSql("DROP TABLE items;").has_value());

        unauth.Close();
        wrong.Close();
        admin.Close();
        srv.Stop();
    }

    // 2. Open server (empty admin_token -> backwards compatible open access)
    {
        auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
        assert(eng_res.has_value());
        Server srv("127.0.0.1", 0, **eng_res);
        assert(srv.Start().has_value());

        WhiskClient cli;
        assert(cli.Connect("127.0.0.1", srv.Port()).has_value());
        assert(cli.Authenticate("ignored-when-open").has_value());
        auto tbl = cli.CreateTable("open_tbl", {{"id", ColumnType::U64, false, true, false}});
        assert(tbl.has_value());
        assert(cli.PublishModule("m", *wasm_res).has_value());
        assert(cli.DeleteModule("m").has_value());
        assert(cli.Snapshot().has_value());
        assert(cli.DropTable(tbl->id).has_value());

        cli.Close();
        srv.Stop();
    }
}

void TestCallerIdAndConnectionHooks() {
    const std::string kSrc = R"cpp(
#include "whisk_guest.hpp"

#pragma pack(push, 1)
struct SessionRow {
    uint64_t id;
    uint32_t active;
};
#pragma pack(pop)

WHISK_TABLE(g_sessions, "sessions", SessionRow,
            WHISK_PK(SessionRow, id),
            WHISK_COL(SessionRow, active));

WHISK_INIT() {
    if (g_sessions.ensure_exists() < 0) return whisk::err("create sessions failed");
    return whisk::ok();
}

WHISK_ON_CONNECT() {
    const uint64_t sid = whisk::CallerId();
    SessionRow r{sid, 1U};
    if (g_sessions.insert(r) < 0) return whisk::err("insert session failed");
    return whisk::ok();
}

WHISK_ON_DISCONNECT() {
    const uint64_t sid = whisk::CallerId();
    (void)g_sessions.erase(sid);
    return whisk::ok();
}

WHISK_FUNC(who_am_i) {
    return whisk::ok(whisk::CallerId());
}
)cpp";

    auto wasm = test_util::CompileWasmFromSource(kSrc, "caller_hooks");
    assert(wasm.has_value());

    auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
    assert(eng_res.has_value());
    assert((*eng_res)->PublishModule("conn_mod", *wasm).has_value());

    // Embedded calls receive caller_id == 0
    auto emb_id = (*eng_res)->CallWhisk("conn_mod", "who_am_i");
    assert(emb_id.has_value());
    assert(DecodeU64Res(*emb_id) == 0ULL);

    Server srv("127.0.0.1", 0, **eng_res);
    assert(srv.Start().has_value());
    const uint16_t port = srv.Port();

    WhiskClient sub;
    assert(sub.Connect("127.0.0.1", port).has_value());
    auto sub_res = sub.SubscribeByName("sessions", true);
    assert(sub_res.has_value());
    auto snap = sub.ReadPush();
    assert(snap.has_value() && snap->event_type == PushEventType::TableSnapshot);

    WhiskClient c1;
    WhiskClient c2;
    assert(c1.Connect("127.0.0.1", port).has_value());
    assert(c2.Connect("127.0.0.1", port).has_value());

    auto id1_res = c1.CallWhisk("conn_mod", "who_am_i");
    auto id2_res = c2.CallWhisk("conn_mod", "who_am_i");
    assert(id1_res.has_value() && id2_res.has_value());
    const uint64_t id1 = DecodeU64Res(*id1_res);
    const uint64_t id2 = DecodeU64Res(*id2_res);
    assert(id1 != 0 && id2 != 0 && id1 != id2);

    // Both sessions recorded by __on_connect__
    auto r1 = c1.RowGet(sub_res->table_id, id1);
    auto r2 = c1.RowGet(sub_res->table_id, id2);
    assert(r1.has_value() && r1->has_value());
    assert(r2.has_value() && r2->has_value());

    // Drain insert deltas before closing c1
    auto d_c1 = sub.ReadPush();
    auto d_c2 = sub.ReadPush();
    assert(d_c1.has_value() && d_c1->event_type == PushEventType::TableDelta);
    assert(d_c2.has_value() && d_c2->event_type == PushEventType::TableDelta);

    c1.Close();
    auto del_push = sub.ReadPush();
    assert(del_push.has_value() && del_push->event_type == PushEventType::TableDelta);
    {
        WbinReader rd(del_push->payload);
        bool trunc = false;
        uint32_t ins_cnt = 0, del_cnt = 0;
        std::span<const uint8_t> ins_b, del_b;
        assert(rd.ReadBool(trunc) && !trunc);
        assert(rd.ReadU32(ins_cnt) && ins_cnt == 0);
        assert(rd.ReadBytesSpan(ins_b));
        assert(rd.ReadU32(del_cnt) && del_cnt == 1);
        assert(rd.ReadBytesSpan(del_b) && del_b.size() >= 8);
        uint64_t deleted_sid = 0;
        std::memcpy(&deleted_sid, del_b.data(), 8);
        assert(deleted_sid == id1);
    }

    auto after_disc = c2.RowGet(sub_res->table_id, id1);
    assert(after_disc.has_value() && !after_disc->has_value());

    c2.Close();
    sub.Close();
    srv.Stop();
}

void TestModuleLogsRingBuffer() {
    const std::string kSrc = R"cpp(
#include "whisk_guest.hpp"

WHISK_FUNC(emit_levels) {
    whisk::LogTrace("msg trace");
    whisk::LogDebug("msg debug");
    whisk::LogInfo("msg info");
    whisk::LogWarn("msg warn");
    whisk::LogError("msg error");
    return whisk::ok();
}

WHISK_FUNC(emit_bulk) {
    whisk::Reader r(_args_ptr, _args_len);
    uint32_t count = 0;
    if (!r.Read(count)) return whisk::err("expected count");
    for (uint32_t i = 0; i < count; ++i) {
        char buf[32]{};
        buf[0] = 'e'; buf[1] = '_';
        uint32_t v = i;
        char rev[16]{};
        int n = 0;
        if (v == 0) rev[n++] = '0';
        while (v > 0) { rev[n++] = static_cast<char>('0' + (v % 10)); v /= 10; }
        int pos = 2;
        for (int k = n - 1; k >= 0; --k) buf[pos++] = rev[k];
        buf[pos] = '\0';
        whisk::LogInfo(buf);
    }
    return whisk::ok();
}

WHISK_FUNC(log_then_trap) {
    whisk::LogWarn("before trap");
    __builtin_trap();
}
)cpp";

    auto wasm = test_util::CompileWasmFromSource(kSrc, "logs_mod");
    assert(wasm.has_value());

    auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
    assert(eng_res.has_value());
    Engine& eng = **eng_res;
    assert(eng.PublishModule("logs_mod", *wasm).has_value());

    assert(eng.CallWhisk("logs_mod", "emit_levels").has_value());
    auto logs5 = eng.GetModuleLogs("logs_mod");
    assert(logs5.has_value() && logs5->size() == 5);
    assert((*logs5)[0].level == 0 && (*logs5)[0].message == "msg trace");
    assert((*logs5)[1].level == 1 && (*logs5)[1].message == "msg debug");
    assert((*logs5)[2].level == 2 && (*logs5)[2].message == "msg info");
    assert((*logs5)[3].level == 3 && (*logs5)[3].message == "msg warn");
    assert((*logs5)[4].level == 4 && (*logs5)[4].message == "msg error");
    assert((*logs5)[0].timestamp_ms > 0);

    // Emit 1050 more entries -> ring buffer retains last 1000 (e_50 .. e_1049)
    assert(eng.CallWhisk("logs_mod", "emit_bulk", EncodeU32Arg(1050)).has_value());
    auto all_logs = eng.GetModuleLogs("logs_mod");
    assert(all_logs.has_value() && all_logs->size() == 1000);
    assert(all_logs->front().message == "e_50");
    assert(all_logs->back().message == "e_1049");

    auto tail3 = eng.GetModuleLogs("logs_mod", 3);
    assert(tail3.has_value() && tail3->size() == 3);
    assert((*tail3)[0].message == "e_1047");
    assert((*tail3)[2].message == "e_1049");

    // Trap preserves log buffer across re-instantiation
    auto trap_res = eng.CallWhisk("logs_mod", "log_then_trap");
    assert(!trap_res.has_value() && trap_res.error().Code() == ErrorCode::WasmTrap);
    auto after_trap = eng.GetModuleLogs("logs_mod", 1);
    assert(after_trap.has_value() && after_trap->size() == 1 && (*after_trap)[0].message == "before trap");

    // Also verify wire opcode WhiskLogs over Server + WhiskClient
    Server srv("127.0.0.1", 0, eng);
    assert(srv.Start().has_value());
    WhiskClient cli;
    assert(cli.Connect("127.0.0.1", srv.Port()).has_value());
    auto wire_logs = cli.GetModuleLogs("logs_mod", 2);
    assert(wire_logs.has_value() && wire_logs->size() == 2);
    assert((*wire_logs)[0].message == "e_1049");
    assert((*wire_logs)[1].message == "before trap");
    cli.Close();
    srv.Stop();
}

void TestStatsMemoryBreakdown() {
    auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
    assert(eng_res.has_value());
    Engine& eng = **eng_res;

    auto st0 = eng.Stats();
    assert(st0.allocated_pages == 0);
    assert(st0.page_bytes == 0);
    assert(st0.blob_bytes == 0);
    assert(st0.wasm_memory_bytes == 0);
    assert(st0.wasm_code_bytes == 0);

    auto tid = eng.CreateTable("big_rows", {
        {"id", ColumnType::U64, false, true, false},
        {"body", ColumnType::String, false, false, false},
    });
    assert(tid.has_value());

    std::string big(2048, 'Z');
    std::vector<uint8_t> row_wbin;
    WbinWriter w(row_wbin);
    w.WriteU64(1);
    w.WriteString(big);
    assert(eng.InsertRow(*tid, row_wbin).has_value());

    auto st1 = eng.Stats();
    assert(st1.allocated_pages >= 1);
    assert(st1.page_bytes == st1.allocated_pages * 65536ULL);
    assert(st1.blob_bytes >= 2048ULL);

    assert(eng.ClearTable(*tid).has_value());
    auto st2 = eng.Stats();
    assert(st2.blob_bytes == 0);

    const std::string kSrc = R"cpp(
#include "whisk_guest.hpp"
WHISK_FUNC(noop) { return whisk::ok(); }
)cpp";
    auto wasm = test_util::CompileWasmFromSource(kSrc, "mem_stats_mod");
    assert(wasm.has_value());
    assert(eng.PublishModule("mem_stats_mod", *wasm).has_value());

    auto st3 = eng.Stats();
    assert(st3.wasm_code_bytes == wasm->size());
    assert(st3.wasm_memory_bytes >= 65536ULL);

    Server srv("127.0.0.1", 0, eng);
    assert(srv.Start().has_value());
    WhiskClient cli;
    assert(cli.Connect("127.0.0.1", srv.Port()).has_value());
    auto wire_st = cli.Stats();
    assert(wire_st.has_value());
    assert(wire_st->allocated_pages == st3.allocated_pages);
    assert(wire_st->page_bytes == st3.page_bytes);
    assert(wire_st->blob_bytes == st3.blob_bytes);
    assert(wire_st->wasm_memory_bytes == st3.wasm_memory_bytes);
    assert(wire_st->wasm_code_bytes == st3.wasm_code_bytes);
    cli.Close();
    srv.Stop();
}

void TestScheduledTickHook() {
    const std::string kSrc = R"cpp(
#include "whisk_guest.hpp"

#pragma pack(push, 1)
struct TickState {
    uint64_t id;
    uint64_t count;
    uint64_t last_dt;
};
#pragma pack(pop)

WHISK_TABLE(g_ticks, "ticks", TickState,
            WHISK_PK(TickState, id),
            WHISK_COL(TickState, count),
            WHISK_COL(TickState, last_dt));

WHISK_INIT() {
    if (g_ticks.ensure_exists() < 0) return whisk::err("create ticks failed");
    TickState s{1ULL, 0ULL, 0ULL};
    if (g_ticks.insert(s) < 0) return whisk::err("seed tick failed");
    return whisk::ok();
}

WHISK_TICK() {
    whisk::Reader r(_args_ptr, _args_len);
    uint64_t dt = 0;
    (void)r.Read(dt);
    auto found = g_ticks.find(uint64_t{1});
    if (!found) return whisk::err("tick state missing");
    TickState s = *found;
    s.count += 1;
    s.last_dt = dt;
    if (g_ticks.update(s) < 0) return whisk::err("tick update failed");
    return whisk::ok();
}

WHISK_FUNC(start_tick) {
    whisk::Reader r(_args_ptr, _args_len);
    uint64_t ms = 20;
    if (!r.Eof() && !r.Read(ms)) return whisk::err("expected u64 ms");
    if (whisk::ScheduleTick(ms) < 0) return whisk::err("schedule failed");
    return whisk::ok();
}

WHISK_FUNC(stop_tick) {
    if (whisk::ScheduleTick(0) < 0) return whisk::err("unschedule failed");
    return whisk::ok();
}

WHISK_FUNC(fail_after_schedule) {
    (void)whisk::ScheduleTick(15);
    return whisk::err("intentional rollback");
}

WHISK_FUNC(get_count) {
    auto found = g_ticks.find(uint64_t{1});
    return found ? whisk::ok(found->count) : whisk::err("missing");
}
)cpp";

    auto wasm = test_util::CompileWasmFromSource(kSrc, "tick_mod");
    assert(wasm.has_value());

    auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
    assert(eng_res.has_value());
    Engine& eng = **eng_res;
    assert(eng.PublishModule("tick_mod", *wasm).has_value());

    // Rolled-back transaction must NOT commit ScheduleTick
    auto fail_r = eng.CallWhisk("tick_mod", "fail_after_schedule");
    assert(!fail_r.has_value());
    assert(eng.ModuleTickIntervalMs("tick_mod") == 0);

    Server srv("127.0.0.1", 0, eng);
    assert(srv.Start().has_value());

    WhiskClient cli;
    WhiskClient sub;
    assert(cli.Connect("127.0.0.1", srv.Port()).has_value());
    assert(sub.Connect("127.0.0.1", srv.Port()).has_value());

    auto sub_res = sub.SubscribeByName("ticks", true);
    assert(sub_res.has_value());
    auto snap = sub.ReadPush();
    assert(snap.has_value() && snap->event_type == PushEventType::TableSnapshot);

    assert(cli.CallWhisk("tick_mod", "start_tick", EncodeU64Arg(20)).has_value());

    // Expect autonomous tick TableDeltas without external calls
    int deltas = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (deltas < 3 && std::chrono::steady_clock::now() < deadline) {
        auto push = sub.ReadPush();
        assert(push.has_value());
        if (push->event_type == PushEventType::TableDelta) {
            ++deltas;
        }
    }
    assert(deltas >= 3);

    assert(cli.CallWhisk("tick_mod", "stop_tick").has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    auto c1 = DecodeU64Res(*cli.CallWhisk("tick_mod", "get_count"));
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    auto c2 = DecodeU64Res(*cli.CallWhisk("tick_mod", "get_count"));
    assert(c2 == c1 && c1 >= 3);

    // Re-enable and then delete module while timer is active to verify clean cancellation
    assert(cli.CallWhisk("tick_mod", "start_tick", EncodeU64Arg(20)).has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    assert(cli.DeleteModule("tick_mod").has_value());

    sub.Close();
    cli.Close();
    srv.Stop();
}

void TestCliLogsHelpAuthAndCodegen() {
    auto bin_opt = FindSiblingBinary("whisk");
    if (!bin_opt.has_value()) {
        std::cout << "[SKIP] whisk binary not found next to test binary; skipping CLI tests.\n";
        return;
    }
    const auto& whisk_bin = *bin_opt;

    // 1. Per-subcommand --help checks (must differ from global usage banner)
    const std::vector<std::string> subcmds = {
        "init", "build", "test", "deploy", "repl", "sql", "tables", "schema", "scan",
        "subscribe", "publish", "modules", "list", "delete-module", "delete",
        "call", "logs", "generate", "ping", "stats", "snapshot"
    };
    for (const auto& sc : subcmds) {
        auto hr = RunCliWithEnv(whisk_bin, {sc, "--help"});
        assert(hr.exit_code == 0);
        assert(hr.stdout_str.find("usage: whisk ") != std::string::npos);
        assert(hr.stdout_str.find("Local module development") == std::string::npos);
    }

    // 2. Compile test module with WHISK_EXPORT_META + logging
    const std::string kMetaSrc = R"cpp(
#include "whisk_guest.hpp"

struct Widget {
    uint64_t id;
    whisk::Str name;
    int64_t qty;
};

WHISK_TABLE(g_widgets, "widgets", Widget,
            WHISK_PK_AUTO(Widget, id),
            WHISK_COL(Widget, name),
            WHISK_COL(Widget, qty));

WHISK_INIT() {
    if (g_widgets.ensure_exists() < 0) return whisk::err("init failed");
    whisk::LogInfo("widget module initialized");
    return whisk::ok();
}

WHISK_FUNC(add_widget) {
    whisk::Reader args(_args_ptr, _args_len);
    whisk::Str name;
    int64_t qty = 0;
    if (!args.ReadAll(name, qty)) return whisk::err("bad args");
    Widget w{0, name, qty};
    if (g_widgets.insert(w) < 0) return whisk::err("insert failed");
    whisk::LogDebug("widget added");
    return whisk::ok(w.id);
}

WHISK_EXPORT_META(
    whisk::fn_meta<uint64_t>("add_widget", whisk::args(
        whisk::arg<whisk::Str>("name"),
        whisk::arg<int64_t>("qty")))
)
)cpp";
    auto wasm = test_util::CompileWasmFromSource(kMetaSrc, "cli_meta_mod");
    assert(wasm.has_value());

    const auto tmp_dir = std::filesystem::temp_directory_path() / "whiskdb_v2_cli_v020_test";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);
    const auto wasm_path = tmp_dir / "widget_mod.wasm";
    {
        std::ofstream ofs(wasm_path, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(wasm->data()), static_cast<std::streamsize>(wasm->size()));
    }

    auto eng_res = Engine::Open(EngineOptions{
        .durability = DurabilityMode::Ephemeral,
        .admin_token = "cli-secret",
    });
    assert(eng_res.has_value());
    Server srv("127.0.0.1", 0, **eng_res);
    assert(srv.Start().has_value());
    const std::string port_s = std::to_string(srv.Port());

    // Without token -> admin op fails
    {
        auto r_noauth = RunCliWithEnv(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "snapshot"});
        assert(r_noauth.exit_code != 0);
        assert(r_noauth.stdout_str.find("Admin") != std::string::npos ||
               r_noauth.stdout_str.find("AccessDenied") != std::string::npos);
    }

    // With --token -> publish + snapshot succeed
    {
        auto r_pub = RunCliWithEnv(whisk_bin, {"--host", "127.0.0.1", "--port", port_s,
                                               "--token", "cli-secret", "--json",
                                               "publish", "widget_mod", wasm_path.string()});
        assert(r_pub.exit_code == 0);
        assert(r_pub.stdout_str.find("widget_mod") != std::string::npos);

        auto r_call = RunCliWithEnv(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json",
                                                "call", "widget_mod", "add_widget", R"({"name":"bolt","qty":9})"});
        assert(r_call.exit_code == 0);

        auto r_snap = RunCliWithEnv(whisk_bin, {"--host", "127.0.0.1", "--port", port_s,
                                                "--token", "cli-secret", "snapshot"});
        assert(r_snap.exit_code == 0);
    }

    // WHISK_TOKEN env var + stats memory breakdown + logs + generate ts
    {
        const auto env = std::make_pair(std::string("WHISK_TOKEN"), std::string("cli-secret"));

        auto r_stats = RunCliWithEnv(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json", "stats"}, env);
        assert(r_stats.exit_code == 0);
        assert(r_stats.stdout_str.find("allocated_pages") != std::string::npos);
        assert(r_stats.stdout_str.find("page_bytes") != std::string::npos);
        assert(r_stats.stdout_str.find("wasm_memory_bytes") != std::string::npos);
        assert(r_stats.stdout_str.find("wasm_code_bytes") != std::string::npos);

        auto r_logs = RunCliWithEnv(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json",
                                                "logs", "widget_mod", "--limit", "5"});
        assert(r_logs.exit_code == 0);
        assert(r_logs.stdout_str.find("widget module initialized") != std::string::npos);
        assert(r_logs.stdout_str.find("widget added") != std::string::npos);

        const auto gen_path = tmp_dir / "generated.ts";
        auto r_gen = RunCliWithEnv(whisk_bin, {"--host", "127.0.0.1", "--port", port_s,
                                               "generate", "ts", "--out", gen_path.string(),
                                               "--client-import", "./whiskdb_client.ts"});
        assert(r_gen.exit_code == 0);
        assert(std::filesystem::exists(gen_path));

        std::ifstream ifs(gen_path);
        std::string gen_code((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        assert(gen_code.find("GeneratedWhiskClient") != std::string::npos);
        assert(gen_code.find("WidgetsRow") != std::string::npos);
        assert(gen_code.find("WidgetModModule") != std::string::npos);
        assert(gen_code.find("async add_widget(name: string, qty: bigint | number): Promise<bigint>") != std::string::npos);
    }

    srv.Stop();
    std::filesystem::remove_all(tmp_dir);
}

} // namespace

int main() {
    TestConfigAndAdminAuth();
    TestCallerIdAndConnectionHooks();
    TestModuleLogsRingBuffer();
    TestStatsMemoryBreakdown();
    TestScheduledTickHook();
    TestCliLogsHelpAuthAndCodegen();
    std::cout << "All test_v020_enhancements tests passed!\n";
    return 0;
}
