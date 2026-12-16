#include "client/whisk_client.hpp"
#include "engine.hpp"
#include "storage/snapshot_manager.hpp"
#include "storage/wal_manager.hpp"
#include "store/wbin.hpp"
#include "wasm_test_helper.hpp"

#include <arpa/inet.h>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <optional>
#include <signal.h>
#include <string>
#include <sys/socket.h>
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
    // Also check parent/.. in case test is in build/tests/ and binary is in build/
    auto p2 = self.parent_path().parent_path() / name;
    if (std::filesystem::exists(p2, ec)) return p2;
    return std::nullopt;
}

uint16_t PickEphemeralPort() {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    assert(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    uint16_t port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

std::vector<uint8_t> CompileSimpleWasm() {
    const std::string src = R"CPP(
#include "whisk_guest.hpp"
WHISK_FUNC(echo_u64) {
    whisk::Reader r(_args_ptr, _args_len);
    uint64_t v = 0;
    if (!r.Read(v)) return -1;
    return whisk::ok(v + 1);
}
)CPP";
    auto res = test_util::CompileWasmFromSource(src, "crash_rec_mod");
    assert(res.has_value());
    return *res;
}

std::vector<uint8_t> EncodeRecRow(uint64_t id, const std::string& blob) {
    std::vector<uint8_t> b;
    WbinWriter w(b);
    w.WriteU64(id);
    w.WriteString(blob);
    return b;
}

std::vector<uint8_t> EncodeAlteredRow(uint64_t id, const std::string& blob, int64_t tag) {
    std::vector<uint8_t> b;
    WbinWriter w(b);
    w.WriteU64(id);
    w.WriteString(blob);
    w.WriteI64(tag);
    return b;
}

void TestInProcessRecoveryPruneAndCorruption() {
    const auto dir = std::filesystem::temp_directory_path() / "whiskdb_v2_crash_inproc";
    std::filesystem::remove_all(dir);

    const auto wasm_bytes = CompileSimpleWasm();
    const std::string big_blob(2500, 'B');
    TableId tid = 0;
    IndexId pk_idx = 0;

    // Phase 1: 1,500 rows + ALTER TABLE ADD COLUMN + WASM module + Snapshot + 500 post-snapshot mutations
    {
        auto eng_res = Engine::Open(EngineOptions{
            .data_dir = dir,
            .durability = DurabilityMode::Strict,
            .checkpoint_wal_records = 0,
        });
        assert(eng_res.has_value());
        auto& eng = **eng_res;

        auto tid_res = eng.CreateTable("records", {
            {"id", ColumnType::U64, false, true, true},
            {"payload", ColumnType::String, false, false, false},
        });
        assert(tid_res.has_value());
        tid = *tid_res;
        pk_idx = *eng.Store().GetTable(tid)->Schema().primary_key_index;

        for (int i = 0; i < 1500; ++i) {
            assert(eng.InsertRow(tid, EncodeRecRow(0, big_blob)).has_value());
        }
        assert(eng.AlterTableAddColumn(tid, {"tag", ColumnType::I64, false, false, false}, int64_t{77}).has_value());
        assert(eng.PublishModule("echo", wasm_bytes).has_value());

        auto snap1 = eng.Checkpoint();
        assert(snap1.has_value());

        // 500 post-snapshot mutations: 200 updates, 100 deletes, 200 inserts
        for (uint64_t id = 1; id <= 200; ++id) {
            auto u = eng.UpdateByUniqueIndex(tid, pk_idx, EncodeAlteredRow(id, big_blob, 999));
            assert(u.has_value() && *u);
        }
        for (uint64_t id = 201; id <= 300; ++id) {
            auto d = eng.DeleteByIndexPoint(tid, pk_idx, KeyView::FromU64(id));
            assert(d.has_value() && *d == 1);
        }
        for (int i = 0; i < 200; ++i) {
            assert(eng.InsertRow(tid, EncodeAlteredRow(0, big_blob, 555)).has_value());
        }
        assert(eng.Wal()->FlushAndSync().has_value());
    }

    // Phase 2: Reopen & verify all 1,600 rows, altered schema, WASM module, and next auto_inc insert
    {
        auto eng2_res = Engine::Open(EngineOptions{
            .data_dir = dir,
            .durability = DurabilityMode::Strict,
        });
        assert(eng2_res.has_value());
        auto& eng2 = **eng2_res;

        assert(eng2.Store().TableRowCount(tid) == 1600);
        assert(eng2.Store().GetTable(tid)->Schema().columns.size() == 3);

        std::vector<uint8_t> out;
        assert(eng2.Store().GetRowByPkU64Vec(tid, 50, out));
        {
            WbinReader r(out);
            uint64_t id = 0;
            std::string_view sv;
            int64_t tag = 0;
            assert(r.ReadU64(id) && r.ReadStringView(sv) && r.ReadI64(tag));
            assert(id == 50 && sv == big_blob && tag == 999);
        }
        assert(!eng2.Store().GetRowByPkU64Vec(tid, 250, out));

        // WASM module callable
        std::vector<uint8_t> args;
        { WbinWriter w(args); w.WriteU64(41); }
        auto call_res = eng2.CallWhisk("echo", "echo_u64", args);
        assert(call_res.has_value() && call_res->size() == 8);
        {
            WbinReader r(*call_res);
            uint64_t v = 0;
            assert(r.ReadU64(v) && v == 42);
        }

        // Next auto_inc insert succeeds without PK collision (must get id=1701)
        auto ins_next = eng2.InsertRow(tid, EncodeAlteredRow(0, big_blob, 111));
        assert(ins_next.has_value());
        assert(eng2.Store().GetRowByPkU64Vec(tid, 1701, out));

        // Take a new snapshot and verify SnapshotManager::PruneOlderThan removes orphaned pages/blobs
        auto snap2 = eng2.Checkpoint();
        assert(snap2.has_value());
    }

    // Test SnapshotManager::PruneOlderThan removes unreferenced files when table is dropped & checkpointed
    {
        const auto pages_dir = dir / "snapshots" / "pages";
        const auto blobs_dir = dir / "snapshots" / "blobs";
        auto count_files = [](const std::filesystem::path& p) -> size_t {
            if (!std::filesystem::exists(p)) return 0;
            size_t n = 0;
            for (const auto& e : std::filesystem::directory_iterator(p)) {
                (void)e;
                ++n;
            }
            return n;
        };
        const size_t pages_before = count_files(pages_dir);
        const size_t blobs_before = count_files(blobs_dir);
        assert(pages_before > 0 && blobs_before > 0);

        {
            auto eng3 = Engine::Open(EngineOptions{.data_dir = dir, .durability = DurabilityMode::Strict});
            assert(eng3.has_value());
            assert((*eng3)->DropTable(tid).has_value());
            auto snap3 = (*eng3)->Checkpoint();
            assert(snap3.has_value());
        }
        const size_t pages_after = count_files(pages_dir);
        const size_t blobs_after = count_files(blobs_dir);
        assert(pages_after < pages_before);
        assert(blobs_after < blobs_before);
    }

    // Test tampered page/blob triggers ChecksumMismatch
    {
        const auto corrupt_dir = std::filesystem::temp_directory_path() / "whiskdb_v2_corrupt_snap";
        std::filesystem::remove_all(corrupt_dir);
        {
            auto eng = Engine::Open(EngineOptions{.data_dir = corrupt_dir, .durability = DurabilityMode::Strict});
            assert(eng.has_value());
            auto t = (*eng)->CreateTable("t", {{"id", ColumnType::U64, false, true, false}, {"s", ColumnType::String, false, false, false}});
            assert(t.has_value());
            assert((*eng)->InsertRow(*t, EncodeRecRow(1, std::string(2048, 'X'))).has_value());
            assert((*eng)->Checkpoint().has_value());
        }

        // Flip 1 byte in a snapshot page file
        const auto pages_dir = corrupt_dir / "snapshots" / "pages";
        bool flipped_page = false;
        for (const auto& entry : std::filesystem::directory_iterator(pages_dir)) {
            std::fstream fs(entry.path(), std::ios::in | std::ios::out | std::ios::binary);
            assert(fs.is_open());
            char b = 0;
            fs.read(&b, 1);
            b ^= 0x01;
            fs.seekp(0);
            fs.write(&b, 1);
            flipped_page = true;
            break;
        }
        assert(flipped_page);

        auto bad_open = Engine::Open(EngineOptions{.data_dir = corrupt_dir, .durability = DurabilityMode::Strict});
        assert(!bad_open.has_value());
        assert(bad_open.error().code() == ErrorCode::ChecksumMismatch);
        std::filesystem::remove_all(corrupt_dir);
    }

    // Test mid-file WAL bit-flip triggers ChecksumMismatch, while EOF garbage IS truncated
    {
        const auto wal_dir = std::filesystem::temp_directory_path() / "whiskdb_v2_corrupt_wal";
        std::filesystem::remove_all(wal_dir);
        TableId t = 0;
        {
            auto eng = Engine::Open(EngineOptions{.data_dir = wal_dir, .durability = DurabilityMode::Strict});
            assert(eng.has_value());
            auto tr = (*eng)->CreateTable("t", {{"id", ColumnType::U64, false, true, false}, {"s", ColumnType::String, false, false, false}});
            assert(tr.has_value());
            t = *tr;
            for (uint64_t i = 1; i <= 5; ++i) {
                assert((*eng)->InsertRow(t, EncodeRecRow(i, "hello")).has_value());
            }
        }

        // Find WAL segment file
        std::filesystem::path seg_path;
        for (const auto& entry : std::filesystem::directory_iterator(wal_dir / "wal")) {
            if (entry.path().extension() == ".wlog") {
                seg_path = entry.path();
                break;
            }
        }
        assert(!seg_path.empty());

        // Case A: Append EOF garbage -> truncated cleanly on reopen
        {
            std::ofstream ofs(seg_path, std::ios::binary | std::ios::app);
            const char junk[7] = {'J', 'U', 'N', 'K', '!', '!', '!'};
            ofs.write(junk, sizeof(junk));
        }
        {
            auto eng_ok = Engine::Open(EngineOptions{.data_dir = wal_dir, .durability = DurabilityMode::Strict});
            assert(eng_ok.has_value());
            assert((*eng_ok)->Store().TableRowCount(t) == 5);
        }

        // Case B: Mid-file WAL bit-flip -> ChecksumMismatch (NOT silent truncation)
        {
            std::fstream fs(seg_path, std::ios::in | std::ios::out | std::ios::binary);
            assert(fs.is_open());
            fs.seekg(static_cast<std::streamoff>(kWalSegmentHeaderSize + kWalFrameHeaderSize + 2));
            char byte = 0;
            fs.read(&byte, 1);
            byte ^= 0xFF;
            fs.seekp(static_cast<std::streamoff>(kWalSegmentHeaderSize + kWalFrameHeaderSize + 2));
            fs.write(&byte, 1);
        }
        {
            auto eng_bad = Engine::Open(EngineOptions{.data_dir = wal_dir, .durability = DurabilityMode::Strict});
            assert(!eng_bad.has_value());
            assert(eng_bad.error().code() == ErrorCode::ChecksumMismatch);
        }

        std::filesystem::remove_all(wal_dir);
    }

    std::filesystem::remove_all(dir);
}

void TestSubprocessSigkillRecovery() {
    auto bin_opt = FindSiblingBinary("whiskdb");
    if (!bin_opt.has_value()) {
        std::cout << "[SKIP] whiskdb binary not found next to test binary; skipping fork/SIGKILL subprocess test.\n";
        return;
    }

    const auto dir = std::filesystem::temp_directory_path() / "whiskdb_v2_sigkill_subproc";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    const uint16_t port = PickEphemeralPort();
    const std::string port_str = std::to_string(port);
    const std::string dir_str = dir.string();
    const std::string bin_str = bin_opt->string();

    auto spawn_server = [&]() -> pid_t {
        pid_t pid = ::fork();
        assert(pid >= 0);
        if (pid == 0) {
            char* const argv[] = {
                const_cast<char*>(bin_str.c_str()),
                const_cast<char*>("--durability"),
                const_cast<char*>("strict"),
                const_cast<char*>("--host"),
                const_cast<char*>("127.0.0.1"),
                const_cast<char*>("--port"),
                const_cast<char*>(port_str.c_str()),
                const_cast<char*>("--data-dir"),
                const_cast<char*>(dir_str.c_str()),
                nullptr,
            };
            ::execv(bin_str.c_str(), argv);
            ::_exit(127);
        }
        return pid;
    };

    auto connect_with_retry = [&](WhiskClient& cli) {
        for (int attempt = 0; attempt < 100; ++attempt) {
            if (cli.Connect("127.0.0.1", port).has_value() && cli.Ping().has_value()) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        assert(false && "Timed out connecting to whiskdb subprocess");
    };

    const std::string big_blob(2500, 'K');
    const auto wasm_bytes = CompileSimpleWasm();
    TableId tid = 0;
    IndexId pk_idx = 0;

    // 1. Start server, populate 1,500 rows + ALTER TABLE + WASM + Snapshot + 500 mutations, then SIGKILL!
    pid_t pid1 = spawn_server();
    {
        WhiskClient cli;
        connect_with_retry(cli);

        auto s = cli.CreateTable("records", {
            {"id", ColumnType::U64, false, true, true},
            {"payload", ColumnType::String, false, false, false},
        });
        assert(s.has_value());
        tid = s->id;
        pk_idx = *s->primary_key_index;

        // Batch insert 1,500 rows (100 per batch)
        for (int b = 0; b < 15; ++b) {
            std::vector<uint8_t> packed;
            WbinWriter w(packed);
            for (int j = 0; j < 100; ++j) {
                w.WriteU64(0);
                w.WriteString(big_blob);
            }
            auto ins = cli.RowsInsertBatch(tid, packed);
            assert(ins.has_value() && *ins == 100);
        }

        auto alt = cli.AlterTableAddColumn(tid, {"tag", ColumnType::I64, false, false, false}, int64_t{77});
        assert(alt.has_value());

        assert(cli.PublishModule("echo", wasm_bytes).has_value());
        assert(cli.Snapshot().has_value());

        // 500 post-snapshot mutations
        for (uint64_t id = 1; id <= 200; ++id) {
            auto u = cli.RowUpdate(tid, pk_idx, EncodeAlteredRow(id, big_blob, 888));
            assert(u.has_value() && *u);
        }
        for (uint64_t id = 201; id <= 300; ++id) {
            std::vector<uint8_t> key;
            { WbinWriter kw(key); kw.WriteU64(id); }
            auto d = cli.RowDelete(tid, pk_idx, key);
            assert(d.has_value() && *d == 1);
        }
        for (int i = 0; i < 200; ++i) {
            assert(cli.RowInsert(tid, EncodeAlteredRow(0, big_blob, 333)).has_value());
        }
        cli.Close();
    }

    assert(::kill(pid1, SIGKILL) == 0);
    int status1 = 0;
    assert(::waitpid(pid1, &status1, 0) == pid1);
    assert(WIFSIGNALED(status1) && WTERMSIG(status1) == SIGKILL);

    // 2. Restart server and verify recovery
    pid_t pid2 = spawn_server();
    {
        WhiskClient cli;
        connect_with_retry(cli);

        auto schemas = cli.ListSchema();
        assert(schemas.has_value() && schemas->size() == 1);
        assert((*schemas)[0].columns.size() == 3);

        auto got50 = cli.RowGet(tid, 50);
        assert(got50.has_value() && got50->has_value());
        {
            WbinReader r(**got50);
            uint64_t id = 0;
            std::string_view sv;
            int64_t tag = 0;
            assert(r.ReadU64(id) && r.ReadStringView(sv) && r.ReadI64(tag));
            assert(id == 50 && sv == big_blob && tag == 888);
        }

        auto got250 = cli.RowGet(tid, 250);
        assert(got250.has_value() && !got250->has_value());

        // WASM module callable
        std::vector<uint8_t> args;
        { WbinWriter w(args); w.WriteU64(99); }
        auto cres = cli.CallWhisk("echo", "echo_u64", args);
        assert(cres.has_value() && cres->size() == 8);
        {
            WbinReader r(*cres);
            uint64_t v = 0;
            assert(r.ReadU64(v) && v == 100);
        }

        // Next auto_inc insert succeeds without PK collision
        auto next_row = cli.RowInsert(tid, EncodeAlteredRow(0, big_blob, 444));
        assert(next_row.has_value());
        {
            WbinReader r(*next_row);
            uint64_t new_id = 0;
            assert(r.ReadU64(new_id) && new_id == 1701);
        }

        cli.Close();
    }

    assert(::kill(pid2, SIGTERM) == 0);
    int status2 = 0;
    ::waitpid(pid2, &status2, 0);
    std::filesystem::remove_all(dir);
}

} // namespace

int main() {
    TestInProcessRecoveryPruneAndCorruption();
    TestSubprocessSigkillRecovery();
    std::cout << "All test_crash_recovery_sigkill tests passed!\n";
    return 0;
}
