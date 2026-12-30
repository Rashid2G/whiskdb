#include "cli/dev_workflow.hpp"
#include "client/whisk_client.hpp"
#include "engine.hpp"
#include "network/server.hpp"
#include "store/wbin.hpp"
#include "wasm_test_helper.hpp"

#include <cassert>
#include <cstdio>
#include <filesystem>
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

void TestDevWorkflowTemplates() {
    const auto base = std::filesystem::temp_directory_path() / "whiskdb_v2_cli_workflow";
    std::filesystem::remove_all(base);
    const auto sdk_dir = test_util::FindSdkIncludeDir();

    for (std::string_view tmpl : {"counter", "drones", "physics", "chat"}) {
        const auto proj_dir = base / tmpl;
        auto init_res = InitProject(proj_dir, tmpl, false);
        assert(init_res.has_value());
        assert(std::filesystem::exists(init_res->manifest_path));
        assert(std::filesystem::exists(init_res->entry_path));
        assert(std::filesystem::exists(init_res->gitignore_path));

        // Duplicate InitProject without force fails with AlreadyExists
        auto dup_res = InitProject(proj_dir, tmpl, false);
        assert(!dup_res.has_value());
        assert(dup_res.error().code() == ErrorCode::AlreadyExists);

        auto build_res = BuildProject(proj_dir, sdk_dir, false);
        assert(build_res.has_value());
        assert(build_res->binary_size > 0);
        assert(!build_res->exported_funcs.empty());
        assert(std::filesystem::exists(build_res->output_path));

        auto test_res = TestProject(proj_dir, sdk_dir);
        assert(test_res.has_value());
        assert(test_res->total > 0);
        assert(test_res->passed == test_res->total);
        assert(test_res->failed == 0);
    }

    std::filesystem::remove_all(base);
}

void TestLiveCliSubcommands() {
    auto bin_opt = FindSiblingBinary("whisk");
    if (!bin_opt.has_value()) {
        std::cout << "[SKIP] whisk binary not found next to test binary; skipping live CLI subcommand tests.\n";
        return;
    }
    const auto& whisk_bin = *bin_opt;
    const auto sdk_dir = test_util::FindSdkIncludeDir();

    // --version
    {
        auto r = RunCli(whisk_bin, {"--version"});
        assert(r.exit_code == 0);
        assert(r.stdout_str.find("whisk") != std::string::npos);
    }

    // Start ephemeral Server + init a counter project to deploy
    const auto proj_dir = std::filesystem::temp_directory_path() / "whiskdb_v2_cli_live_proj";
    std::filesystem::remove_all(proj_dir);
    assert(InitProject(proj_dir, "counter", false).has_value());

    auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
    assert(eng_res.has_value());
    Server srv("127.0.0.1", 0, **eng_res);
    assert(srv.Start().has_value());
    const std::string port_s = std::to_string(srv.Port());

    // ping --json
    {
        auto r = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json", "ping"});
        assert(r.exit_code == 0);
        assert(r.stdout_str.find("pong") != std::string::npos || r.stdout_str.find("ok") != std::string::npos);
    }

    // sql CREATE + INSERT + SELECT --json
#ifndef WHISKDB_DISABLE_SQL
    {
        auto r1 = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "sql",
                                     "CREATE TABLE cli_t (id U64 PRIMARY KEY, name TEXT NOT NULL)"});
        assert(r1.exit_code == 0);
        auto r2 = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "sql",
                                     "INSERT INTO cli_t VALUES (1, 'hello')"});
        assert(r2.exit_code == 0);
        auto r3 = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json", "sql",
                                     "SELECT * FROM cli_t"});
        assert(r3.exit_code == 0);
        assert(r3.stdout_str.find("hello") != std::string::npos);
    }
#else
    {
        WhiskClient cli;
        assert(cli.Connect("127.0.0.1", srv.Port()).has_value());
        auto tbl = cli.CreateTable("cli_t", {
            {"id", ColumnType::U64, false, true, false},
            {"name", ColumnType::String, false, false, false},
        });
        assert(tbl.has_value());
        std::vector<uint8_t> row;
        WbinWriter w(row);
        w.WriteU64(1);
        w.WriteString("hello");
        assert(cli.RowInsert(tbl->id, row).has_value());
        cli.Close();
    }
#endif

    // schema & scan
    {
        auto r_schema = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json", "schema"});
        assert(r_schema.exit_code == 0);
        assert(r_schema.stdout_str.find("cli_t") != std::string::npos);

        auto r_scan = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json", "scan", "cli_t"});
        assert(r_scan.exit_code == 0);
        assert(r_scan.stdout_str.find("hello") != std::string::npos);
    }

    // deploy + modules + call with JSON args via WhiskMeta
    {
        auto r_dep = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json",
                                        "deploy", proj_dir.string(), "--name", "counter",
                                        "--sdk-include", sdk_dir.string()});
        assert(r_dep.exit_code == 0);

        auto r_mods = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json", "modules"});
        assert(r_mods.exit_code == 0);
        assert(r_mods.stdout_str.find("counter") != std::string::npos);

        auto r_call = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json",
                                         "call", "counter", "increment", R"({"name":"hits","delta":5})"});
        assert(r_call.exit_code == 0);
        assert(r_call.stdout_str.find("5") != std::string::npos);
    }

    // stats & snapshot
    {
        auto r_stats = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json", "stats"});
        assert(r_stats.exit_code == 0);
        assert(r_stats.stdout_str.find("table_count") != std::string::npos);

        auto r_snap = RunCli(whisk_bin, {"--host", "127.0.0.1", "--port", port_s, "--json", "snapshot"});
        assert(r_snap.exit_code == 0);
    }

    srv.Stop();
    std::filesystem::remove_all(proj_dir);
}

} // namespace

int main() {
    TestDevWorkflowTemplates();
    TestLiveCliSubcommands();
    std::cout << "All test_cli_dev_workflow tests passed!\n";
    return 0;
}
