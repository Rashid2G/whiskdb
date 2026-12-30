#include "cli/dev_workflow.hpp"
#include "client/whisk_client.hpp"
#include "engine.hpp"
#include "network/server.hpp"
#include "network/ws_codec.hpp"
#include "store/wbin.hpp"
#include "wasm_test_helper.hpp"

#include <asio.hpp>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <sys/wait.h>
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

CmdOutput RunCli(const std::filesystem::path& bin, const std::vector<std::string>& args) {
    int pipefd[2]{-1, -1};
    assert(::pipe(pipefd) == 0);

    pid_t pid = ::fork();
    assert(pid >= 0);
    if (pid == 0) {
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[1]);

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

#ifndef WHISKDB_DISABLE_SQL
std::string EncodeHex(std::span<const uint8_t> bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}
#endif // WHISKDB_DISABLE_SQL

std::vector<uint8_t> EncodeSystemModuleWriteRow(std::string_view name, std::span<const uint8_t> wasm_bytes) {
    std::vector<uint8_t> out;
    WbinWriter w(out);
    w.WriteString(name);
    w.WriteI64(0);
    w.WriteString("");
    w.WriteI64(0);
    w.WriteU64(0);
    w.WriteU64(0);
    w.WriteU64(0);
    w.WriteU32(0);
    w.WriteString("[]");
    w.WriteString("[]");
    w.WriteString("[]");
    w.WriteBytes(wasm_bytes);
    return out;
}

struct DecodedSysRow {
    std::string name;
    int64_t version{0};
    std::string sha256;
    int64_t updated_at_us{0};
    uint64_t wasm_size{0};
    uint64_t linear_memory_bytes{0};
    uint64_t tick_interval_ms{0};
    uint32_t hook_flags{0};
    std::string exported_funcs;
    std::string test_funcs;
    std::string func_metas;
    std::vector<uint8_t> wasm_bytes;
};

DecodedSysRow DecodeSystemModuleRow(std::span<const uint8_t> bytes) {
    WbinReader r(bytes);
    DecodedSysRow row;
    std::string_view name, sha, ex, tf, fm;
    std::span<const uint8_t> wb;
    assert(r.ReadStringView(name));
    assert(r.ReadI64(row.version));
    assert(r.ReadStringView(sha));
    assert(r.ReadI64(row.updated_at_us));
    assert(r.ReadU64(row.wasm_size));
    assert(r.ReadU64(row.linear_memory_bytes));
    assert(r.ReadU64(row.tick_interval_ms));
    assert(r.ReadU32(row.hook_flags));
    assert(r.ReadStringView(ex));
    assert(r.ReadStringView(tf));
    assert(r.ReadStringView(fm));
    assert(r.ReadBytesSpan(wb));
    row.name = std::string(name);
    row.sha256 = std::string(sha);
    row.exported_funcs = std::string(ex);
    row.test_funcs = std::string(tf);
    row.func_metas = std::string(fm);
    row.wasm_bytes.assign(wb.begin(), wb.end());
    return row;
}

uint64_t DecodeU64(std::span<const uint8_t> b) {
    assert(b.size() == 8);
    uint64_t v = 0;
    std::memcpy(&v, b.data(), 8);
    return v;
}

const std::string kMathV1Src = R"cpp(
#include "whisk_guest.hpp"

WHISK_INIT() {
    whisk::LogInfo("math v1 initialized");
    return whisk::ok();
}

WHISK_FUNC(compute) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t x = 0;
    if (!args.Read(x)) return whisk::err("expected u64 x");
    return whisk::ok(x + 10ULL);
}

WHISK_EXPORT_META(
    whisk::fn_meta<uint64_t>("compute", whisk::args(
        whisk::arg<uint64_t>("x")))
)

WHISK_TEST(basic_v1) {
    WHISK_ASSERT_EQ(whisk::test::call(compute, uint64_t{5}), 0);
    WHISK_ASSERT_EQ(whisk::test::result<uint64_t>(), uint64_t{15});
    return whisk::ok();
}
)cpp";

const std::string kMathV2Src = R"cpp(
#include "whisk_guest.hpp"

WHISK_UPDATE() {
    whisk::LogInfo("math v2 upgraded");
    return whisk::ok();
}

WHISK_FUNC(compute) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t x = 0;
    if (!args.Read(x)) return whisk::err("expected u64 x");
    return whisk::ok(x * 3ULL);
}

WHISK_FUNC(version_tag) {
    return whisk::ok(uint64_t{2});
}

WHISK_EXPORT_META(
    whisk::fn_meta<uint64_t>("compute", whisk::args(
        whisk::arg<uint64_t>("x"))),
    whisk::fn_meta<uint64_t>("version_tag")
)
)cpp";

void TestWireOpcodesAndAdminAuth(const std::vector<uint8_t>& wasm_v1,
                                 const std::vector<uint8_t>& wasm_v2) {
    auto eng_res = Engine::Open(EngineOptions{
        .durability = DurabilityMode::Ephemeral,
        .admin_token = "mod-secret",
    });
    assert(eng_res.has_value());
    Server srv("127.0.0.1", 0, **eng_res);
    assert(srv.Start().has_value());

    WhiskClient guest;
    WhiskClient admin;
    assert(guest.Connect("127.0.0.1", srv.Port()).has_value());
    assert(admin.Connect("127.0.0.1", srv.Port()).has_value());
    assert(admin.Authenticate("mod-secret").has_value());

    // Unauthenticated WhiskPut rejected
    auto unauth_put = guest.PutModule("math", wasm_v1);
    assert(!unauth_put.has_value() && unauth_put.error().Code() == ErrorCode::AccessDenied);

    // update_only on missing module fails with NotFound
    auto upd_missing = admin.PutModule("math", wasm_v1, ModulePutOptions{.update_only = true});
    assert(!upd_missing.has_value() && upd_missing.error().Code() == ErrorCode::NotFound);

    // create_only succeeds -> v1
    auto created = admin.PutModule("math", wasm_v1, ModulePutOptions{.create_only = true});
    assert(created.has_value());
    assert(created->name == "math");
    assert(created->version == 1);
    assert(created->wasm_size == wasm_v1.size());
    assert(created->wasm_bytes.empty()); // return_wasm == false by default
    assert((created->hook_flags & kHookInit) != 0);
    assert((created->hook_flags & kAbiDirectPtrs) != 0);
    assert(created->exported_funcs.size() == 1 && created->exported_funcs[0] == "compute");
    assert(created->test_funcs.size() == 1 && created->test_funcs[0] == "test_basic_v1");
    assert(created->func_metas.size() == 1 && created->func_metas[0].name == "compute");

    // create_only duplicate fails with AlreadyExists
    auto dup = admin.PutModule("math", wasm_v1, ModulePutOptions{.create_only = true});
    assert(!dup.has_value() && dup.error().Code() == ErrorCode::AlreadyExists);

    // WhiskGet works for non-admin readers too (metadata-only and full binary)
    auto meta_only = guest.GetModule("math", false);
    assert(meta_only.has_value());
    assert(meta_only->version == 1);
    assert(meta_only->wasm_size == wasm_v1.size());
    assert(meta_only->wasm_bytes.empty());
    assert(meta_only->func_metas.size() == 1);

    auto full_get = guest.GetModule("math", true);
    assert(full_get.has_value());
    assert(full_get->wasm_bytes == wasm_v1);
    assert(full_get->sha256 == created->sha256);

    // Optimistic concurrency: wrong expected_version fails with AlreadyExists
    auto bad_ver = admin.PutModule("math", wasm_v2, ModulePutOptions{.expected_version = 99});
    assert(!bad_ver.has_value() && bad_ver.error().Code() == ErrorCode::AlreadyExists);

    // Correct expected_version + return_wasm succeeds -> v2
    auto updated = admin.PutModule("math", wasm_v2, ModulePutOptions{
        .update_only = true,
        .expected_version = 1,
        .return_wasm = true,
    });
    assert(updated.has_value());
    assert(updated->version == 2);
    assert(updated->wasm_bytes == wasm_v2);
    assert((updated->hook_flags & kHookUpdate) != 0);
    assert(updated->exported_funcs.size() == 2);
    assert(updated->func_metas.size() == 2);

    // Verify upgraded module executes v2 logic
    std::vector<uint8_t> arg;
    { WbinWriter w(arg); w.WriteU64(7); }
    auto call_res = guest.CallWhisk("math", "compute", arg);
    assert(call_res.has_value() && DecodeU64(*call_res) == 21ULL);

    // Binary WebSocket WhiskGet works on the same port (Studio path)
    {
        asio::io_context ioc;
        asio::ip::tcp::socket sock(ioc);
        sock.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), srv.Port()));
        const std::string hs =
            "GET / HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n";
        asio::write(sock, asio::buffer(hs));
        asio::streambuf resp_buf;
        asio::read_until(sock, resp_buf, "\r\n\r\n");

        std::vector<uint8_t> get_payload;
        { WbinWriter w(get_payload); w.WriteString("math"); w.WriteU8(0x00); }
        Request req{99, Opcode::WhiskGet, std::move(get_payload)};
        std::vector<uint8_t> body;
        Protocol::EncodeRequestBody(body, req);

        std::vector<uint8_t> ws_msg;
        ws_msg.push_back(0x82);
        ws_msg.push_back(static_cast<uint8_t>(0x80 | body.size()));
        const uint8_t mask[4] = {0x11, 0x22, 0x33, 0x44};
        ws_msg.insert(ws_msg.end(), mask, mask + 4);
        for (size_t i = 0; i < body.size(); ++i) ws_msg.push_back(body[i] ^ mask[i & 3]);
        asio::write(sock, asio::buffer(ws_msg));

        std::vector<uint8_t> reply_raw(4096);
        const size_t n = sock.read_some(asio::buffer(reply_raw));
        auto dec = WsCodec::TryDecodeFrame(std::span<const uint8_t>(reply_raw.data(), n));
        assert(dec.has_value() && dec->second.has_value());
        auto resp = Protocol::DecodeResponseBody(dec->second->payload);
        assert(resp.has_value() && resp->req_id == 99 && resp->IsOk());
        WbinReader rd(resp->payload);
        std::string_view mname;
        int64_t ver = 0;
        assert(rd.ReadStringView(mname) && mname == "math");
        assert(rd.ReadI64(ver) && ver == 2);
        sock.close();
    }

    guest.Close();
    admin.Close();
    srv.Stop();
}

void TestSystemTableCrudSqlSubscriptionsAndPersistence(const std::vector<uint8_t>& wasm_v1,
                                                       const std::vector<uint8_t>& wasm_v2) {
    const auto dir = std::filesystem::temp_directory_path() / "whiskdb_v2_sys_modules_test";
    std::filesystem::remove_all(dir);

    {
        auto eng_res = Engine::Open(EngineOptions{
            .data_dir = dir,
            .durability = DurabilityMode::Strict,
            .admin_token = "studio-admin",
        });
        assert(eng_res.has_value());
        Server srv("127.0.0.1", 0, **eng_res);
        assert(srv.Start().has_value());

        WhiskClient studio;
        WhiskClient unauth;
        WhiskClient sub;
        assert(studio.Connect("127.0.0.1", srv.Port()).has_value());
        assert(unauth.Connect("127.0.0.1", srv.Port()).has_value());
        assert(sub.Connect("127.0.0.1", srv.Port()).has_value());
        assert(studio.Authenticate("studio-admin").has_value());

        // Backwards compatibility: ListSchema(false) and Stats().table_count ignore _whisk_modules
        auto user_schemas = studio.ListSchema(false);
        assert(user_schemas.has_value() && user_schemas->empty());
        auto all_schemas = studio.ListSchema(true);
        assert(all_schemas.has_value() && all_schemas->size() == 1);
        assert((*all_schemas)[0].id == kSystemModulesTableId);
        assert((*all_schemas)[0].name == kSystemModulesTableName);
        assert((*all_schemas)[0].columns.size() == 12);

        auto st = studio.Stats();
        assert(st.has_value() && st->table_count == 0 && st->module_count == 0);

        // Cannot create, drop, alter, or clear _whisk_modules
        auto bad_create = studio.CreateTable("_whisk_modules", {{"id", ColumnType::U64, false, true, false}});
        assert(!bad_create.has_value() && bad_create.error().Code() == ErrorCode::AccessDenied);
        auto bad_drop = studio.DropTable(kSystemModulesTableId);
        assert(!bad_drop.has_value() && bad_drop.error().Code() == ErrorCode::AccessDenied);
        auto bad_clear = studio.TableClear(kSystemModulesTableId);
        assert(!bad_clear.has_value() && bad_clear.error().Code() == ErrorCode::AccessDenied);

        // Subscribe to _whisk_modules by name -> receives empty TableSnapshot
        auto sub_res = sub.SubscribeByName("_whisk_modules", true);
        assert(sub_res.has_value() && sub_res->table_id == kSystemModulesTableId);
        auto snap = sub.ReadPush();
        assert(snap.has_value() && snap->event_type == PushEventType::TableSnapshot);
        {
            WbinReader r(snap->payload);
            uint32_t cnt = 99;
            assert(r.ReadU32(cnt) && cnt == 0);
        }

        // Unauthenticated RowInsert on _whisk_modules is rejected
        auto unauth_ins = unauth.RowInsert(kSystemModulesTableId, EncodeSystemModuleWriteRow("m1", wasm_v1));
        assert(!unauth_ins.has_value() && unauth_ins.error().Code() == ErrorCode::AccessDenied);

        // Direct RowInsert on _whisk_modules publishes module m1 and pushes TableDelta!
        auto ins_row = studio.RowInsert(kSystemModulesTableId, EncodeSystemModuleWriteRow("m1", wasm_v1));
        assert(ins_row.has_value());
        {
            auto decoded = DecodeSystemModuleRow(*ins_row);
            assert(decoded.name == "m1");
            assert(decoded.version == 1);
            assert(decoded.wasm_bytes == wasm_v1);
            assert(decoded.exported_funcs.find("compute") != std::string::npos);
            assert(decoded.func_metas.find("compute") != std::string::npos);
        }

        auto delta1 = sub.ReadPush();
        assert(delta1.has_value() && delta1->event_type == PushEventType::TableDelta);
        assert(delta1->table_id == kSystemModulesTableId);
        {
            WbinReader r(delta1->payload);
            bool trunc = false;
            uint32_t ic = 0, dc = 0;
            std::span<const uint8_t> ib, db;
            assert(r.ReadBool(trunc) && !trunc);
            assert(r.ReadU32(ic) && ic == 1 && r.ReadBytesSpan(ib));
            assert(r.ReadU32(dc) && dc == 0 && r.ReadBytesSpan(db));
            auto row = DecodeSystemModuleRow(ib);
            assert(row.name == "m1" && row.version == 1 && row.wasm_bytes == wasm_v1);
        }

        // TableScan on _whisk_modules returns m1
        auto scan1 = studio.TableScan(kSystemModulesTableId);
        assert(scan1.has_value() && scan1->row_count == 1);

        // Direct RowUpdate on _whisk_modules upgrades m1 -> v2 and pushes delete(v1)+insert(v2) delta!
        auto upd_ok = studio.RowUpdate(kSystemModulesTableId, kSystemModulesPkIndexId,
                                       EncodeSystemModuleWriteRow("m1", wasm_v2));
        assert(upd_ok.has_value() && *upd_ok);
        auto delta2 = sub.ReadPush();
        assert(delta2.has_value() && delta2->event_type == PushEventType::TableDelta);
        {
            WbinReader r(delta2->payload);
            bool trunc = false;
            uint32_t ic = 0, dc = 0;
            std::span<const uint8_t> ib, db;
            assert(r.ReadBool(trunc) && !trunc);
            assert(r.ReadU32(ic) && ic == 1 && r.ReadBytesSpan(ib));
            assert(r.ReadU32(dc) && dc == 1 && r.ReadBytesSpan(db));
            assert(DecodeSystemModuleRow(db).version == 1);
            assert(DecodeSystemModuleRow(ib).version == 2);
        }

#ifndef WHISKDB_DISABLE_SQL
        // SQL introspection & SELECT on _whisk_modules
        auto show_user = studio.ExecuteSql("SHOW TABLES;");
        assert(show_user.has_value() && show_user->rows.empty());
        auto show_sys = studio.ExecuteSql("SHOW SYSTEM TABLES;");
        assert(show_sys.has_value() && show_sys->rows.size() == 1);
        assert(std::get<std::string>(show_sys->rows[0][1]) == "_whisk_modules");

        auto desc = studio.ExecuteSql("DESCRIBE _whisk_modules;");
        assert(desc.has_value() && desc->rows.size() == 12);

        auto sel = studio.ExecuteSql("SELECT name, version, wasm_size, exported_funcs FROM _whisk_modules WHERE name = 'm1';");
        assert(sel.has_value() && sel->rows.size() == 1);
        assert(std::get<std::string>(sel->rows[0][0]) == "m1");
        assert(std::get<int64_t>(sel->rows[0][1]) == 2);
        assert(std::get<uint64_t>(sel->rows[0][2]) == wasm_v2.size());

        // Unauthenticated SQL INSERT/DELETE on _whisk_modules rejected
        const std::string hex_v1 = EncodeHex(wasm_v1);
        const std::string hex_v2 = EncodeHex(wasm_v2);
        auto unauth_sql = unauth.ExecuteSql("INSERT INTO _whisk_modules (name, wasm_bytes) VALUES ('m2', X'" + hex_v1 + "');");
        assert(!unauth_sql.has_value() && unauth_sql.error().Code() == ErrorCode::AccessDenied);

        // Authenticated SQL INSERT + UPDATE + DELETE on _whisk_modules
        auto sql_ins = studio.ExecuteSql("INSERT INTO _whisk_modules (name, wasm_bytes) VALUES ('m2', X'" + hex_v1 + "');");
        assert(sql_ins.has_value() && sql_ins->affected_rows == 1);
        auto delta3 = sub.ReadPush();
        assert(delta3.has_value() && delta3->event_type == PushEventType::TableDelta);

        auto sql_upd = studio.ExecuteSql("UPDATE _whisk_modules SET wasm_bytes = X'" + hex_v2 + "' WHERE name = 'm2';");
        assert(sql_upd.has_value() && sql_upd->affected_rows == 1);
        auto delta4 = sub.ReadPush();
        assert(delta4.has_value() && delta4->event_type == PushEventType::TableDelta);

        auto m2_det = studio.GetModule("m2", false);
        assert(m2_det.has_value() && m2_det->version == 2);

        // SQL DELETE m2
        auto sql_del = studio.ExecuteSql("DELETE FROM _whisk_modules WHERE name = 'm2';");
        assert(sql_del.has_value() && sql_del->affected_rows == 1);
        auto delta5 = sub.ReadPush();
        assert(delta5.has_value() && delta5->event_type == PushEventType::TableDelta);
        assert(!studio.GetModule("m2", false).has_value());
#endif // WHISKDB_DISABLE_SQL

        // Direct RowDelete on _whisk_modules for non-existent returns 0, for m1 works if we test after restart
        std::vector<uint8_t> missing_key;
        { WbinWriter w(missing_key); w.WriteString("nope"); }
        auto del0 = studio.RowDelete(kSystemModulesTableId, kSystemModulesPkIndexId, missing_key);
        assert(del0.has_value() && *del0 == 0);

        // Snapshot + stop server (m1 v2 remains persisted)
        assert(studio.Snapshot().has_value());
        sub.Close();
        unauth.Close();
        studio.Close();
        srv.Stop();
    }

    // Reopen from snapshot/WAL and verify _whisk_modules is synced automatically!
    {
        auto eng2 = Engine::Open(EngineOptions{
            .data_dir = dir,
            .durability = DurabilityMode::Strict,
        });
        assert(eng2.has_value());
        Server srv2("127.0.0.1", 0, **eng2);
        assert(srv2.Start().has_value());

        WhiskClient cli;
        assert(cli.Connect("127.0.0.1", srv2.Port()).has_value());
        auto scan = cli.TableScan(kSystemModulesTableId);
        assert(scan.has_value() && scan->row_count == 1);
        auto row = DecodeSystemModuleRow(scan->packed_wbin);
        assert(row.name == "m1" && row.version == 2 && row.wasm_bytes == wasm_v2);

        // Direct RowDelete removes m1
        std::vector<uint8_t> m1_key;
        { WbinWriter w(m1_key); w.WriteString("m1"); }
        auto del1 = cli.RowDelete(kSystemModulesTableId, kSystemModulesPkIndexId, m1_key);
        assert(del1.has_value() && *del1 == 1);
        assert(cli.ListModules()->empty());
        assert(cli.TableScan(kSystemModulesTableId)->row_count == 0);

        cli.Close();
        srv2.Stop();
    }

    std::filesystem::remove_all(dir);
}

void TestCliFetchInspectPutAndRepublish(const std::vector<uint8_t>& wasm_v1,
                                        const std::vector<uint8_t>& wasm_v2) {
    auto bin_opt = FindSiblingBinary("whisk");
    if (!bin_opt.has_value()) {
        std::cout << "[SKIP] whisk binary not found; skipping CLI module fetch/put test.\n";
        return;
    }
    const auto& whisk_bin = *bin_opt;
    const auto tmp_dir = std::filesystem::temp_directory_path() / "whiskdb_v2_cli_fetch_put";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);

    auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
    assert(eng_res.has_value());
    Server srv("127.0.0.1", 0, **eng_res);
    assert(srv.Start().has_value());
    const std::string port_s = std::to_string(srv.Port());

    const auto v1_path = tmp_dir / "v1.wasm";
    const auto v2_path = tmp_dir / "v2.wasm";
    {
        std::ofstream f1(v1_path, std::ios::binary);
        f1.write(reinterpret_cast<const char*>(wasm_v1.data()), static_cast<std::streamsize>(wasm_v1.size()));
        std::ofstream f2(v2_path, std::ios::binary);
        f2.write(reinterpret_cast<const char*>(wasm_v2.data()), static_cast<std::streamsize>(wasm_v2.size()));
    }

    // 1. whisk put --create-only
    {
        auto r = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json",
                                    "put", "math", v1_path.string(), "--create-only"});
        assert(r.exit_code == 0);
        assert(r.stdout_str.find(R"("version":1)") != std::string::npos);
        assert(r.stdout_str.find("compute") != std::string::npos);
    }

    // 2. whisk inspect & whisk get
    {
        auto r = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json", "inspect", "math"});
        assert(r.exit_code == 0);
        assert(r.stdout_str.find(R"("name":"math")") != std::string::npos);
        assert(r.stdout_str.find("test_basic_v1") != std::string::npos);

        auto r2 = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "get", "math"});
        assert(r2.exit_code == 0);
        assert(r2.stdout_str.find("compute(x: u64) -> u64") != std::string::npos);
    }

    // 3. whisk fetch --meta -> downloads binary + .meta.json, refuses overwrite without --force
    const auto fetched_wasm = tmp_dir / "fetched_math.wasm";
    {
        auto r = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json",
                                    "fetch", "math", fetched_wasm.string(), "--meta"});
        assert(r.exit_code == 0);
        assert(std::filesystem::exists(fetched_wasm));
        auto meta_file = fetched_wasm;
        meta_file += ".meta.json";
        assert(std::filesystem::exists(meta_file));
        assert(std::filesystem::file_size(fetched_wasm) == wasm_v1.size());

        // Overwrite without --force fails
        auto r_dup = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s,
                                        "fetch", "math", fetched_wasm.string()});
        assert(r_dup.exit_code != 0);

        // Overwrite with --force succeeds
        auto r_force = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s,
                                          "pull", "math", fetched_wasm.string(), "--force"});
        assert(r_force.exit_code == 0);
    }

    // 4. Modify local fetched wasm (replace with v2) and re-publish via `whisk deploy <file.wasm> --name math`
    {
        std::filesystem::copy_file(v2_path, fetched_wasm, std::filesystem::copy_options::overwrite_existing);
        auto r_dep = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json",
                                        "deploy", fetched_wasm.string(), "--name", "math"});
        assert(r_dep.exit_code == 0);
        assert(r_dep.stdout_str.find(R"("version":2)") != std::string::npos);
    }

    // 5. whisk put --expected-version 1 fails, --expected-version 2 succeeds -> v3
    {
        auto r_bad = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s,
                                        "put", "math", v1_path.string(), "--expected-version", "1"});
        assert(r_bad.exit_code != 0);

        auto r_ok = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json",
                                       "put", "math", v1_path.string(), "--expected-version", "2"});
        assert(r_ok.exit_code == 0);
        assert(r_ok.stdout_str.find(R"("version":3)") != std::string::npos);
    }

    // 6. whisk tables --all, whisk schema _whisk_modules, whisk scan _whisk_modules, whisk sql
    {
        auto r_tbls = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json", "tables", "--all"});
        assert(r_tbls.exit_code == 0);
        assert(r_tbls.stdout_str.find("_whisk_modules") != std::string::npos);

        auto r_sch = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json", "schema", "_whisk_modules"});
        assert(r_sch.exit_code == 0);
        assert(r_sch.stdout_str.find("wasm_bytes") != std::string::npos);

        auto r_scan = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json", "scan", "_whisk_modules"});
        assert(r_scan.exit_code == 0);
        assert(r_scan.stdout_str.find(R"("name":"math")") != std::string::npos);

#ifndef WHISKDB_DISABLE_SQL
        auto r_sql = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json", "sql",
                                        "SELECT name, version FROM _whisk_modules;"});
        assert(r_sql.exit_code == 0);
        assert(r_sql.stdout_str.find("math") != std::string::npos);
        assert(r_sql.stdout_str.find("3") != std::string::npos);
#endif
    }

    srv.Stop();
    std::filesystem::remove_all(tmp_dir);
}

} // namespace

int main() {
    auto w1 = test_util::CompileWasmFromSource(kMathV1Src, "mod_rw_v1");
    assert(w1.has_value());
    auto w2 = test_util::CompileWasmFromSource(kMathV2Src, "mod_rw_v2");
    assert(w2.has_value());

    TestWireOpcodesAndAdminAuth(*w1, *w2);
    TestSystemTableCrudSqlSubscriptionsAndPersistence(*w1, *w2);
    TestCliFetchInspectPutAndRepublish(*w1, *w2);

    std::cout << "All test_module_direct_rw tests passed!\n";
    return 0;
}
