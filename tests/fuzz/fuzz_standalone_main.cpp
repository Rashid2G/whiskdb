#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size);

namespace {

constexpr size_t kDefaultMutatedRuns = 16;
constexpr size_t kMaxMutatedBytes = 4096;

class SplitMix64 {
public:
    explicit SplitMix64(uint64_t seed) noexcept : state_(seed) {}

    uint64_t Next() noexcept {
        uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31U);
    }

private:
    uint64_t state_{0};
};

bool ReadFileBytes(const std::filesystem::path& path, std::vector<uint8_t>& out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        return false;
    }
    const std::streamoff file_size = ifs.tellg();
    if (file_size < 0) {
        return false;
    }
    out.resize(static_cast<size_t>(file_size));
    ifs.seekg(0, std::ios::beg);
    if (file_size > 0) {
        ifs.read(reinterpret_cast<char*>(out.data()), file_size);
    }
    return ifs.good() || ifs.eof();
}

void CollectInputPaths(const std::filesystem::path& input_path,
                       std::vector<std::filesystem::path>& out_files) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(input_path, ec)) {
        out_files.push_back(input_path);
        return;
    }
    if (std::filesystem::is_directory(input_path, ec)) {
        std::vector<std::filesystem::path> dir_files;
        for (const auto& entry : std::filesystem::directory_iterator(input_path, ec)) {
            std::error_code entry_ec;
            if (entry.is_regular_file(entry_ec)) {
                dir_files.push_back(entry.path());
            }
        }
        std::sort(dir_files.begin(), dir_files.end());
        out_files.insert(out_files.end(), dir_files.begin(), dir_files.end());
    }
}

bool ParseRunsFlag(std::string_view arg, uint64_t& out_runs) {
    constexpr std::string_view kPrefix = "-runs=";
    if (!arg.starts_with(kPrefix)) {
        return false;
    }
    const std::string_view num_str = arg.substr(kPrefix.size());
    if (num_str.empty()) {
        return false;
    }
    uint64_t val = 0;
    for (const char ch : num_str) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        val = val * 10ULL + static_cast<uint64_t>(ch - '0');
    }
    out_runs = val;
    return true;
}

void MutateBuffer(std::vector<uint8_t>& buf, SplitMix64& rng) {
    const uint64_t op = rng.Next() % 5U;
    if (buf.empty() || op == 0U) {
        const size_t new_len = static_cast<size_t>(rng.Next() % 128U) + 1U;
        buf.resize(new_len);
        for (uint8_t& b : buf) {
            b = static_cast<uint8_t>(rng.Next() & 0xFFU);
        }
        return;
    }
    if (op == 1U) {
        // Flip a random bit
        const size_t idx = static_cast<size_t>(rng.Next() % buf.size());
        buf[idx] ^= static_cast<uint8_t>(1U << (rng.Next() % 8U));
    } else if (op == 2U) {
        // Overwrite a random byte
        const size_t idx = static_cast<size_t>(rng.Next() % buf.size());
        buf[idx] = static_cast<uint8_t>(rng.Next() & 0xFFU);
    } else if (op == 3U && buf.size() < kMaxMutatedBytes) {
        // Insert a random byte
        const size_t idx = static_cast<size_t>(rng.Next() % (buf.size() + 1U));
        buf.insert(buf.begin() + static_cast<std::ptrdiff_t>(idx),
                   static_cast<uint8_t>(rng.Next() & 0xFFU));
    } else if (buf.size() > 1U) {
        // Truncate or delete a byte
        const size_t idx = static_cast<size_t>(rng.Next() % buf.size());
        buf.erase(buf.begin() + static_cast<std::ptrdiff_t>(idx));
    }
}

} // namespace

int main(int argc, char** argv) {
    bool has_runs_flag = false;
    uint64_t runs = 0;
    std::vector<std::filesystem::path> input_files;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (ParseRunsFlag(arg, runs)) {
            has_runs_flag = true;
            continue;
        }
        if (arg.starts_with('-')) {
            // Gracefully ignore other libFuzzer flags (e.g. -max_total_time=..., -artifact_prefix=...)
            continue;
        }
        CollectInputPaths(std::filesystem::path(arg), input_files);
    }

    std::vector<std::vector<uint8_t>> seeds;
    seeds.reserve(input_files.size());
    for (const auto& file_path : input_files) {
        std::vector<uint8_t> bytes;
        if (!ReadFileBytes(file_path, bytes)) {
            std::cerr << "Warning: failed to read corpus file: " << file_path.string() << '\n';
            continue;
        }
        LLVMFuzzerTestOneInput(bytes.empty() ? nullptr : bytes.data(), bytes.size());
        seeds.push_back(std::move(bytes));
    }

    uint64_t mutated_iters = 0;
    if (has_runs_flag) {
        mutated_iters = runs;
    } else if (seeds.empty()) {
        mutated_iters = kDefaultMutatedRuns;
    }

    SplitMix64 rng(0x574849534B4442ULL);
    std::vector<uint8_t> scratch;
    for (uint64_t iter = 0; iter < mutated_iters; ++iter) {
        if (!seeds.empty()) {
            scratch = seeds[static_cast<size_t>(rng.Next() % seeds.size())];
        } else {
            scratch.clear();
        }
        MutateBuffer(scratch, rng);
        LLVMFuzzerTestOneInput(scratch.empty() ? nullptr : scratch.data(), scratch.size());
    }

    return 0;
}
