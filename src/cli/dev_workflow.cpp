#include "cli/dev_workflow.hpp"

#include "engine.hpp"
#include "storage/durability.hpp"
#include "wasm/module_registry.hpp"
#include "wasm/wasm_runtime.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace database {

namespace {

constexpr std::string_view kManifestFilename = "whisk.toml";
constexpr std::string_view kGuestHeaderFilename = "whisk_guest.hpp";

struct Manifest {
    std::string name;
    std::string entry;
    std::string output;
};

std::string SanitizeModuleName(std::string name) {
    if (name.empty() || name == "." || name == "..") {
        return "whisk_module";
    }
    for (char& c : name) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            c = '_';
        }
    }
    return name;
}

std::string DeriveModuleName(const std::filesystem::path& project_dir) {
    std::error_code ec;
    std::filesystem::path normalized = std::filesystem::absolute(project_dir, ec).lexically_normal();
    if (ec) {
        normalized = project_dir.lexically_normal();
    }
    std::string name = normalized.filename().string();
    if (name.empty() || name == "." || name == "..") {
        name = normalized.parent_path().filename().string();
    }
    return SanitizeModuleName(std::move(name));
}

Result<Manifest> ParseManifest(const std::filesystem::path& manifest_path) {
    std::error_code ec;
    if (!std::filesystem::exists(manifest_path, ec)) {
        return MAKE_ERROR(ErrorCode::NotFound, "Manifest not found: {}", manifest_path.string());
    }

    toml::table tbl;
    try {
        tbl = toml::parse_file(manifest_path.string());
    } catch (const toml::parse_error& err) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Failed to parse {}: {}",
                          manifest_path.string(),
                          err.description());
    }

    auto* module_tbl = tbl["module"].as_table();
    if (module_tbl == nullptr) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Missing [module] section in {}",
                          manifest_path.string());
    }

    Manifest m;
    if (auto name = (*module_tbl)["name"].value<std::string>()) {
        m.name = *name;
    }
    if (auto entry = (*module_tbl)["entry"].value<std::string>()) {
        m.entry = *entry;
    }
    if (auto output = (*module_tbl)["output"].value<std::string>()) {
        m.output = *output;
    }

    if (m.name.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Missing [module].name in {}",
                          manifest_path.string());
    }
    if (m.entry.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Missing [module].entry in {}",
                          manifest_path.string());
    }
    if (m.output.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Missing [module].output in {}",
                          manifest_path.string());
    }

    return m;
}

bool HasGuestHeader(const std::filesystem::path& dir) {
    if (dir.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::exists(dir / kGuestHeaderFilename, ec);
}

std::optional<std::filesystem::path> CurrentExecutableDir() {
    std::array<char, 4096> buf{};
    const ssize_t len = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
    if (len <= 0) {
        return std::nullopt;
    }
    buf[static_cast<size_t>(len)] = '\0';
    return std::filesystem::path(buf.data()).parent_path();
}

Result<std::filesystem::path> DiscoverSdkIncludeDir(
    const std::optional<std::filesystem::path>& override_dir) {
    // 1. Explicit override
    if (override_dir.has_value() && !override_dir->empty()) {
        if (HasGuestHeader(*override_dir)) {
            return *override_dir;
        }
        return MAKE_ERROR(ErrorCode::NotFound,
                          "{} not found in --sdk-include directory: {}",
                          kGuestHeaderFilename,
                          override_dir->string());
    }

    // 2. Environment variable WHISKDB_SDK_INCLUDE
    if (const char* env_sdk = std::getenv("WHISKDB_SDK_INCLUDE");
        env_sdk != nullptr && env_sdk[0] != '\0') {
        std::filesystem::path env_path(env_sdk);
        if (HasGuestHeader(env_path)) {
            return env_path;
        }
    }

    // 3. Compile-time WHISKDB_SOURCE_DIR/include/sdk
#ifdef WHISKDB_SOURCE_DIR
    {
        std::filesystem::path src_sdk = std::filesystem::path(WHISKDB_SOURCE_DIR) / "include" / "sdk";
        if (HasGuestHeader(src_sdk)) {
            return src_sdk;
        }
    }
#endif

    // 4. Relative to current executable and working directory
    if (auto exe_dir = CurrentExecutableDir(); exe_dir.has_value()) {
        const std::array<std::filesystem::path, 4> exe_candidates = {
            *exe_dir / ".." / "include" / "sdk",
            *exe_dir / ".." / ".." / "include" / "sdk",
            *exe_dir / ".." / "include" / "whiskdb",
            *exe_dir / "include" / "sdk",
        };
        for (const auto& candidate : exe_candidates) {
            if (HasGuestHeader(candidate)) {
                return candidate.lexically_normal();
            }
        }
    }

    const std::array<std::filesystem::path, 3> cwd_candidates = {
        std::filesystem::path("include") / "sdk",
        std::filesystem::path("..") / "include" / "sdk",
        std::filesystem::path("..") / ".." / "include" / "sdk",
    };
    for (const auto& candidate : cwd_candidates) {
        if (HasGuestHeader(candidate)) {
            std::error_code ec;
            auto abs_path = std::filesystem::absolute(candidate, ec);
            return ec ? candidate.lexically_normal() : abs_path.lexically_normal();
        }
    }

    // 5. System install locations
    const std::array<std::filesystem::path, 2> sys_candidates = {
        std::filesystem::path("/usr/local/include/whiskdb"),
        std::filesystem::path("/usr/include/whiskdb"),
    };
    for (const auto& sys_sdk : sys_candidates) {
        if (HasGuestHeader(sys_sdk)) {
            return sys_sdk;
        }
    }

    return MAKE_ERROR(ErrorCode::NotFound,
                      "Could not locate {}. Set WHISKDB_SDK_INCLUDE or pass --sdk-include <path>.",
                      kGuestHeaderFilename);
}

std::string LocateWasmClangxx() {
    std::error_code ec;
#ifdef WHISKDB_WASM_CLANGXX
    {
        const std::string_view defined_clang(WHISKDB_WASM_CLANGXX);
        if (!defined_clang.empty() && std::filesystem::exists(defined_clang, ec)) {
            return std::string(defined_clang);
        }
    }
#endif
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        std::filesystem::path tools_clang =
            std::filesystem::path(home) / ".whisk-tools" / "bin" / "clang++";
        if (std::filesystem::exists(tools_clang, ec)) {
            return tools_clang.string();
        }
    }
    return "clang++";
}

Result<std::vector<uint8_t>> ReadBinaryFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return MAKE_ERROR(ErrorCode::IoError, "Failed to open file: {}", path.string());
    }
    const auto sz = file.tellg();
    if (sz < 0) {
        return MAKE_ERROR(ErrorCode::IoError, "Failed to determine file size: {}", path.string());
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(sz));
    file.seekg(0, std::ios::beg);
    if (sz > 0 && !file.read(reinterpret_cast<char*>(bytes.data()), sz)) {
        return MAKE_ERROR(ErrorCode::IoError, "Failed to read file bytes: {}", path.string());
    }
    return bytes;
}

Result<void> WriteTextFile(const std::filesystem::path& path, std::string_view content) {
    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) {
        return MAKE_ERROR(ErrorCode::IoError, "Failed to write {}", path.string());
    }
    out << content;
    if (!out.good()) {
        return MAKE_ERROR(ErrorCode::IoError, "Failed to flush {}", path.string());
    }
    return {};
}

/// Safe POSIX subprocess runner using pipe() + fork() + execvp() + waitpid() (never invokes /bin/sh).
Result<std::string> RunCommandCapture(const std::vector<std::string>& args) {
    if (args.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Command arguments cannot be empty");
    }

    int pipe_fds[2] = {-1, -1};
    if (::pipe(pipe_fds) != 0) {
        return MAKE_ERROR(ErrorCode::Internal, "Failed to create pipe for compiler process: {}",
                          std::strerror(errno));
    }

    std::vector<std::string> mutable_args = args;
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(mutable_args.size() + 1);
    for (auto& arg : mutable_args) {
        argv_ptrs.push_back(arg.data());
    }
    argv_ptrs.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);
        return MAKE_ERROR(ErrorCode::Internal, "Failed to fork compiler process: {}",
                          std::strerror(errno));
    }

    if (pid == 0) {
        ::close(pipe_fds[0]);
        (void)::dup2(pipe_fds[1], STDOUT_FILENO);
        (void)::dup2(pipe_fds[1], STDERR_FILENO);
        if (pipe_fds[1] > STDERR_FILENO) {
            ::close(pipe_fds[1]);
        }
        ::execvp(argv_ptrs[0], argv_ptrs.data());
        ::_exit(127);
    }

    ::close(pipe_fds[1]);
    std::string output;
    std::array<char, 512> buf{};
    while (true) {
        const ssize_t n = ::read(pipe_fds[0], buf.data(), buf.size());
        if (n > 0) {
            output.append(buf.data(), static_cast<size_t>(n));
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    ::close(pipe_fds[0]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }

    const int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (exit_code == 127) {
        return MAKE_ERROR(ErrorCode::NotFound,
                          "WASM compiler '{}' not found (install clang++/lld or run scripts/setup-dev.sh)",
                          args[0]);
    }
    if (exit_code != 0) {
        return MAKE_ERROR(ErrorCode::Internal,
                          "WASM compilation failed (exit code {}):\n{}",
                          exit_code,
                          output);
    }
    return output;
}

bool IsCppSourcePath(const std::filesystem::path& p) {
    const std::string ext = p.extension().string();
    return ext == ".cpp" || ext == ".cc" || ext == ".cxx";
}

constexpr std::string_view kTemplateCounter = R"cpp(#include "whisk_guest.hpp"

struct Counter {
    whisk::Str name;
    int64_t value;
};

WHISK_TABLE(g_counters, "counters", Counter,
            WHISK_PK(Counter, name),
            WHISK_COL(Counter, value));

WHISK_INIT() {
    if (g_counters.ensure_exists() < 0) {
        return whisk::err("failed to create counters table");
    }
    return whisk::ok();
}

WHISK_FUNC(increment) {
    whisk::Reader args(_args_ptr, _args_len);
    whisk::Str name("default");
    int64_t delta = 1;
    if (!args.Eof()) {
        if (!args.Read(name)) return whisk::err("expected string 'name'");
        if (!args.Eof() && !args.Read(delta)) return whisk::err("expected i64 'delta'");
    }
    if (name.empty()) {
        name = whisk::Str("default");
    }

    if (auto existing = g_counters.find(name)) {
        Counter row = *existing;
        row.value += delta;
        if (g_counters.update(row) < 0) {
            return whisk::err("failed to update counter");
        }
        return whisk::ok(row.value);
    }

    Counter row{name, delta};
    if (g_counters.insert(row) < 0) {
        return whisk::err("failed to insert counter");
    }
    return whisk::ok(row.value);
}

WHISK_FUNC(get) {
    whisk::Reader args(_args_ptr, _args_len);
    whisk::Str name("default");
    if (!args.Eof() && !args.Read(name)) {
        return whisk::err("expected string 'name'");
    }
    if (name.empty()) {
        name = whisk::Str("default");
    }

    auto row = g_counters.find(name);
    if (!row) {
        return whisk::err("counter not found");
    }
    return whisk::ok(row->value);
}

WHISK_FUNC(reset) {
    whisk::Reader args(_args_ptr, _args_len);
    whisk::Str name("default");
    if (!args.Eof() && !args.Read(name)) {
        return whisk::err("expected string 'name'");
    }
    if (name.empty()) {
        name = whisk::Str("default");
    }

    if (g_counters.erase(name) < 0) {
        return whisk::err("failed to delete counter");
    }
    return whisk::ok();
}

WHISK_EXPORT_META(
    whisk::fn_meta<int64_t>("increment", whisk::args(
        whisk::arg<whisk::Str>("name"),
        whisk::arg<int64_t>("delta"))),
    whisk::fn_meta<int64_t>("get", whisk::args(
        whisk::arg<whisk::Str>("name"))),
    whisk::fn_meta<void>("reset", whisk::args(
        whisk::arg<whisk::Str>("name")))
)

WHISK_TEST(increment_and_get) {
    WHISK_ASSERT_EQ(whisk::test::call(increment, "clicks", int64_t{10}), 0);
    WHISK_ASSERT_EQ(whisk::test::result<int64_t>(), int64_t{10});

    WHISK_ASSERT_EQ(whisk::test::call(increment, "clicks", int64_t{5}), 0);
    WHISK_ASSERT_EQ(whisk::test::result<int64_t>(), int64_t{15});

    WHISK_ASSERT_EQ(whisk::test::call(get, "clicks"), 0);
    WHISK_ASSERT_EQ(whisk::test::result<int64_t>(), int64_t{15});
    WHISK_ASSERT_EQ(g_counters.count(), int64_t{1});
    return whisk::ok();
}

WHISK_TEST(erase_counter) {
    Counter row{whisk::Str("temp"), 42};
    WHISK_ASSERT_EQ(g_counters.upsert(row), 0);
    row.value = 99;
    WHISK_ASSERT_EQ(g_counters.upsert(row), 1);
    WHISK_ASSERT_EQ(g_counters.erase("temp"), 1);
    WHISK_ASSERT(!g_counters.find("temp").has_value());
    return whisk::ok();
}
)cpp";

constexpr std::string_view kTemplateDrones = R"cpp(#include "whisk_guest.hpp"

#pragma pack(push, 1)
struct Drone {
    uint64_t id;
    double x;
    double y;
    float battery;
};
#pragma pack(pop)

WHISK_TABLE(g_drones, "drones", Drone,
            WHISK_PK(Drone, id),
            WHISK_COL(Drone, x),
            WHISK_COL(Drone, y),
            WHISK_COL(Drone, battery));

WHISK_INIT() {
    if (g_drones.ensure_exists() < 0) {
        return whisk::err("failed to create drones table");
    }
    return whisk::ok();
}

WHISK_FUNC(spawn) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t id = 0;
    double x = 0.0;
    double y = 0.0;
    float battery = 100.0f;
    if (!args.ReadAll(id, x, y)) {
        return whisk::err("expected (u64 id, f64 x, f64 y[, f32 battery])");
    }
    if (!args.Eof() && !args.Read(battery)) {
        return whisk::err("expected f32 'battery'");
    }

    Drone d{id, x, y, battery};
    if (g_drones.insert(d) < 0) {
        return whisk::err("failed to insert drone");
    }
    return whisk::ok(id);
}

WHISK_FUNC(move) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t id = 0;
    double dx = 0.0;
    double dy = 0.0;
    if (!args.ReadAll(id, dx, dy)) {
        return whisk::err("expected (u64 id, f64 dx, f64 dy)");
    }

    auto found = g_drones.find(id);
    if (!found) {
        return whisk::err("drone not found");
    }
    Drone d = *found;
    d.x += dx;
    d.y += dy;
    d.battery = (d.battery > 0.5f) ? (d.battery - 0.5f) : 0.0f;
    if (g_drones.update(d) < 0) {
        return whisk::err("failed to update drone");
    }
    return whisk::ok(d.battery);
}

WHISK_FUNC(tick) {
    whisk::Reader args(_args_ptr, _args_len);
    double dt = 1.0;
    if (!args.Eof() && !args.Read(dt)) {
        return whisk::err("expected f64 'dt'");
    }

    auto batch = g_drones.load_all<256>();
    if (!batch.ok()) {
        return whisk::err("failed to scan drones");
    }
    for (auto& d : batch) {
        d.x += dt;
        d.y -= 0.25 * dt;
        d.battery = (d.battery > 0.1f) ? (d.battery - 0.1f) : 0.0f;
    }
    if (batch.commit() < 0) {
        return whisk::err("failed to commit drone batch");
    }
    return whisk::ok(static_cast<uint32_t>(batch.size()));
}

WHISK_EXPORT_META(
    whisk::fn_meta<uint64_t>("spawn", whisk::args(
        whisk::arg<uint64_t>("id"),
        whisk::arg<double>("x"),
        whisk::arg<double>("y"),
        whisk::arg<float>("battery"))),
    whisk::fn_meta<float>("move", whisk::args(
        whisk::arg<uint64_t>("id"),
        whisk::arg<double>("dx"),
        whisk::arg<double>("dy"))),
    whisk::fn_meta<uint32_t>("tick", whisk::args(
        whisk::arg<double>("dt")))
)

WHISK_TEST(spawn_and_tick) {
    for (uint64_t i = 1; i <= 3; ++i) {
        Drone d{i, static_cast<double>(i) * 10.0, 0.0, 100.0f};
        WHISK_ASSERT_EQ(g_drones.insert(d), 0);
    }
    WHISK_ASSERT_EQ(g_drones.count(), int64_t{3});

    auto batch = g_drones.load_all<16>();
    WHISK_ASSERT(batch.ok());
    WHISK_ASSERT_EQ(batch.size(), size_t{3});
    for (auto& d : batch) {
        d.x += 2.0;
        d.battery -= 1.0f;
    }
    WHISK_ASSERT_EQ(batch.commit(), 3);

    auto d2 = g_drones.find(uint64_t{2});
    WHISK_ASSERT(d2.has_value());
    WHISK_ASSERT(d2->x > 21.9 && d2->x < 22.1);
    WHISK_ASSERT(d2->battery > 98.9f && d2->battery < 99.1f);
    return whisk::ok();
}

WHISK_TEST(move_single) {
    Drone d{7, 1.0, 2.0, 50.0f};
    WHISK_ASSERT_EQ(g_drones.insert(d), 0);
    auto found = g_drones.find(uint64_t{7});
    WHISK_ASSERT(found.has_value());
    found->x += 4.5;
    found->y -= 1.5;
    WHISK_ASSERT_EQ(g_drones.update(*found), 1);

    auto after = g_drones.find(uint64_t{7});
    WHISK_ASSERT(after.has_value());
    WHISK_ASSERT(after->x > 5.4 && after->x < 5.6);
    WHISK_ASSERT(after->y > 0.4 && after->y < 0.6);
    return whisk::ok();
}
)cpp";

constexpr std::string_view kTemplatePhysics = R"cpp(#include "whisk_guest.hpp"

#pragma pack(push, 1)
struct Body {
    uint64_t id;
    double x;
    double y;
    double vx;
    double vy;
    double mass;
};
#pragma pack(pop)

WHISK_TABLE(g_bodies, "bodies", Body,
            WHISK_PK_AUTO(Body, id),
            WHISK_COL(Body, x),
            WHISK_COL(Body, y),
            WHISK_COL(Body, vx),
            WHISK_COL(Body, vy),
            WHISK_COL(Body, mass));

WHISK_INIT() {
    if (g_bodies.ensure_exists() < 0) {
        return whisk::err("failed to create bodies table");
    }
    return whisk::ok();
}

WHISK_FUNC(add_body) {
    whisk::Reader args(_args_ptr, _args_len);
    double x = 0.0;
    double y = 0.0;
    double vx = 0.0;
    double vy = 0.0;
    double mass = 1.0;
    if (!args.ReadAll(x, y, vx, vy, mass)) {
        return whisk::err("expected (f64 x, f64 y, f64 vx, f64 vy, f64 mass)");
    }

    Body b{0, x, y, vx, vy, (mass > 0.0) ? mass : 1.0};
    if (g_bodies.insert(b) < 0) {
        return whisk::err("failed to insert body");
    }
    return whisk::ok(b.id);
}

WHISK_FUNC(step) {
    whisk::Reader args(_args_ptr, _args_len);
    double dt = 0.016;
    double gravity = -9.81;
    if (!args.Eof()) {
        if (!args.Read(dt)) return whisk::err("expected f64 'dt'");
        if (!args.Eof() && !args.Read(gravity)) return whisk::err("expected f64 'gravity'");
    }

    auto batch = g_bodies.load_all<256>();
    if (!batch.ok()) {
        return whisk::err("failed to scan bodies");
    }
    for (auto& b : batch) {
        b.vy += gravity * dt;
        b.x += b.vx * dt;
        b.y += b.vy * dt;
        if (b.y < 0.0) {
            b.y = 0.0;
            b.vy = -b.vy * 0.8;
        }
    }
    if (batch.commit() < 0) {
        return whisk::err("failed to commit bodies batch");
    }
    return whisk::ok(static_cast<uint32_t>(batch.size()));
}

WHISK_FUNC(apply_impulse) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t id = 0;
    double ix = 0.0;
    double iy = 0.0;
    if (!args.ReadAll(id, ix, iy)) {
        return whisk::err("expected (u64 id, f64 ix, f64 iy)");
    }

    auto found = g_bodies.find(id);
    if (!found) {
        return whisk::err("body not found");
    }
    Body b = *found;
    const double inv_mass = (b.mass > 0.0) ? (1.0 / b.mass) : 1.0;
    b.vx += ix * inv_mass;
    b.vy += iy * inv_mass;
    if (g_bodies.update(b) < 0) {
        return whisk::err("failed to update body");
    }
    return whisk::ok(b.vy);
}

WHISK_EXPORT_META(
    whisk::fn_meta<uint64_t>("add_body", whisk::args(
        whisk::arg<double>("x"),
        whisk::arg<double>("y"),
        whisk::arg<double>("vx"),
        whisk::arg<double>("vy"),
        whisk::arg<double>("mass"))),
    whisk::fn_meta<uint32_t>("step", whisk::args(
        whisk::arg<double>("dt"),
        whisk::arg<double>("gravity"))),
    whisk::fn_meta<double>("apply_impulse", whisk::args(
        whisk::arg<uint64_t>("id"),
        whisk::arg<double>("ix"),
        whisk::arg<double>("iy")))
)

WHISK_TEST(auto_inc_and_step) {
    Body b{0, 0.0, 10.0, 2.0, 0.0, 1.0};
    WHISK_ASSERT_EQ(g_bodies.insert(b), 0);
    WHISK_ASSERT(b.id >= uint64_t{1});

    auto batch = g_bodies.load_all<16>();
    WHISK_ASSERT(batch.ok());
    WHISK_ASSERT_EQ(batch.size(), size_t{1});
    const double dt = 0.5;
    batch[0].vy += -10.0 * dt;
    batch[0].x += batch[0].vx * dt;
    batch[0].y += batch[0].vy * dt;
    WHISK_ASSERT_EQ(batch.commit(), 1);

    auto after = g_bodies.find(b.id);
    WHISK_ASSERT(after.has_value());
    WHISK_ASSERT(after->x > 0.9 && after->x < 1.1);
    WHISK_ASSERT(after->y > 7.4 && after->y < 7.6);
    WHISK_ASSERT(after->vy < -4.9 && after->vy > -5.1);
    return whisk::ok();
}

WHISK_TEST(ground_bounce) {
    Body b{0, 0.0, 0.01, 0.0, -5.0, 1.0};
    WHISK_ASSERT_EQ(g_bodies.insert(b), 0);

    auto batch = g_bodies.load_all<16>();
    WHISK_ASSERT(batch.ok());
    WHISK_ASSERT_EQ(batch.size(), size_t{1});
    batch[0].y += batch[0].vy * 0.1;
    if (batch[0].y < 0.0) {
        batch[0].y = 0.0;
        batch[0].vy = -batch[0].vy * 0.8;
    }
    WHISK_ASSERT_EQ(batch.commit(), 1);

    auto after = g_bodies.find(b.id);
    WHISK_ASSERT(after.has_value());
    WHISK_ASSERT_EQ(after->y, 0.0);
    WHISK_ASSERT(after->vy > 3.9 && after->vy < 4.1);
    return whisk::ok();
}
)cpp";

constexpr std::string_view kTemplateChat = R"cpp(#include "whisk_guest.hpp"

struct Session {
    uint64_t session_id;
    whisk::Str nickname;
    int64_t joined_ms;
};

struct ChatMessage {
    uint64_t id;
    uint64_t sender_id;
    whisk::Str sender;
    whisk::Str body;
    int64_t sent_ms;
};

WHISK_TABLE(g_sessions, "sessions", Session,
            WHISK_PK(Session, session_id),
            WHISK_COL(Session, nickname),
            WHISK_COL(Session, joined_ms));

WHISK_TABLE(g_messages, "messages", ChatMessage,
            WHISK_PK_AUTO(ChatMessage, id),
            WHISK_COL(ChatMessage, sender_id),
            WHISK_COL(ChatMessage, sender),
            WHISK_COL(ChatMessage, body),
            WHISK_COL(ChatMessage, sent_ms));

WHISK_INIT() {
    if (g_sessions.ensure_exists() < 0) {
        return whisk::err("failed to create sessions table");
    }
    if (g_messages.ensure_exists(
            WHISK_INDEX("idx_messages_sender", "sender_id", whisk::IndexKind::BTree)) < 0) {
        return whisk::err("failed to create messages table");
    }
    whisk::LogInfo("chat presence module initialized");
    return whisk::ok();
}

WHISK_ON_CONNECT() {
    const uint64_t sid = whisk::CallerId();
    Session s{sid, whisk::Str("anon"), whisk::NowMs()};
    if (g_sessions.upsert(s) < 0) {
        return whisk::err("failed to record session connect");
    }
    whisk::FmtBuf<128> log;
    log.str("session connected: id=").u64(sid);
    whisk::LogInfo(log.view());
    return whisk::ok();
}

WHISK_ON_DISCONNECT() {
    const uint64_t sid = whisk::CallerId();
    (void)g_sessions.erase(sid);
    whisk::FmtBuf<128> log;
    log.str("session disconnected: id=").u64(sid);
    whisk::LogInfo(log.view());
    return whisk::ok();
}

WHISK_FUNC(set_nick) {
    whisk::Reader args(_args_ptr, _args_len);
    whisk::Str nick;
    if (!args.Read(nick) || nick.empty()) {
        return whisk::err("expected non-empty string 'nick'");
    }
    const uint64_t sid = whisk::CallerId();
    Session s{sid, nick, whisk::NowMs()};
    if (g_sessions.upsert(s) < 0) {
        return whisk::err("failed to update nickname");
    }
    return whisk::ok(sid);
}

WHISK_FUNC(send_message) {
    whisk::Reader args(_args_ptr, _args_len);
    whisk::Str body;
    if (!args.Read(body) || body.empty()) {
        return whisk::err("expected non-empty string 'body'");
    }
    const uint64_t sid = whisk::CallerId();
    whisk::Str sender("anon");
    if (auto sess = g_sessions.find(sid)) {
        sender = sess->nickname;
    }
    ChatMessage msg{0, sid, sender, body, whisk::NowMs()};
    if (g_messages.insert(msg) < 0) {
        return whisk::err("failed to insert chat message");
    }
    whisk::FmtBuf<160> log;
    log.str("msg #").u64(msg.id).str(" from ").str(sender);
    whisk::LogInfo(log.view());
    return whisk::ok(msg.id);
}

WHISK_FUNC(online_count) {
    return whisk::ok(static_cast<uint64_t>(g_sessions.count()));
}

WHISK_EXPORT_META(
    whisk::fn_meta<uint64_t>("set_nick", whisk::args(
        whisk::arg<whisk::Str>("nick"))),
    whisk::fn_meta<uint64_t>("send_message", whisk::args(
        whisk::arg<whisk::Str>("body"))),
    whisk::fn_meta<uint64_t>("online_count")
)

WHISK_TEST(presence_and_messages) {
    WHISK_ASSERT_EQ(whisk::test::call(__on_connect__), 0);
    WHISK_ASSERT_EQ(whisk::test::call(online_count), 0);
    WHISK_ASSERT_EQ(whisk::test::result<uint64_t>(), uint64_t{1});

    WHISK_ASSERT_EQ(whisk::test::call(set_nick, "alice"), 0);
    WHISK_ASSERT_EQ(whisk::test::call(send_message, "hello whiskdb"), 0);
    const uint64_t msg_id = whisk::test::result<uint64_t>();
    WHISK_ASSERT(msg_id >= uint64_t{1});

    auto stored = g_messages.find(msg_id);
    WHISK_ASSERT(stored.has_value());
    WHISK_ASSERT(stored->sender == "alice");
    WHISK_ASSERT(stored->body == "hello whiskdb");

    WHISK_ASSERT_EQ(whisk::test::call(__on_disconnect__), 0);
    WHISK_ASSERT_EQ(whisk::test::call(online_count), 0);
    WHISK_ASSERT_EQ(whisk::test::result<uint64_t>(), uint64_t{0});
    return whisk::ok();
}
)cpp";

constexpr std::string_view kGitignoreContent =
    "build/\n"
    "*.wasm\n"
    "*.cwasm\n"
    "data/\n";

Result<std::string_view> ResolveTemplateSource(std::string_view template_name) {
    if (template_name.empty() || template_name == "counter") {
        return kTemplateCounter;
    }
    if (template_name == "drones") {
        return kTemplateDrones;
    }
    if (template_name == "physics") {
        return kTemplatePhysics;
    }
    if (template_name == "chat") {
        return kTemplateChat;
    }
    return MAKE_ERROR(ErrorCode::InvalidArgument,
                      "Unknown template '{}' (expected: counter, drones, physics, chat)",
                      template_name);
}

} // namespace

Result<InitResult> InitProject(const std::filesystem::path& project_dir,
                               std::string_view template_name,
                               bool force) {
    if (project_dir.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Project directory must not be empty");
    }

    auto tmpl_src = ResolveTemplateSource(template_name);
    if (!tmpl_src) {
        return std::unexpected(tmpl_src.error());
    }
    const std::string resolved_tmpl = template_name.empty() ? "counter" : std::string(template_name);

    const std::filesystem::path manifest_path = project_dir / kManifestFilename;
    std::error_code ec;
    if (std::filesystem::exists(manifest_path, ec) && !force) {
        return MAKE_ERROR(ErrorCode::AlreadyExists,
                          "{} already exists in {} (pass --force to overwrite)",
                          kManifestFilename,
                          project_dir.string());
    }

    const std::filesystem::path src_dir = project_dir / "src";
    std::filesystem::create_directories(src_dir, ec);
    if (ec) {
        return MAKE_ERROR(ErrorCode::IoError,
                          "Failed to create project directories at {}: {}",
                          src_dir.string(),
                          ec.message());
    }

    std::string module_name = DeriveModuleName(project_dir);
    const std::filesystem::path entry_path = src_dir / "module.cpp";
    const std::filesystem::path gitignore_path = project_dir / ".gitignore";

    const std::string manifest_content = std::format(
        "[module]\n"
        "name = \"{}\"\n"
        "entry = \"src/module.cpp\"\n"
        "output = \"build/{}.wasm\"\n",
        module_name,
        module_name);

    if (auto r = WriteTextFile(manifest_path, manifest_content); !r) {
        return std::unexpected(r.error());
    }
    if (auto r = WriteTextFile(entry_path, *tmpl_src); !r) {
        return std::unexpected(r.error());
    }
    if (auto r = WriteTextFile(gitignore_path, kGitignoreContent); !r) {
        return std::unexpected(r.error());
    }

    InitResult result;
    result.project_dir = project_dir;
    result.module_name = std::move(module_name);
    result.template_name = resolved_tmpl;
    result.manifest_path = manifest_path;
    result.entry_path = entry_path;
    result.gitignore_path = gitignore_path;
    return result;
}

Result<BuildResult> BuildProject(
    const std::filesystem::path& project_dir,
    const std::optional<std::filesystem::path>& sdk_include_override,
    bool debug) {
    std::string module_name;
    std::filesystem::path entry_path;
    std::filesystem::path output_path;

    std::error_code ec;
    std::filesystem::path resolved_target = project_dir;
    if (resolved_target.filename() == kManifestFilename) {
        resolved_target = resolved_target.has_parent_path() ? resolved_target.parent_path() : std::filesystem::path(".");
    }

    const bool is_prebuilt_wasm =
        resolved_target.extension() == ".wasm" ||
        (std::filesystem::is_regular_file(resolved_target, ec) &&
         resolved_target.extension() == ".wasm");

    const bool is_single_cpp =
        !is_prebuilt_wasm &&
        (IsCppSourcePath(resolved_target) ||
         (std::filesystem::is_regular_file(resolved_target, ec) &&
          !std::filesystem::is_directory(resolved_target, ec)));

    uint64_t compile_ms = 0;
    if (is_prebuilt_wasm) {
        if (!std::filesystem::exists(resolved_target, ec)) {
            return MAKE_ERROR(ErrorCode::NotFound, "WASM file not found: {}", resolved_target.string());
        }
        entry_path = resolved_target;
        output_path = resolved_target;
        module_name = SanitizeModuleName(resolved_target.stem().string());
    } else if (is_single_cpp) {
        if (!std::filesystem::exists(resolved_target, ec)) {
            return MAKE_ERROR(ErrorCode::NotFound, "Source file not found: {}", resolved_target.string());
        }
        entry_path = resolved_target;
        module_name = SanitizeModuleName(entry_path.stem().string());
        output_path = entry_path;
        output_path.replace_extension(".wasm");
    } else {
        const std::filesystem::path manifest_path = resolved_target / kManifestFilename;
        auto manifest_res = ParseManifest(manifest_path);
        if (!manifest_res) {
            return std::unexpected(manifest_res.error());
        }
        const Manifest& manifest = *manifest_res;
        module_name = manifest.name;
        entry_path = resolved_target / manifest.entry;
        output_path = resolved_target / manifest.output;

        if (!std::filesystem::exists(entry_path, ec)) {
            return MAKE_ERROR(ErrorCode::NotFound,
                              "Entry source file not found: {}",
                              entry_path.string());
        }
    }

    if (!is_prebuilt_wasm) {
        auto sdk_res = DiscoverSdkIncludeDir(sdk_include_override);
        if (!sdk_res) {
            return std::unexpected(sdk_res.error());
        }

        if (output_path.has_parent_path()) {
            std::filesystem::create_directories(output_path.parent_path(), ec);
            if (ec) {
                return MAKE_ERROR(ErrorCode::IoError,
                                  "Failed to create output directory {}: {}",
                                  output_path.parent_path().string(),
                                  ec.message());
            }
        }

        const std::string clangxx = LocateWasmClangxx();
        std::vector<std::string> argv = {
            clangxx,
            "--target=wasm32",
            "-std=c++23",
        };
        if (debug) {
            argv.push_back("-O1");
            argv.push_back("-g");
        } else {
            argv.push_back("-O3");
        }
        argv.push_back("-mbulk-memory");
        argv.push_back("-msimd128");
        argv.push_back("-nostdlib");
        argv.push_back("-fno-exceptions");
        argv.push_back("-fno-rtti");
        argv.push_back("-Wl,--no-entry");
        argv.push_back("-Wl,--export-dynamic");
        argv.push_back("-I" + sdk_res->string());
        argv.push_back(entry_path.string());
        argv.push_back("-o");
        argv.push_back(output_path.string());

        const auto t0 = std::chrono::steady_clock::now();
        auto compile_res = RunCommandCapture(argv);
        const auto t1 = std::chrono::steady_clock::now();
        if (!compile_res) {
            return std::unexpected(compile_res.error());
        }
        compile_ms = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());
    }

    auto wasm_bytes_res = ReadBinaryFile(output_path);
    if (!wasm_bytes_res) {
        return std::unexpected(wasm_bytes_res.error());
    }
    const std::vector<uint8_t>& wasm_bytes = *wasm_bytes_res;

    WasmConfig validate_cfg{};
    validate_cfg.max_exec_ms = 2000;
    auto runtime_res = WasmRuntime::Create(validate_cfg);
    if (!runtime_res) {
        return std::unexpected(runtime_res.error());
    }

    ModuleRegistry validator(**runtime_res);
    auto restore_res = validator.RestoreModule(module_name, 1, "", wasm_bytes, 0);
    if (!restore_res) {
        return MAKE_ERROR(ErrorCode::WasmError,
                          "Produced WASM binary failed validation: {}",
                          restore_res.error().Message());
    }

    const PersistentModule* mod = validator.Find(module_name);
    if (mod == nullptr) {
        return MAKE_ERROR(ErrorCode::Internal, "Validated module missing from registry");
    }

    const bool has_valid_abi =
        mod->has_direct_abi_ptrs ||
        (mod->alloc_fn.has_value() && mod->result_ptr_fn.has_value() && mod->result_len_fn.has_value());
    if (!has_valid_abi) {
        return MAKE_ERROR(
            ErrorCode::WasmError,
            "Compiled module is missing WhiskDB ABI exports (whisk_abi_layout or whisk_alloc/whisk_result_ptr/whisk_result_len)");
    }

    BuildResult result;
    result.module_name = std::move(module_name);
    result.entry_path = std::move(entry_path);
    result.output_path = std::move(output_path);
    result.binary_size = static_cast<idx_t>(wasm_bytes.size());
    result.compile_ms = compile_ms;
    result.exported_funcs = mod->exported_funcs;
    result.test_funcs = mod->test_funcs;
    result.func_metas = mod->func_metas;
    std::sort(result.exported_funcs.begin(), result.exported_funcs.end());
    std::sort(result.test_funcs.begin(), result.test_funcs.end());
    return result;
}

Result<TestSummary> TestProject(
    const std::filesystem::path& project_dir,
    const std::optional<std::filesystem::path>& sdk_include_override) {
    auto build_res = BuildProject(project_dir, sdk_include_override, false);
    if (!build_res) {
        return std::unexpected(build_res.error());
    }

    auto wasm_bytes_res = ReadBinaryFile(build_res->output_path);
    if (!wasm_bytes_res) {
        return std::unexpected(wasm_bytes_res.error());
    }
    const std::vector<uint8_t>& wasm_bytes = *wasm_bytes_res;

    // Discover test_* exports and verify __init__ on a fresh ephemeral engine
    std::vector<std::string> test_funcs;
    {
        auto probe_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
        if (!probe_res) {
            return std::unexpected(probe_res.error());
        }
        auto pub_res = (*probe_res)->PublishModule(build_res->module_name, wasm_bytes);
        if (!pub_res) {
            return std::unexpected(pub_res.error());
        }
        test_funcs = (*probe_res)->ListModuleTestFuncs(build_res->module_name);
        std::sort(test_funcs.begin(), test_funcs.end());
    }

    TestSummary summary;
    summary.module_name = build_res->module_name;
    summary.total = static_cast<idx_t>(test_funcs.size());
    summary.results.reserve(test_funcs.size());

    for (const auto& fn : test_funcs) {
        TestCaseResult tc;
        tc.name = fn;

        auto engine_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
        if (!engine_res) {
            tc.passed = false;
            tc.error = engine_res.error().Message();
            ++summary.failed;
            summary.results.push_back(std::move(tc));
            continue;
        }
        auto& engine = *engine_res;

        auto pub_res = engine->PublishModule(build_res->module_name, wasm_bytes);
        if (!pub_res) {
            tc.passed = false;
            tc.error = pub_res.error().Message();
            ++summary.failed;
            summary.results.push_back(std::move(tc));
            continue;
        }

        const auto t0 = std::chrono::steady_clock::now();
        auto call_res = engine->CallWhiskTest(build_res->module_name, fn);
        const auto t1 = std::chrono::steady_clock::now();
        tc.exec_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
        summary.total_exec_us += tc.exec_us;

        if (call_res) {
            tc.passed = true;
            tc.output_bytes = std::move(*call_res);
            ++summary.passed;
        } else {
            tc.passed = false;
            tc.error = call_res.error().Message().empty()
                           ? std::string(ToString(call_res.error().Code()))
                           : call_res.error().Message();
            ++summary.failed;
        }
        summary.results.push_back(std::move(tc));
    }

    return summary;
}

} // namespace database
