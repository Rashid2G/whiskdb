// whisk: full developer & interactive CLI tool for WhiskDB v2.
#include "cli/dev_workflow.hpp"
#include "client/table_format.hpp"
#include "client/whisk_client.hpp"
#include "sql/sql_frontend.hpp"
#include "store/wbin.hpp"
#include "wasm/module_registry.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#ifndef WHISKDB_VERSION
#define WHISKDB_VERSION "0.2.0"
#endif

using namespace database;

namespace {

volatile std::sig_atomic_t g_watch_stop = 0;

void OnWatchSignal(int) {
    g_watch_stop = 1;
}

struct WatchSignalGuard {
    using Handler = void (*)(int);
    Handler prev_sigint{SIG_DFL};

    WatchSignalGuard() noexcept {
        g_watch_stop = 0;
        prev_sigint = std::signal(SIGINT, OnWatchSignal);
    }
    ~WatchSignalGuard() noexcept {
        std::signal(SIGINT, prev_sigint);
    }
};

// -----------------------------------------------------------------------------
// General String, Flag, File & Formatting Utilities
// -----------------------------------------------------------------------------
std::string_view Trim(std::string_view sv) noexcept {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return sv;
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

constexpr std::string_view IndexKindName(IndexKind k) noexcept {
    switch (k) {
        case IndexKind::UniqueDirect: return "unique_direct";
        case IndexKind::UniqueHash:   return "unique_hash";
        case IndexKind::Hash:         return "hash";
        case IndexKind::UniqueBTree:  return "unique_btree";
        case IndexKind::BTree:        return "btree";
    }
    return "unknown";
}

void PrintWithNewline(std::string_view s) {
    if (s.empty()) return;
    std::print("{}", s);
    if (s.back() != '\n') std::println("");
}

std::string ErrorText(const Error& err) {
    return err.Message().empty() ? err.ToString() : err.Message();
}

std::string JsonQuote(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += std::format("\\u{:04x}", static_cast<unsigned>(c));
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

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

int HexNibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

Result<std::vector<uint8_t>> DecodeHex(std::string_view hex) {
    hex = Trim(hex);
    if (hex.starts_with("0x") || hex.starts_with("0X")) {
        hex.remove_prefix(2);
    }
    std::string cleaned;
    cleaned.reserve(hex.size());
    for (char c : hex) {
        if (std::isspace(static_cast<unsigned char>(c))) continue;
        cleaned.push_back(c);
    }
    if ((cleaned.size() % 2) != 0) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Hex payload must have an even number of digits");
    }
    std::vector<uint8_t> out;
    out.reserve(cleaned.size() / 2);
    for (size_t i = 0; i < cleaned.size(); i += 2) {
        const int hi = HexNibble(cleaned[i]);
        const int lo = HexNibble(cleaned[i + 1]);
        if (hi < 0 || lo < 0) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid hex digit at offset {}", i);
        }
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return out;
}

bool IsPrintableUtf8(std::span<const uint8_t> bytes) noexcept {
    size_t i = 0;
    while (i < bytes.size()) {
        const uint8_t c = bytes[i];
        if (c < 0x80) {
            if (c < 0x20 && c != '\t' && c != '\n' && c != '\r') return false;
            if (c == 0x7F) return false;
            ++i;
        } else if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= bytes.size() || (bytes[i + 1] & 0xC0) != 0x80) return false;
            const uint32_t cp = ((c & 0x1F) << 6) | (bytes[i + 1] & 0x3F);
            if (cp < 0x80) return false;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= bytes.size() || (bytes[i + 1] & 0xC0) != 0x80 || (bytes[i + 2] & 0xC0) != 0x80) {
                return false;
            }
            const uint32_t cp = ((c & 0x0F) << 12) | ((bytes[i + 1] & 0x3F) << 6) | (bytes[i + 2] & 0x3F);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= bytes.size() || (bytes[i + 1] & 0xC0) != 0x80 ||
                (bytes[i + 2] & 0xC0) != 0x80 || (bytes[i + 3] & 0xC0) != 0x80) {
                return false;
            }
            const uint32_t cp = ((c & 0x07) << 18) | ((bytes[i + 1] & 0x3F) << 12) |
                                ((bytes[i + 2] & 0x3F) << 6) | (bytes[i + 3] & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

std::string FormatValueJson(const Value& v) {
    return std::visit(
        [](const auto& val) -> std::string {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, std::monostate>) {
                return "null";
            } else if constexpr (std::is_same_v<T, bool>) {
                return val ? "true" : "false";
            } else if constexpr (std::is_same_v<T, int32_t> || std::is_same_v<T, int64_t> ||
                                 std::is_same_v<T, uint32_t> || std::is_same_v<T, uint64_t>) {
                return std::to_string(val);
            } else if constexpr (std::is_same_v<T, float> || std::is_same_v<T, double>) {
                if (!std::isfinite(val)) return "null";
                return std::format("{:.12g}", val);
            } else if constexpr (std::is_same_v<T, std::string>) {
                return JsonQuote(val);
            } else {
                return JsonQuote("0x" + EncodeHex(val));
            }
        },
        v);
}

std::string FormatRowInline(const TableSchema& schema, const std::vector<Value>& row) {
    std::string out = "{";
    for (size_t c = 0; c < schema.columns.size() && c < row.size(); ++c) {
        if (c > 0) out += ", ";
        out += schema.columns[c].name;
        out += "=";
        if (std::holds_alternative<std::string>(row[c])) {
            out += JsonQuote(std::get<std::string>(row[c]));
        } else {
            out += FormatValue(row[c]);
        }
    }
    out += "}";
    return out;
}

std::string FormatRowJson(const TableSchema& schema, const std::vector<Value>& row) {
    std::string out = "{";
    for (size_t c = 0; c < schema.columns.size() && c < row.size(); ++c) {
        if (c > 0) out += ",";
        out += JsonQuote(schema.columns[c].name);
        out += ":";
        out += FormatValueJson(row[c]);
    }
    out += "}";
    return out;
}

std::string FormatAsciiTable(std::span<const std::string> headers,
                             const std::vector<std::vector<std::string>>& rows) {
    const size_t ncols = headers.size();
    std::vector<size_t> widths(ncols, 0);
    for (size_t c = 0; c < ncols; ++c) {
        widths[c] = headers[c].size();
    }
    for (const auto& r : rows) {
        for (size_t c = 0; c < ncols && c < r.size(); ++c) {
            widths[c] = std::max(widths[c], r[c].size());
        }
    }

    auto sep = [&]() {
        std::string s = "+";
        for (size_t w : widths) s += std::string(w + 2, '-') + "+";
        s += "\n";
        return s;
    };

    std::string out = sep();
    out += "|";
    for (size_t c = 0; c < ncols; ++c) {
        out += " " + headers[c] + std::string(widths[c] - headers[c].size() + 1, ' ') + "|";
    }
    out += "\n" + sep();
    for (const auto& r : rows) {
        out += "|";
        for (size_t c = 0; c < ncols; ++c) {
            const std::string cell = (c < r.size()) ? r[c] : std::string{};
            out += " " + cell + std::string(widths[c] - cell.size() + 1, ' ') + "|";
        }
        out += "\n";
    }
    out += sep();
    return out;
}

Result<std::vector<uint8_t>> ReadFileBytes(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        return MAKE_ERROR(ErrorCode::IoError, "Cannot open file '{}'", path.string());
    }
    const auto sz = ifs.tellg();
    if (sz < 0) {
        return MAKE_ERROR(ErrorCode::IoError, "Cannot determine size of '{}'", path.string());
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(sz));
    ifs.seekg(0);
    if (sz > 0 && !ifs.read(reinterpret_cast<char*>(bytes.data()), sz)) {
        return MAKE_ERROR(ErrorCode::IoError, "Failed reading '{}'", path.string());
    }
    return bytes;
}

Result<std::string> ReadFileText(const std::filesystem::path& path) {
    std::ifstream ifs(path);
    if (!ifs) {
        return MAKE_ERROR(ErrorCode::IoError, "Cannot open file '{}'", path.string());
    }
    std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (ifs.bad()) {
        return MAKE_ERROR(ErrorCode::IoError, "Failed reading '{}'", path.string());
    }
    return text;
}

std::string FormatFuncSignature(const FuncMeta& m) {
    std::string out = m.name + "(";
    for (size_t i = 0; i < m.args.size(); ++i) {
        if (i > 0) out += ", ";
        out += m.args[i].name + ": " + std::string(ColumnTypeName(m.args[i].type));
    }
    out += ")";
    if (m.return_type) {
        out += " -> ";
        out += ColumnTypeName(*m.return_type);
    }
    return out;
}

// -----------------------------------------------------------------------------
// Zero-Dependency RFC 8259 JSON Value Parser + WBIN Argument Codec
// -----------------------------------------------------------------------------
struct JsonValue {
    enum class Kind : uint8_t { Null, Bool, Number, String, Array, Object };

    Kind kind{Kind::Null};
    bool bool_val{false};
    double num_val{0.0};
    int64_t int_val{0};
    uint64_t uint_val{0};
    bool is_int{false};
    bool is_uint{false};
    std::string str_val;
    std::vector<JsonValue> arr_val;
    std::vector<std::pair<std::string, JsonValue>> obj_val;

    const JsonValue* Find(std::string_view key) const noexcept {
        if (kind != Kind::Object) return nullptr;
        for (const auto& [k, v] : obj_val) {
            if (k == key) return &v;
        }
        return nullptr;
    }
};

class JsonParser {
public:
    explicit JsonParser(std::string_view src) noexcept : src_(src) {}

    Result<JsonValue> Parse() {
        SkipWs();
        auto val = ParseValue(0);
        if (!val) return val;
        SkipWs();
        if (pos_ != src_.size()) {
            return MAKE_ERROR(ErrorCode::InvalidArgument,
                              "Unexpected trailing character '{}' at JSON offset {}",
                              src_[pos_], pos_);
        }
        return val;
    }

private:
    static constexpr int kMaxDepth = 64;

    void SkipWs() noexcept {
        while (pos_ < src_.size() &&
               (src_[pos_] == ' ' || src_[pos_] == '\t' || src_[pos_] == '\n' || src_[pos_] == '\r')) {
            ++pos_;
        }
    }

    static void AppendUtf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    Result<uint16_t> ParseHex4() {
        if (pos_ + 4 > src_.size()) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Truncated \\uXXXX escape in JSON");
        }
        uint16_t val = 0;
        for (int i = 0; i < 4; ++i) {
            const int d = HexNibble(src_[pos_++]);
            if (d < 0) return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid hex escape in JSON");
            val = static_cast<uint16_t>((val << 4) | d);
        }
        return val;
    }

    Result<std::string> ParseString() {
        if (pos_ >= src_.size() || src_[pos_] != '"') {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Expected '\"' at JSON offset {}", pos_);
        }
        ++pos_;
        std::string out;
        while (pos_ < src_.size()) {
            const char c = src_[pos_++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Unescaped control character in JSON string");
            }
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos_ >= src_.size()) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Unterminated escape in JSON string");
            }
            const char esc = src_[pos_++];
            switch (esc) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    auto u1 = ParseHex4();
                    if (!u1) return std::unexpected(u1.error());
                    uint32_t cp = *u1;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (pos_ + 2 > src_.size() || src_[pos_] != '\\' || src_[pos_ + 1] != 'u') {
                            return MAKE_ERROR(ErrorCode::InvalidArgument, "Unpaired high surrogate in JSON string");
                        }
                        pos_ += 2;
                        auto u2 = ParseHex4();
                        if (!u2) return std::unexpected(u2.error());
                        if (*u2 < 0xDC00 || *u2 > 0xDFFF) {
                            return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid low surrogate in JSON string");
                        }
                        cp = 0x10000U + (((cp - 0xD800U) << 10) | (*u2 - 0xDC00U));
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default:
                    return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid JSON escape '\\{}'", esc);
            }
        }
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Unterminated JSON string");
    }

    Result<JsonValue> ParseNumber() {
        const size_t start = pos_;
        bool neg = false;
        if (pos_ < src_.size() && src_[pos_] == '-') {
            neg = true;
            ++pos_;
        }
        if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid JSON number at offset {}", start);
        }
        if (src_[pos_] == '0') {
            ++pos_;
        } else {
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
        }
        bool is_float = false;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid fraction in JSON number at offset {}", start);
            }
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) ++pos_;
            if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid exponent in JSON number at offset {}", start);
            }
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
        }

        const std::string_view tok = src_.substr(start, pos_ - start);
        JsonValue v;
        v.kind = JsonValue::Kind::Number;

        std::string tmp(tok);
        char* end_ptr = nullptr;
        v.num_val = std::strtod(tmp.c_str(), &end_ptr);
        if (end_ptr != tmp.c_str() + tmp.size() || !std::isfinite(v.num_val)) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Out-of-range JSON number '{}'", tok);
        }

        if (!is_float) {
            int64_t iv = 0;
            auto [p1, ec1] = std::from_chars(tok.data(), tok.data() + tok.size(), iv);
            if (ec1 == std::errc{} && p1 == tok.data() + tok.size()) {
                v.is_int = true;
                v.int_val = iv;
            }
            if (!neg) {
                uint64_t uv = 0;
                auto [p2, ec2] = std::from_chars(tok.data(), tok.data() + tok.size(), uv);
                if (ec2 == std::errc{} && p2 == tok.data() + tok.size()) {
                    v.is_uint = true;
                    v.uint_val = uv;
                }
            }
        }
        return v;
    }

    Result<JsonValue> ParseValue(int depth) {
        if (depth > kMaxDepth) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "JSON nesting exceeds maximum depth");
        }
        SkipWs();
        if (pos_ >= src_.size()) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Unexpected end of JSON input");
        }

        const char c = src_[pos_];
        if (c == 'n' && src_.substr(pos_).starts_with("null")) {
            pos_ += 4;
            return JsonValue{};
        }
        if (c == 't' && src_.substr(pos_).starts_with("true")) {
            pos_ += 4;
            JsonValue v;
            v.kind = JsonValue::Kind::Bool;
            v.bool_val = true;
            return v;
        }
        if (c == 'f' && src_.substr(pos_).starts_with("false")) {
            pos_ += 5;
            JsonValue v;
            v.kind = JsonValue::Kind::Bool;
            v.bool_val = false;
            return v;
        }
        if (c == '"') {
            auto s = ParseString();
            if (!s) return std::unexpected(s.error());
            JsonValue v;
            v.kind = JsonValue::Kind::String;
            v.str_val = std::move(*s);
            return v;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return ParseNumber();
        }
        if (c == '[') {
            ++pos_;
            JsonValue v;
            v.kind = JsonValue::Kind::Array;
            SkipWs();
            if (pos_ < src_.size() && src_[pos_] == ']') {
                ++pos_;
                return v;
            }
            while (true) {
                auto elem = ParseValue(depth + 1);
                if (!elem) return elem;
                v.arr_val.push_back(std::move(*elem));
                SkipWs();
                if (pos_ >= src_.size()) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument, "Unterminated JSON array");
                }
                if (src_[pos_] == ']') { ++pos_; return v; }
                if (src_[pos_] != ',') {
                    return MAKE_ERROR(ErrorCode::InvalidArgument, "Expected ',' or ']' in JSON array at offset {}", pos_);
                }
                ++pos_;
            }
        }
        if (c == '{') {
            ++pos_;
            JsonValue v;
            v.kind = JsonValue::Kind::Object;
            SkipWs();
            if (pos_ < src_.size() && src_[pos_] == '}') {
                ++pos_;
                return v;
            }
            while (true) {
                SkipWs();
                auto key = ParseString();
                if (!key) return std::unexpected(key.error());
                SkipWs();
                if (pos_ >= src_.size() || src_[pos_] != ':') {
                    return MAKE_ERROR(ErrorCode::InvalidArgument, "Expected ':' after JSON key '{}'", *key);
                }
                ++pos_;
                auto val = ParseValue(depth + 1);
                if (!val) return val;
                v.obj_val.emplace_back(std::move(*key), std::move(*val));
                SkipWs();
                if (pos_ >= src_.size()) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument, "Unterminated JSON object");
                }
                if (src_[pos_] == '}') { ++pos_; return v; }
                if (src_[pos_] != ',') {
                    return MAKE_ERROR(ErrorCode::InvalidArgument, "Expected ',' or '}}' in JSON object at offset {}", pos_);
                }
                ++pos_;
            }
        }
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Unexpected token '{}' at JSON offset {}", c, pos_);
    }

    std::string_view src_;
    size_t pos_{0};
};

Result<JsonValue> ParseJson(std::string_view src) {
    return JsonParser(src).Parse();
}

Result<void> EncodeJsonValueToWbin(ColumnType type,
                                   const JsonValue& v,
                                   std::string_view arg_name,
                                   WbinWriter& w) {
    switch (type) {
        case ColumnType::Bool:
            if (v.kind != JsonValue::Kind::Bool) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Argument '{}' expects bool", arg_name);
            }
            w.WriteBool(v.bool_val);
            return {};
        case ColumnType::I32:
            if (v.kind != JsonValue::Kind::Number || !v.is_int ||
                v.int_val < std::numeric_limits<int32_t>::min() ||
                v.int_val > std::numeric_limits<int32_t>::max()) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Argument '{}' expects i32 integer", arg_name);
            }
            w.WriteI32(static_cast<int32_t>(v.int_val));
            return {};
        case ColumnType::I64:
            if (v.kind != JsonValue::Kind::Number || !v.is_int) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Argument '{}' expects i64 integer", arg_name);
            }
            w.WriteI64(v.int_val);
            return {};
        case ColumnType::U32:
            if (v.kind != JsonValue::Kind::Number || !v.is_uint ||
                v.uint_val > std::numeric_limits<uint32_t>::max()) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Argument '{}' expects u32 integer", arg_name);
            }
            w.WriteU32(static_cast<uint32_t>(v.uint_val));
            return {};
        case ColumnType::U64:
            if (v.kind != JsonValue::Kind::Number || !v.is_uint) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Argument '{}' expects u64 integer", arg_name);
            }
            w.WriteU64(v.uint_val);
            return {};
        case ColumnType::F32:
            if (v.kind != JsonValue::Kind::Number) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Argument '{}' expects f32 number", arg_name);
            }
            w.WriteF32(static_cast<float>(v.num_val));
            return {};
        case ColumnType::F64:
            if (v.kind != JsonValue::Kind::Number) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Argument '{}' expects f64 number", arg_name);
            }
            w.WriteF64(v.num_val);
            return {};
        case ColumnType::String:
            if (v.kind != JsonValue::Kind::String) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Argument '{}' expects string", arg_name);
            }
            w.WriteString(v.str_val);
            return {};
        case ColumnType::Bytes:
            if (v.kind == JsonValue::Kind::String) {
                auto bytes = DecodeHex(v.str_val);
                if (!bytes) return std::unexpected(bytes.error());
                w.WriteBytes(*bytes);
                return {};
            }
            if (v.kind == JsonValue::Kind::Array) {
                std::vector<uint8_t> bytes;
                bytes.reserve(v.arr_val.size());
                for (const auto& elem : v.arr_val) {
                    if (elem.kind != JsonValue::Kind::Number || !elem.is_uint || elem.uint_val > 255) {
                        return MAKE_ERROR(ErrorCode::InvalidArgument,
                                          "Argument '{}' expects hex string or array of byte integers (0..255)",
                                          arg_name);
                    }
                    bytes.push_back(static_cast<uint8_t>(elem.uint_val));
                }
                w.WriteBytes(bytes);
                return {};
            }
            return MAKE_ERROR(ErrorCode::InvalidArgument,
                              "Argument '{}' expects bytes (hex string or byte array)", arg_name);
    }
    return MAKE_ERROR(ErrorCode::InvalidArgument, "Unsupported argument type for '{}'", arg_name);
}

Result<std::vector<uint8_t>> EncodeJsonArgsToWbin(const FuncMeta& meta, const JsonValue& json) {
    std::vector<uint8_t> out;
    WbinWriter w(out);

    if (meta.args.empty()) {
        if (json.kind == JsonValue::Kind::Null ||
            (json.kind == JsonValue::Kind::Object && json.obj_val.empty()) ||
            (json.kind == JsonValue::Kind::Array && json.arr_val.empty())) {
            return out;
        }
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Function '{}' takes 0 arguments", meta.name);
    }

    if (json.kind == JsonValue::Kind::Object) {
        for (const auto& [k, _] : json.obj_val) {
            const bool known = std::any_of(meta.args.begin(), meta.args.end(),
                                           [&](const FuncArgMeta& a) { return a.name == k; });
            if (!known) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Unknown argument '{}' for function '{}' (expected: {})",
                                  k, meta.name, FormatFuncSignature(meta));
            }
        }
        for (const auto& arg : meta.args) {
            const JsonValue* val = json.Find(arg.name);
            if (!val) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Missing required argument '{}' ({}) for function '{}'",
                                  arg.name, ColumnTypeName(arg.type), meta.name);
            }
            if (auto r = EncodeJsonValueToWbin(arg.type, *val, arg.name, w); !r) {
                return std::unexpected(r.error());
            }
        }
        return out;
    }

    if (json.kind == JsonValue::Kind::Array) {
        if (json.arr_val.size() != meta.args.size()) {
            return MAKE_ERROR(ErrorCode::InvalidArgument,
                              "Function '{}' expects {} argument(s), got {} (signature: {})",
                              meta.name, meta.args.size(), json.arr_val.size(), FormatFuncSignature(meta));
        }
        for (size_t i = 0; i < meta.args.size(); ++i) {
            if (auto r = EncodeJsonValueToWbin(meta.args[i].type, json.arr_val[i], meta.args[i].name, w); !r) {
                return std::unexpected(r.error());
            }
        }
        return out;
    }

    if (meta.args.size() == 1) {
        if (auto r = EncodeJsonValueToWbin(meta.args[0].type, json, meta.args[0].name, w); !r) {
            return std::unexpected(r.error());
        }
        return out;
    }

    return MAKE_ERROR(ErrorCode::InvalidArgument,
                      "Expected JSON object or array for '{}' (signature: {})",
                      meta.name, FormatFuncSignature(meta));
}

std::optional<Value> DecodeReturnBytes(ColumnType ret_type, std::span<const uint8_t> bytes) {
    WbinReader rd(bytes);
    switch (ret_type) {
        case ColumnType::Bool: {
            if (bytes.size() != 1) return std::nullopt;
            return Value{bytes[0] != 0};
        }
        case ColumnType::I32: {
            int32_t v = 0;
            if (bytes.size() != 4 || !rd.ReadI32(v)) return std::nullopt;
            return Value{v};
        }
        case ColumnType::I64: {
            int64_t v = 0;
            if (bytes.size() != 8 || !rd.ReadI64(v)) return std::nullopt;
            return Value{v};
        }
        case ColumnType::U32: {
            uint32_t v = 0;
            if (bytes.size() != 4 || !rd.ReadU32(v)) return std::nullopt;
            return Value{v};
        }
        case ColumnType::U64: {
            uint64_t v = 0;
            if (bytes.size() != 8 || !rd.ReadU64(v)) return std::nullopt;
            return Value{v};
        }
        case ColumnType::F32: {
            float v = 0.0f;
            if (bytes.size() != 4 || !rd.ReadF32(v)) return std::nullopt;
            return Value{v};
        }
        case ColumnType::F64: {
            double v = 0.0;
            if (bytes.size() != 8 || !rd.ReadF64(v)) return std::nullopt;
            return Value{v};
        }
        case ColumnType::String: {
            return Value{std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size())};
        }
        case ColumnType::Bytes: {
            return Value{Blob(bytes.begin(), bytes.end())};
        }
    }
    return std::nullopt;
}

// -----------------------------------------------------------------------------
// SQL Statement Splitter & REPL Termination Detection
// -----------------------------------------------------------------------------
std::vector<std::string> SplitSqlStatements(std::string_view sql) {
    std::vector<std::string> stmts;
    bool in_single = false;
    bool in_double = false;
    bool in_line_comment = false;
    bool in_block_comment = false;

    size_t start = 0;
    for (size_t i = 0; i < sql.size(); ++i) {
        const char c = sql[i];
        const char next = (i + 1 < sql.size()) ? sql[i + 1] : '\0';

        if (in_line_comment) {
            if (c == '\n') in_line_comment = false;
            continue;
        }
        if (in_block_comment) {
            if (c == '*' && next == '/') {
                in_block_comment = false;
                ++i;
            }
            continue;
        }
        if (in_single) {
            if (c == '\'') {
                if (next == '\'') ++i;
                else in_single = false;
            }
            continue;
        }
        if (in_double) {
            if (c == '"') {
                if (next == '"') ++i;
                else in_double = false;
            }
            continue;
        }

        if (c == '-' && next == '-') {
            in_line_comment = true;
            ++i;
            continue;
        }
        if (c == '/' && next == '*') {
            in_block_comment = true;
            ++i;
            continue;
        }
        if (c == '\'') { in_single = true; continue; }
        if (c == '"')  { in_double = true; continue; }
        if (c == ';') {
            std::string_view piece = Trim(sql.substr(start, i - start));
            if (!piece.empty()) stmts.emplace_back(piece);
            start = i + 1;
        }
    }

    if (start < sql.size()) {
        std::string_view tail = Trim(sql.substr(start));
        if (!tail.empty()) stmts.emplace_back(tail);
    }
    return stmts;
}

bool SqlHasTerminator(std::string_view sql) noexcept {
    bool in_single = false;
    bool in_double = false;
    bool in_line_comment = false;
    bool in_block_comment = false;
    char last_sig = '\0';

    for (size_t i = 0; i < sql.size(); ++i) {
        const char c = sql[i];
        const char next = (i + 1 < sql.size()) ? sql[i + 1] : '\0';

        if (in_line_comment) {
            if (c == '\n') in_line_comment = false;
            continue;
        }
        if (in_block_comment) {
            if (c == '*' && next == '/') {
                in_block_comment = false;
                ++i;
            }
            continue;
        }
        if (in_single) {
            if (c == '\'') {
                if (next == '\'') {
                    ++i;
                } else {
                    in_single = false;
                    last_sig = '\'';
                }
            }
            continue;
        }
        if (in_double) {
            if (c == '"') {
                if (next == '"') {
                    ++i;
                } else {
                    in_double = false;
                    last_sig = '"';
                }
            }
            continue;
        }

        if (c == '-' && next == '-') {
            in_line_comment = true;
            ++i;
            continue;
        }
        if (c == '/' && next == '*') {
            in_block_comment = true;
            ++i;
            continue;
        }
        if (c == '\'') { in_single = true; last_sig = '\''; continue; }
        if (c == '"')  { in_double = true; last_sig = '"'; continue; }
        if (!std::isspace(static_cast<unsigned char>(c))) {
            last_sig = c;
        }
    }

    return !in_single && !in_double && !in_block_comment && last_sig == ';';
}

// -----------------------------------------------------------------------------
// Decoded Push Frame & Row Helpers
// -----------------------------------------------------------------------------
std::vector<std::vector<Value>> DecodePackedWbinRows(const TableSchema& schema,
                                                     uint32_t expected_count,
                                                     std::span<const uint8_t> packed,
                                                     std::optional<size_t> limit = std::nullopt) {
    std::vector<std::vector<Value>> rows;
    const size_t cap = limit ? std::min<size_t>(expected_count, *limit) : static_cast<size_t>(expected_count);
    rows.reserve(cap);
    size_t pos = 0;
    for (uint32_t k = 0; k < expected_count && pos < packed.size(); ++k) {
        if (limit && rows.size() >= *limit) break;
        auto rem = packed.subspan(pos);
        auto len = ValidateWbinRow(schema, rem);
        if (!len) break;
        auto vals = DecodeWbinRowToValues(schema, rem.subspan(0, *len));
        if (vals) rows.push_back(std::move(*vals));
        pos += *len;
    }
    return rows;
}

bool IsReadTimeoutError(const Error& err) noexcept {
    if (err.Code() == ErrorCode::Timeout) return true;
    if (err.Code() != ErrorCode::IoError) return false;
    const std::string_view msg = err.Message();
    return msg.find("Read frame header failed") != std::string_view::npos &&
           (msg.find("temporarily unavailable") != std::string_view::npos ||
            msg.find("Try again") != std::string_view::npos ||
            msg.find("would block") != std::string_view::npos ||
            msg.find("timed out") != std::string_view::npos);
}

// -----------------------------------------------------------------------------
// Shared Server Operations (CLI + REPL)
// -----------------------------------------------------------------------------
struct CallInput {
    std::optional<std::string> json_args;
    std::optional<std::string> hex_args;
    std::optional<std::filesystem::path> bin_file;
};

bool RunSqlStatements(WhiskClient& client,
                      std::string_view sql_text,
                      bool json_mode,
                      bool show_timing) {
#ifdef WHISKDB_DISABLE_SQL
    (void)client;
    (void)sql_text;
    (void)json_mode;
    (void)show_timing;
    std::println(stderr, "error: SQL frontend is disabled in this build (-DWHISKDB_ENABLE_SQL=OFF)");
    return false;
#else
    auto stmts = SplitSqlStatements(sql_text);
    if (stmts.empty()) return true;

    const bool multi_json_array = json_mode && stmts.size() > 1;
    if (multi_json_array) std::print("[");

    for (size_t idx = 0; idx < stmts.size(); ++idx) {
        auto r = client.ExecuteSql(stmts[idx]);
        if (!r) {
            if (multi_json_array) std::println("]");
            std::println(stderr, "error: {}", ErrorText(r.error()));
            return false;
        }
        if (json_mode) {
            if (multi_json_array && idx > 0) std::print(",");
            std::string formatted = FormatSqlResultJson(*r);
            if (multi_json_array) {
                while (!formatted.empty() && (formatted.back() == '\n' || formatted.back() == '\r')) {
                    formatted.pop_back();
                }
                std::print("{}", formatted);
            } else {
                PrintWithNewline(formatted);
            }
        } else {
            PrintWithNewline(FormatSqlResult(*r));
            if (show_timing) {
                const uint32_t us = client.LastExecUs();
                std::println("Time: {} us ({:.3f} ms)", us, static_cast<double>(us) / 1000.0);
            }
        }
    }

    if (multi_json_array) std::println("]");
    return true;
#endif
}

bool PrintTables(WhiskClient& client, bool json_mode) {
    auto r = client.ListSchema();
    if (!r) {
        std::println(stderr, "error: {}", r.error().Message());
        return false;
    }

    if (json_mode) {
        std::string out = "[";
        for (size_t i = 0; i < r->size(); ++i) {
            const auto& s = (*r)[i];
            if (i > 0) out += ",";
            const bool has_pk = s.primary_key_col && *s.primary_key_col < s.columns.size();
            std::string pk_name = has_pk ? JsonQuote(s.columns[*s.primary_key_col].name) : "null";
            out += std::format(R"({{"id":{},"name":{},"columns":{},"indexes":{},"primary_key":{}}})",
                               s.id, JsonQuote(s.name), s.columns.size(), s.indexes.size(), pk_name);
        }
        out += "]";
        std::println("{}", out);
        return true;
    }

    if (r->empty()) {
        std::println("(no tables)");
        return true;
    }

    const std::vector<std::string> headers = {"ID", "Table", "Columns", "Indexes", "Primary Key"};
    std::vector<std::vector<std::string>> rows;
    rows.reserve(r->size());
    for (const auto& s : *r) {
        const bool has_pk = s.primary_key_col && *s.primary_key_col < s.columns.size();
        std::string pk = has_pk ? s.columns[*s.primary_key_col].name : "-";
        rows.push_back({
            std::to_string(s.id),
            s.name,
            std::to_string(s.columns.size()),
            std::to_string(s.indexes.size()),
            std::move(pk),
        });
    }
    std::print("{}", FormatAsciiTable(headers, rows));
    return true;
}

bool PrintSchema(WhiskClient& client, std::optional<std::string_view> filter_table, bool json_mode) {
    auto r = client.ListSchema();
    if (!r) {
        std::println(stderr, "error: {}", r.error().Message());
        return false;
    }

    std::vector<const TableSchema*> selected;
    for (const auto& s : *r) {
        if (!filter_table || s.name == *filter_table) {
            selected.push_back(&s);
        }
    }
    if (filter_table && selected.empty()) {
        std::println(stderr, "error: table '{}' not found", *filter_table);
        return false;
    }

    if (json_mode) {
        std::string out = "[";
        for (size_t ti = 0; ti < selected.size(); ++ti) {
            const TableSchema& s = *selected[ti];
            if (ti > 0) out += ",";
            out += std::format(R"({{"id":{},"name":{},"columns":[)", s.id, JsonQuote(s.name));
            for (size_t ci = 0; ci < s.columns.size(); ++ci) {
                const auto& c = s.columns[ci];
                if (ci > 0) out += ",";
                out += std::format(R"({{"name":{},"type":{},"nullable":{},"primary_key":{},"auto_inc":{}}})",
                                   JsonQuote(c.name), JsonQuote(ColumnTypeName(c.type)),
                                   c.nullable ? "true" : "false",
                                   c.primary_key ? "true" : "false",
                                   c.auto_inc ? "true" : "false");
            }
            out += R"(],"indexes":[)";
            for (size_t ii = 0; ii < s.indexes.size(); ++ii) {
                const auto& idx = s.indexes[ii];
                if (ii > 0) out += ",";
                const std::string_view cname =
                    idx.col_id < s.columns.size() ? std::string_view(s.columns[idx.col_id].name) : std::string_view("?");
                out += std::format(R"({{"id":{},"name":{},"column":{},"kind":{}}})",
                                   idx.id, JsonQuote(idx.name), JsonQuote(cname), JsonQuote(IndexKindName(idx.kind)));
            }
            out += "]}";
        }
        out += "]";
        std::println("{}", out);
        return true;
    }

    if (selected.empty()) {
        std::println("(no tables)");
        return true;
    }

    for (size_t ti = 0; ti < selected.size(); ++ti) {
        const TableSchema& s = *selected[ti];
        if (ti > 0) std::println("");
        std::println("Table '{}' (id={}):", s.name, s.id);
        for (const auto& c : s.columns) {
            std::print("  {:20} {}", c.name, ColumnTypeName(c.type));
            if (c.primary_key) std::print(" PRIMARY KEY");
            if (c.auto_inc)    std::print(" AUTO_INC");
            if (c.nullable)    std::print(" NULLABLE");
            std::println("");
        }
        if (!s.indexes.empty()) {
            std::println("  Indexes:");
            for (const auto& idx : s.indexes) {
                const std::string_view cname =
                    idx.col_id < s.columns.size() ? std::string_view(s.columns[idx.col_id].name) : std::string_view("?");
                std::println("    [{}] {} ON {} ({})", idx.id, idx.name, cname, IndexKindName(idx.kind));
            }
        }
    }
    return true;
}

bool PrintIndexes(WhiskClient& client, std::string_view table_name, bool json_mode) {
    auto r = client.ListSchema();
    if (!r) {
        std::println(stderr, "error: {}", r.error().Message());
        return false;
    }
    const TableSchema* target = nullptr;
    for (const auto& s : *r) {
        if (s.name == table_name) { target = &s; break; }
    }
    if (!target) {
        std::println(stderr, "error: table '{}' not found", table_name);
        return false;
    }

    if (json_mode) {
        std::string out = "[";
        for (size_t i = 0; i < target->indexes.size(); ++i) {
            const auto& idx = target->indexes[i];
            if (i > 0) out += ",";
            const std::string_view cname =
                idx.col_id < target->columns.size() ? std::string_view(target->columns[idx.col_id].name) : std::string_view("?");
            out += std::format(R"({{"id":{},"name":{},"column":{},"kind":{}}})",
                               idx.id, JsonQuote(idx.name), JsonQuote(cname), JsonQuote(IndexKindName(idx.kind)));
        }
        out += "]";
        std::println("{}", out);
        return true;
    }

    if (target->indexes.empty()) {
        std::println("(no indexes on '{}')", table_name);
        return true;
    }
    const std::vector<std::string> headers = {"ID", "Index", "Column", "Kind"};
    std::vector<std::vector<std::string>> rows;
    rows.reserve(target->indexes.size());
    for (const auto& idx : target->indexes) {
        const std::string_view cname =
            idx.col_id < target->columns.size() ? std::string_view(target->columns[idx.col_id].name) : std::string_view("?");
        rows.push_back({
            std::to_string(idx.id),
            idx.name,
            std::string(cname),
            std::string(IndexKindName(idx.kind)),
        });
    }
    std::print("{}", FormatAsciiTable(headers, rows));
    return true;
}

bool PrintStats(WhiskClient& client, bool json_mode) {
    auto r = client.Stats();
    if (!r) {
        std::println(stderr, "error: {}", r.error().Message());
        return false;
    }
    if (json_mode) {
        std::println(
            R"({{"current_lsn":{},"durable_lsn":{},"table_count":{},"module_count":{},"active_subscriptions":{},"durability":{},"wal_records_since_checkpoint":{},"allocated_pages":{},"page_bytes":{},"blob_bytes":{},"wasm_memory_bytes":{},"wasm_code_bytes":{}}})",
            r->current_lsn, r->durable_lsn, r->table_count, r->module_count,
            r->active_subscriptions, JsonQuote(ToString(r->durability)), r->wal_records_since_checkpoint,
            r->allocated_pages, r->page_bytes, r->blob_bytes, r->wasm_memory_bytes, r->wasm_code_bytes);
        return true;
    }

    auto fmt_bytes = [](uint64_t bytes) -> std::string {
        if (bytes < 1024ULL) return std::format("{} B", bytes);
        if (bytes < 1024ULL * 1024ULL) {
            return std::format("{:.1f} KiB ({} B)", static_cast<double>(bytes) / 1024.0, bytes);
        }
        return std::format("{:.2f} MiB ({} B)", static_cast<double>(bytes) / (1024.0 * 1024.0), bytes);
    };

    const std::vector<std::string> headers = {"Metric", "Value"};
    const std::vector<std::vector<std::string>> rows = {
        {"current_lsn", std::to_string(r->current_lsn)},
        {"durable_lsn", std::to_string(r->durable_lsn)},
        {"tables", std::to_string(r->table_count)},
        {"modules", std::to_string(r->module_count)},
        {"active_subscriptions", std::to_string(r->active_subscriptions)},
        {"durability", std::string(ToString(r->durability))},
        {"wal_records_since_checkpoint", std::to_string(r->wal_records_since_checkpoint)},
        {"allocated_pages", std::to_string(r->allocated_pages)},
        {"page_memory", fmt_bytes(r->page_bytes)},
        {"blob_memory", fmt_bytes(r->blob_bytes)},
        {"wasm_linear_memory", fmt_bytes(r->wasm_memory_bytes)},
        {"wasm_code_bytes", fmt_bytes(r->wasm_code_bytes)},
    };
    std::print("{}", FormatAsciiTable(headers, rows));
    return true;
}

constexpr std::string_view LogLevelName(uint8_t level) noexcept {
    switch (level) {
        case 0: return "TRACE";
        case 1: return "DEBUG";
        case 2: return "INFO";
        case 3: return "WARN";
        case 4: return "ERROR";
        default: return "INFO";
    }
}

std::string FormatTimestampUtcMs(int64_t ts_ms) {
    int64_t sec_i64 = ts_ms / 1000;
    int64_t ms = ts_ms % 1000;
    if (ms < 0) {
        ms += 1000;
        --sec_i64;
    }
    const std::time_t sec = static_cast<std::time_t>(sec_i64);
    std::tm tm_utc{};
    if (::gmtime_r(&sec, &tm_utc) == nullptr) {
        return std::format("{}ms", ts_ms);
    }
    return std::format("{:04d}-{:02d}-{:02d}T{:02d}:{:02d}:{:02d}.{:03d}Z",
                       tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                       tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec, ms);
}

bool PrintModuleLogs(WhiskClient& client,
                     std::string_view mod_name,
                     uint32_t limit,
                     bool json_mode) {
    auto r = client.GetModuleLogs(mod_name, limit);
    if (!r) {
        std::println(stderr, "error: {}", r.error().Message());
        return false;
    }
    if (json_mode) {
        std::string out = "[";
        for (size_t i = 0; i < r->size(); ++i) {
            if (i > 0) out += ",";
            const auto& e = (*r)[i];
            out += std::format(R"({{"timestamp_ms":{},"level":{},"message":{}}})",
                               e.timestamp_ms, JsonQuote(LogLevelName(e.level)), JsonQuote(e.message));
        }
        out += "]";
        std::println("{}", out);
        return true;
    }
    if (r->empty()) {
        std::println("(no logs for '{}')", mod_name);
        return true;
    }
    for (const auto& e : *r) {
        std::println("[{}] [{:<5}] {}", FormatTimestampUtcMs(e.timestamp_ms), LogLevelName(e.level), e.message);
    }
    return true;
}

// -----------------------------------------------------------------------------
// TypeScript Client Codegen (`whisk generate ts`)
// -----------------------------------------------------------------------------
bool IsTsReservedWord(std::string_view s) noexcept {
    static constexpr std::string_view kReserved[] = {
        "await", "break", "case", "catch", "class", "const", "continue", "debugger", "default",
        "delete", "do", "else", "enum", "export", "extends", "false", "finally", "for",
        "function", "if", "implements", "import", "in", "instanceof", "interface", "let",
        "new", "null", "package", "private", "protected", "public", "return", "static",
        "super", "switch", "this", "throw", "true", "try", "typeof", "var", "void",
        "while", "with", "yield"
    };
    for (auto kw : kReserved) {
        if (s == kw) return true;
    }
    return false;
}

std::string SanitizeTsMemberIdent(std::string_view raw, std::string_view fallback = "item") {
    std::string out;
    out.reserve(raw.size() + 2);
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '_' || c == '$') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    if (out.empty()) out = std::string(fallback);
    if (std::isdigit(static_cast<unsigned char>(out.front()))) out.insert(out.begin(), '_');
    if (out == "constructor" || out == "__proto__") out += "_";
    return out;
}

std::string SanitizeTsIdent(std::string_view raw, std::string_view fallback = "item") {
    std::string out = SanitizeTsMemberIdent(raw, fallback);
    if (IsTsReservedWord(out)) out += "_";
    return out;
}

std::string ToPascalCase(std::string_view raw, std::string_view fallback = "Item") {
    std::string out;
    bool upper_next = true;
    for (unsigned char c : raw) {
        if (!std::isalnum(c)) {
            upper_next = true;
            continue;
        }
        out.push_back(upper_next ? static_cast<char>(std::toupper(c))
                                 : static_cast<char>(c));
        upper_next = false;
    }
    if (out.empty()) out = std::string(fallback);
    if (std::isdigit(static_cast<unsigned char>(out.front()))) out.insert(out.begin(), 'T');
    return out;
}

std::string ToUpperSnake(std::string_view raw) {
    std::string out;
    for (unsigned char c : raw) {
        out.push_back(std::isalnum(c) ? static_cast<char>(std::toupper(c)) : '_');
    }
    if (out.empty()) out = "TABLE";
    if (std::isdigit(static_cast<unsigned char>(out.front()))) out.insert(out.begin(), '_');
    return out;
}

std::string DedupeIdent(std::string base, std::unordered_set<std::string>& used) {
    std::string cand = base;
    size_t n = 2;
    while (!used.insert(cand).second) {
        cand = base + "_" + std::to_string(n++);
    }
    return cand;
}

std::string TsValueType(ColumnType t, bool for_input) {
    switch (t) {
        case ColumnType::Bool:   return "boolean";
        case ColumnType::I32:
        case ColumnType::U32:
        case ColumnType::F32:
        case ColumnType::F64:    return "number";
        case ColumnType::I64:
        case ColumnType::U64:    return for_input ? "bigint | number" : "bigint";
        case ColumnType::String: return "string";
        case ColumnType::Bytes:  return "Uint8Array";
    }
    return "WhiskValue";
}

std::string TsColumnTypeExpr(ColumnType t) {
    switch (t) {
        case ColumnType::Bool:   return "ColumnType.Bool";
        case ColumnType::I32:    return "ColumnType.I32";
        case ColumnType::I64:    return "ColumnType.I64";
        case ColumnType::U32:    return "ColumnType.U32";
        case ColumnType::U64:    return "ColumnType.U64";
        case ColumnType::F32:    return "ColumnType.F32";
        case ColumnType::F64:    return "ColumnType.F64";
        case ColumnType::String: return "ColumnType.String";
        case ColumnType::Bytes:  return "ColumnType.Bytes";
    }
    return "ColumnType.U64";
}

std::string TsIndexKindExpr(IndexKind k) {
    switch (k) {
        case IndexKind::UniqueDirect: return "IndexKind.UniqueDirect";
        case IndexKind::UniqueHash:   return "IndexKind.UniqueHash";
        case IndexKind::Hash:         return "IndexKind.Hash";
        case IndexKind::UniqueBTree:  return "IndexKind.UniqueBTree";
        case IndexKind::BTree:        return "IndexKind.BTree";
    }
    return "IndexKind.BTree";
}

std::string TsWriterMethod(ColumnType t) {
    switch (t) {
        case ColumnType::Bool:   return "writeBool";
        case ColumnType::I32:    return "writeI32";
        case ColumnType::I64:    return "writeI64";
        case ColumnType::U32:    return "writeU32";
        case ColumnType::U64:    return "writeU64";
        case ColumnType::F32:    return "writeF32";
        case ColumnType::F64:    return "writeF64";
        case ColumnType::String: return "writeString";
        case ColumnType::Bytes:  return "writeBytes";
    }
    return "writeU64";
}

std::string TsDecodeReturnExpr(ColumnType t, std::string_view buf_var) {
    switch (t) {
        case ColumnType::Bool:   return std::format("new WbinReader({}).readBool()", buf_var);
        case ColumnType::I32:    return std::format("new WbinReader({}).readI32()", buf_var);
        case ColumnType::I64:    return std::format("new WbinReader({}).readI64()", buf_var);
        case ColumnType::U32:    return std::format("new WbinReader({}).readU32()", buf_var);
        case ColumnType::U64:    return std::format("new WbinReader({}).readU64()", buf_var);
        case ColumnType::F32:    return std::format("new WbinReader({}).readF32()", buf_var);
        case ColumnType::F64:    return std::format("new WbinReader({}).readF64()", buf_var);
        case ColumnType::String: return std::format("new TextDecoder().decode({})", buf_var);
        case ColumnType::Bytes:  return std::string(buf_var);
    }
    return std::string(buf_var);
}

struct ModuleCodegenEntry {
    ModuleInfo info;
    std::vector<FuncMeta> metas;
};

std::string GenerateTsBindings(std::string_view client_import,
                               const std::vector<TableSchema>& schemas,
                               const std::vector<ModuleCodegenEntry>& modules) {
    std::string out;
    out += "// Code generated by `whisk generate ts` — DO NOT EDIT.\n";
    out += "import {\n";
    out += "  WhiskClient,\n";
    out += "  ColumnType,\n";
    out += "  IndexKind,\n";
    out += "  PushEventType,\n";
    out += "  WbinWriter,\n";
    out += "  WbinReader,\n";
    out += "  encodeRow,\n";
    out += "  encodeRows,\n";
    out += "  decodeRow,\n";
    out += "  decodeRows,\n";
    out += "  encodeKey,\n";
    out += "} from " + JsonQuote(client_import) + ";\n";
    out += "import type {\n";
    out += "  TableSchema,\n";
    out += "  TablePushEvent,\n";
    out += "  SubscriptionHandle,\n";
    out += "  WhiskValue,\n";
    out += "} from " + JsonQuote(client_import) + ";\n\n";

    out += "export type TypedTablePushEvent<TRow> =\n";
    out += "  | { eventType: typeof PushEventType.TableSnapshot; lsn: bigint; tableId: number; rows: TRow[] }\n";
    out += "  | { eventType: typeof PushEventType.TableDelta; lsn: bigint; tableId: number; truncated: boolean; inserted: TRow[]; deleted: TRow[] };\n\n";

    out += "export class TypedTableClient<TRow extends Record<string, WhiskValue>, TInsert extends Record<string, WhiskValue>> {\n";
    out += "  private readonly client: WhiskClient;\n";
    out += "  public readonly schema: TableSchema;\n\n";
    out += "  constructor(client: WhiskClient, schema: TableSchema) {\n";
    out += "    this.client = client;\n";
    out += "    this.schema = schema;\n";
    out += "  }\n\n";
    out += "  async scan(): Promise<TRow[]> {\n";
    out += "    const res = await this.client.tableScan(this.schema.id);\n";
    out += "    return decodeRows(this.schema, res.rowCount, res.packedWbin) as TRow[];\n";
    out += "  }\n\n";
    out += "  async get(pk: bigint | number): Promise<TRow | null> {\n";
    out += "    const raw = await this.client.rowGet(this.schema.id, pk);\n";
    out += "    return raw ? (decodeRow(this.schema, raw) as TRow) : null;\n";
    out += "  }\n\n";
    out += "  async insert(row: TInsert): Promise<TRow> {\n";
    out += "    const inserted = await this.client.rowInsert(this.schema.id, encodeRow(this.schema, row));\n";
    out += "    return decodeRow(this.schema, inserted) as TRow;\n";
    out += "  }\n\n";
    out += "  async insertBatch(rows: ReadonlyArray<TInsert>): Promise<number> {\n";
    out += "    return this.client.rowsInsertBatch(this.schema.id, encodeRows(this.schema, rows));\n";
    out += "  }\n\n";
    out += "  async update(indexId: number, row: TRow): Promise<boolean> {\n";
    out += "    return this.client.rowUpdate(this.schema.id, indexId, encodeRow(this.schema, row));\n";
    out += "  }\n\n";
    out += "  async deleteByKey(indexId: number, colType: ColumnType, key: WhiskValue): Promise<number> {\n";
    out += "    return this.client.rowDelete(this.schema.id, indexId, encodeKey(colType, key));\n";
    out += "  }\n\n";
    out += "  async clear(): Promise<void> {\n";
    out += "    await this.client.tableClear(this.schema.id);\n";
    out += "  }\n\n";
    out += "  async subscribe(\n";
    out += "    onEvent: (ev: TypedTablePushEvent<TRow>) => void,\n";
    out += "    sendInitialSnapshot = true,\n";
    out += "  ): Promise<SubscriptionHandle> {\n";
    out += "    return this.client.subscribe(\n";
    out += "      this.schema.id,\n";
    out += "      (ev: TablePushEvent) => {\n";
    out += "        if (ev.eventType === PushEventType.TableSnapshot) {\n";
    out += "          onEvent({\n";
    out += "            eventType: PushEventType.TableSnapshot,\n";
    out += "            lsn: ev.lsn,\n";
    out += "            tableId: ev.tableId,\n";
    out += "            rows: decodeRows(this.schema, ev.rowCount, ev.rows) as TRow[],\n";
    out += "          });\n";
    out += "        } else {\n";
    out += "          onEvent({\n";
    out += "            eventType: PushEventType.TableDelta,\n";
    out += "            lsn: ev.lsn,\n";
    out += "            tableId: ev.tableId,\n";
    out += "            truncated: ev.truncated,\n";
    out += "            inserted: decodeRows(this.schema, ev.insertedCount, ev.insertedRows) as TRow[],\n";
    out += "            deleted: decodeRows(this.schema, ev.deletedCount, ev.deletedRows) as TRow[],\n";
    out += "          });\n";
    out += "        }\n";
    out += "      },\n";
    out += "      sendInitialSnapshot,\n";
    out += "    );\n";
    out += "  }\n";
    out += "}\n\n";

    std::unordered_set<std::string> used_types;
    std::unordered_set<std::string> used_schema_consts;
    std::unordered_set<std::string> used_table_props;

    struct TableEmitInfo {
        std::string prop_name;
        std::string row_type;
        std::string insert_type;
        std::string schema_const;
    };
    std::vector<TableEmitInfo> table_infos;
    table_infos.reserve(schemas.size());

    for (const auto& s : schemas) {
        const std::string pascal = ToPascalCase(s.name, "Table");
        const std::string row_type = DedupeIdent(pascal + "Row", used_types);
        const std::string insert_type = DedupeIdent(pascal + "Insert", used_types);
        const std::string schema_const = DedupeIdent(ToUpperSnake(s.name) + "_SCHEMA", used_schema_consts);
        const std::string prop_name = DedupeIdent(SanitizeTsMemberIdent(s.name, "table"), used_table_props);

        out += "export interface " + row_type + " {\n";
        for (const auto& c : s.columns) {
            const std::string nullable_suffix = c.nullable ? " | null" : "";
            out += "  " + JsonQuote(c.name) + ": " + TsValueType(c.type, false) + nullable_suffix + ";\n";
        }
        out += "}\n\n";

        out += "export interface " + insert_type + " {\n";
        for (const auto& c : s.columns) {
            const bool opt = c.auto_inc || c.nullable;
            const std::string qmark = opt ? "?" : "";
            const std::string nullable_suffix = c.nullable ? " | null" : "";
            out += "  " + JsonQuote(c.name) + qmark + ": " + TsValueType(c.type, true) + nullable_suffix + ";\n";
        }
        out += "}\n\n";

        out += "export const " + schema_const + ": TableSchema = {\n";
        out += std::format("  id: {},\n", s.id);
        out += "  name: " + JsonQuote(s.name) + ",\n";
        out += "  columns: [\n";
        for (const auto& c : s.columns) {
            out += "    { name: " + JsonQuote(c.name) + ", type: " + TsColumnTypeExpr(c.type);
            if (c.nullable) out += ", nullable: true";
            if (c.primary_key) out += ", primaryKey: true";
            if (c.auto_inc) out += ", autoInc: true";
            out += " },\n";
        }
        out += "  ],\n";
        out += "  indexes: [\n";
        for (const auto& idx : s.indexes) {
            out += std::format("    {{ id: {}, name: {}, colId: {}, kind: {} }},\n",
                               idx.id, JsonQuote(idx.name), idx.col_id, TsIndexKindExpr(idx.kind));
        }
        out += "  ],\n";
        out += "};\n\n";

        table_infos.push_back(TableEmitInfo{prop_name, row_type, insert_type, schema_const});
    }

    std::unordered_set<std::string> used_mod_props;
    struct ModEmitInfo {
        std::string prop_name;
        std::string class_name;
    };
    std::vector<ModEmitInfo> mod_infos;
    mod_infos.reserve(modules.size());

    for (const auto& mod : modules) {
        const std::string pascal = ToPascalCase(mod.info.name, "Module");
        const std::string class_name = DedupeIdent(pascal + "Module", used_types);
        const std::string prop_name = DedupeIdent(SanitizeTsMemberIdent(mod.info.name, "mod"), used_mod_props);

        out += "export class " + class_name + " {\n";
        out += "  private readonly client: WhiskClient;\n";
        out += "  constructor(client: WhiskClient) {\n";
        out += "    this.client = client;\n";
        out += "  }\n\n";

        std::unordered_set<std::string> emitted_methods;
        for (const auto& fm : mod.metas) {
            const std::string method_name = DedupeIdent(SanitizeTsMemberIdent(fm.name, "fn"), emitted_methods);
            std::string params;
            std::unordered_set<std::string> used_arg_names;
            std::vector<std::string> arg_idents;
            arg_idents.reserve(fm.args.size());
            for (size_t ai = 0; ai < fm.args.size(); ++ai) {
                if (ai > 0) params += ", ";
                std::string aname = DedupeIdent(SanitizeTsIdent(fm.args[ai].name, "arg"), used_arg_names);
                params += aname + ": " + TsValueType(fm.args[ai].type, true);
                arg_idents.push_back(std::move(aname));
            }
            const std::string ret_ts = fm.return_type ? TsValueType(*fm.return_type, false) : "Uint8Array";
            out += "  async " + method_name + "(" + params + "): Promise<" + ret_ts + "> {\n";
            if (fm.args.empty()) {
                out += "    const out = await this.client.callWhisk(" +
                       JsonQuote(mod.info.name) + ", " + JsonQuote(fm.name) + ");\n";
            } else {
                out += "    const w = new WbinWriter();\n";
                for (size_t ai = 0; ai < fm.args.size(); ++ai) {
                    out += "    w." + TsWriterMethod(fm.args[ai].type) + "(" + arg_idents[ai] + ");\n";
                }
                out += "    const out = await this.client.callWhisk(" +
                       JsonQuote(mod.info.name) + ", " + JsonQuote(fm.name) + ", w.finish());\n";
            }
            if (fm.return_type) {
                out += "    return " + TsDecodeReturnExpr(*fm.return_type, "out") + ";\n";
            } else {
                out += "    return out;\n";
            }
            out += "  }\n\n";
        }

        for (const auto& fn_name : mod.info.exported_funcs) {
            const bool has_meta = std::any_of(mod.metas.begin(), mod.metas.end(),
                                              [&](const FuncMeta& fm) { return fm.name == fn_name; });
            if (has_meta) continue;
            const std::string method_name = DedupeIdent(SanitizeTsMemberIdent(fn_name, "fn"), emitted_methods);
            out += "  async " + method_name + "(args: Uint8Array = new Uint8Array(0)): Promise<Uint8Array> {\n";
            out += "    return this.client.callWhisk(" +
                   JsonQuote(mod.info.name) + ", " + JsonQuote(fn_name) + ", args);\n";
            out += "  }\n\n";
        }

        out += "}\n\n";
        mod_infos.push_back(ModEmitInfo{prop_name, class_name});
    }

    out += "export class GeneratedWhiskClient {\n";
    out += "  public readonly client: WhiskClient;\n";
    out += "  public readonly tables: {\n";
    for (const auto& ti : table_infos) {
        out += "    " + ti.prop_name + ": TypedTableClient<" + ti.row_type + ", " + ti.insert_type + ">;\n";
    }
    out += "  };\n";
    out += "  public readonly modules: {\n";
    for (const auto& mi : mod_infos) {
        out += "    " + mi.prop_name + ": " + mi.class_name + ";\n";
    }
    out += "  };\n\n";
    out += "  constructor(client: WhiskClient) {\n";
    out += "    this.client = client;\n";
    out += "    this.tables = {\n";
    for (const auto& ti : table_infos) {
        out += "      " + ti.prop_name + ": new TypedTableClient<" + ti.row_type + ", " + ti.insert_type +
               ">(client, " + ti.schema_const + "),\n";
    }
    out += "    };\n";
    out += "    this.modules = {\n";
    for (const auto& mi : mod_infos) {
        out += "      " + mi.prop_name + ": new " + mi.class_name + "(client),\n";
    }
    out += "    };\n";
    out += "  }\n\n";
    out += "  static async connect(url: string, options?: { token?: string }): Promise<GeneratedWhiskClient> {\n";
    out += "    const client = new WhiskClient();\n";
    out += "    await client.connect(url, options);\n";
    out += "    return new GeneratedWhiskClient(client);\n";
    out += "  }\n\n";
    out += "  close(): void {\n";
    out += "    this.client.close();\n";
    out += "  }\n";
    out += "}\n";
    return out;
}

bool RunGenerateTs(WhiskClient& client,
                   const std::optional<std::filesystem::path>& out_path,
                   std::string_view client_import,
                   const std::optional<std::string_view>& module_filter,
                   bool json_mode) {
    auto schemas = client.ListSchema();
    if (!schemas) {
        std::println(stderr, "error: {}", schemas.error().Message());
        return false;
    }
    auto mods = client.ListModules();
    if (!mods) {
        std::println(stderr, "error: {}", mods.error().Message());
        return false;
    }

    std::vector<ModuleCodegenEntry> entries;
    for (const auto& m : *mods) {
        if (module_filter && m.name != *module_filter) continue;
        ModuleCodegenEntry entry;
        entry.info = m;
        if (auto meta_res = client.GetModuleMeta(m.name)) {
            entry.metas = std::move(*meta_res);
        }
        entries.push_back(std::move(entry));
    }
    if (module_filter && entries.empty()) {
        std::println(stderr, "error: module '{}' not found", *module_filter);
        return false;
    }

    std::string code = GenerateTsBindings(client_import, *schemas, entries);
    if (out_path) {
        std::error_code ec;
        if (out_path->has_parent_path() && !out_path->parent_path().empty()) {
            std::filesystem::create_directories(out_path->parent_path(), ec);
        }
        std::ofstream ofs(*out_path, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            std::println(stderr, "error: failed to open '{}' for writing", out_path->string());
            return false;
        }
        ofs.write(code.data(), static_cast<std::streamsize>(code.size()));
        if (!ofs.good()) {
            std::println(stderr, "error: failed writing '{}'", out_path->string());
            return false;
        }
        if (json_mode) {
            std::println(R"({{"ok":true,"out":{},"tables":{},"modules":{}}})",
                         JsonQuote(out_path->string()), schemas->size(), entries.size());
        } else {
            std::println("Generated TypeScript bindings -> {} ({} table(s), {} module(s))",
                         out_path->string(), schemas->size(), entries.size());
        }
        return true;
    }

    if (json_mode) {
        std::println(R"({{"ok":true,"tables":{},"modules":{},"code":{}}})",
                     schemas->size(), entries.size(), JsonQuote(code));
    } else {
        std::print("{}", code);
    }
    return true;
}

bool PrintModules(WhiskClient& client, bool json_mode) {
    auto r = client.ListModules();
    if (!r) {
        std::println(stderr, "error: {}", r.error().Message());
        return false;
    }

    if (json_mode) {
        std::string out = "[";
        for (size_t i = 0; i < r->size(); ++i) {
            const auto& m = (*r)[i];
            if (i > 0) out += ",";
            out += std::format(R"({{"name":{},"version":{},"sha256":{},"exports":[)",
                               JsonQuote(m.name), m.version, JsonQuote(m.sha256));
            for (size_t f = 0; f < m.exported_funcs.size(); ++f) {
                if (f > 0) out += ",";
                out += JsonQuote(m.exported_funcs[f]);
            }
            out += "]}";
        }
        out += "]";
        std::println("{}", out);
        return true;
    }

    if (r->empty()) {
        std::println("(no modules published)");
        return true;
    }

    const std::vector<std::string> headers = {"Module", "Version", "SHA256", "Exports"};
    std::vector<std::vector<std::string>> rows;
    rows.reserve(r->size());
    for (const auto& m : *r) {
        std::string exports;
        for (size_t f = 0; f < m.exported_funcs.size(); ++f) {
            if (f > 0) exports += ", ";
            exports += m.exported_funcs[f];
        }
        const std::string short_sha = m.sha256.size() > 12 ? m.sha256.substr(0, 12) : m.sha256;
        rows.push_back({
            m.name,
            "v" + std::to_string(m.version),
            short_sha,
            exports.empty() ? "-" : exports,
        });
    }
    std::print("{}", FormatAsciiTable(headers, rows));
    return true;
}

bool RunPublish(WhiskClient& client,
                std::string_view mod_name,
                const std::filesystem::path& wasm_path,
                bool json_mode) {
    auto bytes = ReadFileBytes(wasm_path);
    if (!bytes) {
        std::println(stderr, "error: {}", bytes.error().Message());
        return false;
    }
    auto r = client.PublishModule(mod_name, *bytes);
    if (!r) {
        std::println(stderr, "error: {}", r.error().Message());
        return false;
    }

    if (json_mode) {
        std::string out = std::format(
            R"({{"ok":true,"name":{},"version":{},"sha256":{},"binary_size":{},"exports":[)",
            JsonQuote(r->name), r->version, JsonQuote(r->sha256), bytes->size());
        for (size_t i = 0; i < r->exported_funcs.size(); ++i) {
            if (i > 0) out += ",";
            out += JsonQuote(r->exported_funcs[i]);
        }
        out += "]}";
        std::println("{}", out);
    } else {
        const std::string short_sha = r->sha256.size() > 12 ? r->sha256.substr(0, 12) : r->sha256;
        std::println("Published '{}' v{} [{}] ({} bytes, {} exports)",
                     r->name, r->version, short_sha, bytes->size(), r->exported_funcs.size());
    }
    return true;
}

bool RunDeleteModule(WhiskClient& client, std::string_view mod_name, bool json_mode) {
    auto r = client.DeleteModule(mod_name);
    if (!r) {
        std::println(stderr, "error: {}", r.error().Message());
        return false;
    }
    if (json_mode) {
        std::println(R"({{"ok":true,"deleted":{}}})", JsonQuote(mod_name));
    } else {
        std::println("Deleted module '{}'", mod_name);
    }
    return true;
}

bool RunSnapshot(WhiskClient& client, bool json_mode) {
    auto r = client.Snapshot();
    if (!r) {
        std::println(stderr, "error: {}", r.error().Message());
        return false;
    }
    const uint32_t us = client.LastExecUs();
    if (json_mode) {
        std::println(R"({{"ok":true,"lsn":{},"exec_us":{}}})", *r, us);
    } else {
        std::println("Snapshot saved at LSN {} ({} us)", *r, us);
    }
    return true;
}

bool RunScan(WhiskClient& client,
             std::string_view table_name,
             std::optional<size_t> limit,
             bool json_mode) {
    auto schemas = client.ListSchema();
    if (!schemas) {
        std::println(stderr, "error: {}", schemas.error().Message());
        return false;
    }
    const TableSchema* target = nullptr;
    for (const auto& s : *schemas) {
        if (s.name == table_name) { target = &s; break; }
    }
    if (!target) {
        std::println(stderr, "error: table '{}' not found", table_name);
        return false;
    }

    auto scan = client.TableScan(target->id);
    if (!scan) {
        std::println(stderr, "error: {}", scan.error().Message());
        return false;
    }

    auto rows = DecodePackedWbinRows(*target, scan->row_count, scan->packed_wbin, limit);
    if (json_mode) {
        std::string out = "[";
        for (size_t i = 0; i < rows.size(); ++i) {
            if (i > 0) out += ",";
            out += FormatRowJson(*target, rows[i]);
        }
        out += "]";
        std::println("{}", out);
    } else {
        std::print("{}", FormatTableRows(*target, rows));
    }
    return true;
}

bool RunCall(WhiskClient& client,
             std::string_view mod_name,
             std::string_view func_name,
             const CallInput& input,
             bool json_mode,
             bool show_timing) {
    const int mode_count = (input.json_args.has_value() ? 1 : 0) +
                           (input.hex_args.has_value() ? 1 : 0) +
                           (input.bin_file.has_value() ? 1 : 0);
    if (mode_count > 1) {
        std::println(stderr, "error: specify only one of JSON args, --hex, or --bin");
        return false;
    }

    // Fetch module function metadata (required for non-empty JSON args; best-effort for return decoding)
    std::optional<FuncMeta> matched_meta;
    if (auto meta_res = client.GetModuleMeta(mod_name)) {
        for (const auto& m : *meta_res) {
            if (m.name == func_name) {
                matched_meta = m;
                break;
            }
        }
    }

    std::vector<uint8_t> arg_bytes;
    if (input.hex_args) {
        auto dec = DecodeHex(*input.hex_args);
        if (!dec) {
            std::println(stderr, "error: {}", dec.error().Message());
            return false;
        }
        arg_bytes = std::move(*dec);
    } else if (input.bin_file) {
        auto raw = ReadFileBytes(*input.bin_file);
        if (!raw) {
            std::println(stderr, "error: {}", raw.error().Message());
            return false;
        }
        arg_bytes = std::move(*raw);
    } else if (input.json_args) {
        auto parsed = ParseJson(*input.json_args);
        if (!parsed) {
            std::println(stderr, "error: invalid JSON args: {}", parsed.error().Message());
            return false;
        }
        if (matched_meta) {
            auto encoded = EncodeJsonArgsToWbin(*matched_meta, *parsed);
            if (!encoded) {
                std::println(stderr, "error: {}", encoded.error().Message());
                return false;
            }
            arg_bytes = std::move(*encoded);
        } else {
            const bool is_empty_json =
                parsed->kind == JsonValue::Kind::Null ||
                (parsed->kind == JsonValue::Kind::Object && parsed->obj_val.empty()) ||
                (parsed->kind == JsonValue::Kind::Array && parsed->arr_val.empty());
            if (!is_empty_json) {
                std::println(stderr,
                             "error: module '{}' function '{}' does not export typed metadata (WHISK_EXPORT_META); "
                             "pass raw WBIN bytes with --hex or --bin",
                             mod_name, func_name);
                return false;
            }
        }
    }

    auto res = client.CallWhisk(mod_name, func_name, arg_bytes);
    if (!res) {
        std::println(stderr, "error: {}", res.error().Message());
        return false;
    }

    const uint32_t exec_us = client.LastExecUs();
    const std::string hex_out = EncodeHex(*res);

    if (matched_meta && matched_meta->return_type) {
        auto decoded = DecodeReturnBytes(*matched_meta->return_type, *res);
        if (decoded) {
            if (json_mode) {
                std::println(
                    R"({{"ok":true,"exec_us":{},"bytes":{},"type":{},"value":{},"hex":{}}})",
                    exec_us, res->size(), JsonQuote(ColumnTypeName(*matched_meta->return_type)),
                    FormatValueJson(*decoded), JsonQuote(hex_out));
            } else {
                std::println("{}", FormatValue(*decoded));
                if (show_timing) {
                    std::println("Time: {} us ({:.3f} ms)", exec_us, static_cast<double>(exec_us) / 1000.0);
                }
            }
            return true;
        }
    }

    // Raw / untyped return display
    const bool printable = !res->empty() && IsPrintableUtf8(*res);
    const std::string_view utf8_view(reinterpret_cast<const char*>(res->data()), res->size());

    if (json_mode) {
        if (res->empty()) {
            std::println(R"({{"ok":true,"exec_us":{},"bytes":0,"value":null}})", exec_us);
        } else if (printable) {
            std::println(R"({{"ok":true,"exec_us":{},"bytes":{},"hex":{},"utf8":{}}})",
                         exec_us, res->size(), JsonQuote(hex_out), JsonQuote(utf8_view));
        } else {
            std::println(R"({{"ok":true,"exec_us":{},"bytes":{},"hex":{}}})",
                         exec_us, res->size(), JsonQuote(hex_out));
        }
    } else {
        if (res->empty()) {
            std::println("OK (0 bytes, {} us)", exec_us);
        } else {
            const std::string hex_preview = hex_out.size() > 128 ? (hex_out.substr(0, 128) + "...") : hex_out;
            std::println("OK ({} bytes, {} us)", res->size(), exec_us);
            std::println("  hex:  0x{}", hex_preview);
            if (printable) {
                std::string_view preview = utf8_view.size() > 256 ? utf8_view.substr(0, 256) : utf8_view;
                std::println("  utf8: {}", preview);
            }
        }
    }
    return true;
}

bool RunSubscribeStream(WhiskClient& client,
                        std::string_view table_name,
                        bool send_snapshot,
                        bool json_mode) {
    auto schemas = client.ListSchema();
    if (!schemas) {
        std::println(stderr, "error: {}", schemas.error().Message());
        return false;
    }
    std::optional<TableSchema> target_schema;
    for (auto& s : *schemas) {
        if (s.name == table_name) {
            target_schema = std::move(s);
            break;
        }
    }
    if (!target_schema) {
        std::println(stderr, "error: table '{}' not found", table_name);
        return false;
    }

    auto sub = client.Subscribe(target_schema->id, send_snapshot);
    if (!sub) {
        std::println(stderr, "error: {}", sub.error().Message());
        return false;
    }

    if (json_mode) {
        std::println(R"({{"event":"subscribed","table":{},"table_id":{},"snapshot_lsn":{}}})",
                     JsonQuote(target_schema->name), sub->table_id, sub->snapshot_lsn);
    } else {
        std::println("Watching '{}' (id={}, snapshot_lsn={}) — press Ctrl-C to stop",
                     target_schema->name, sub->table_id, sub->snapshot_lsn);
    }
    std::fflush(stdout);

    WatchSignalGuard sig_guard;
    client.SetTimeout(std::chrono::milliseconds(500));

    while (!g_watch_stop) {
        auto frame = client.ReadPush();
        if (!frame) {
            if (g_watch_stop) break;
            if (IsReadTimeoutError(frame.error())) continue;
            if (frame.error().Code() == ErrorCode::ConnectionClosed) {
                if (!json_mode) std::println("Stream closed by server.");
                break;
            }
            std::println(stderr, "stream error: {}", frame.error().Message());
            break;
        }

        if (frame->table_id != target_schema->id) {
            continue;
        }

        if (frame->event_type == PushEventType::TableSnapshot) {
            WbinReader rd(frame->payload);
            uint32_t row_count = 0;
            if (!rd.ReadU32(row_count)) {
                std::println(stderr, "[SNAP lsn={}] malformed snapshot payload", frame->lsn);
                continue;
            }
            auto packed = std::span<const uint8_t>(frame->payload).subspan(rd.Offset());
            auto rows = DecodePackedWbinRows(*target_schema, row_count, packed);
            if (json_mode) {
                std::string out = std::format(
                    R"({{"event":"snapshot","table":{},"lsn":{},"row_count":{},"rows":[)",
                    JsonQuote(target_schema->name), frame->lsn, rows.size());
                for (size_t i = 0; i < rows.size(); ++i) {
                    if (i > 0) out += ",";
                    out += FormatRowJson(*target_schema, rows[i]);
                }
                out += "]}";
                std::println("{}", out);
            } else {
                std::println("[SNAP lsn={} rows={}]", frame->lsn, rows.size());
                if (!rows.empty()) {
                    std::print("{}", FormatTableRows(*target_schema, rows));
                }
            }
            std::fflush(stdout);
        } else if (frame->event_type == PushEventType::TableDelta) {
            WbinReader rd(frame->payload);
            bool truncated = false;
            uint32_t ins_count = 0;
            std::span<const uint8_t> ins_bytes;
            uint32_t del_count = 0;
            std::span<const uint8_t> del_bytes;
            if (!rd.ReadBool(truncated) ||
                !rd.ReadU32(ins_count) || !rd.ReadBytesSpan(ins_bytes) ||
                !rd.ReadU32(del_count) || !rd.ReadBytesSpan(del_bytes)) {
                std::println(stderr, "[DELTA lsn={}] malformed delta payload", frame->lsn);
                continue;
            }
            auto ins_rows = DecodePackedWbinRows(*target_schema, ins_count, ins_bytes);
            auto del_rows = DecodePackedWbinRows(*target_schema, del_count, del_bytes);

            if (json_mode) {
                std::string out = std::format(
                    R"({{"event":"delta","table":{},"lsn":{},"truncated":{},"inserted":[)",
                    JsonQuote(target_schema->name), frame->lsn, truncated ? "true" : "false");
                for (size_t i = 0; i < ins_rows.size(); ++i) {
                    if (i > 0) out += ",";
                    out += FormatRowJson(*target_schema, ins_rows[i]);
                }
                out += R"(],"deleted":[)";
                for (size_t i = 0; i < del_rows.size(); ++i) {
                    if (i > 0) out += ",";
                    out += FormatRowJson(*target_schema, del_rows[i]);
                }
                out += "]}";
                std::println("{}", out);
            } else {
                if (truncated) {
                    std::println("[TRUNCATE lsn={}]", frame->lsn);
                }
                for (const auto& r : del_rows) {
                    std::println("[- DELETE lsn={}] {}", frame->lsn, FormatRowInline(*target_schema, r));
                }
                for (const auto& r : ins_rows) {
                    std::println("[+ INSERT lsn={}] {}", frame->lsn, FormatRowInline(*target_schema, r));
                }
            }
            std::fflush(stdout);
        }
    }

    client.SetTimeout(std::chrono::seconds(10));
    if (client.IsConnected()) {
        (void)client.Unsubscribe(target_schema->id);
    }
    if (g_watch_stop && !json_mode) {
        std::println("");
    }
    return true;
}

// -----------------------------------------------------------------------------
// Interactive REPL
// -----------------------------------------------------------------------------
std::vector<std::string> SplitWhitespaceTokens(std::string_view line) {
    std::vector<std::string> toks;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
        if (i >= line.size()) break;
        const size_t start = i;
        while (i < line.size() && !std::isspace(static_cast<unsigned char>(line[i]))) ++i;
        toks.emplace_back(line.substr(start, i - start));
    }
    return toks;
}

std::string_view StripMatchingSingleQuotes(std::string_view s) noexcept {
    if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

void PrintReplHelp() {
    std::println("SQL:");
    std::println("  Enter single-line or multi-line SQL statements terminated with ';'.");
    std::println("Meta-commands:");
    std::println("  .help                           Show this help message");
    std::println("  .tables                         List all tables");
    std::println("  .schema [table]                 Show schema for all tables or one table");
    std::println("  .indexes <table>                Show indexes on a table");
    std::println("  .modules                        List published WASM modules");
    std::println("  .stats                          Show server engine statistics");
    std::println("  .snapshot                       Trigger a database snapshot checkpoint");
    std::println("  .watch <table>                  Stream live decoded table updates (Ctrl-C to stop)");
    std::println("  .publish <name> <file.wasm>     Publish a compiled WASM module");
    std::println("  .call <mod> <fn> [args]         Invoke a WASM function (JSON, --hex <h>, or --bin <f>)");
    std::println("  .logs <mod> [limit]             Show recent log entries for a WASM module");
    std::println("  .delete <name>                  Delete a published WASM module");
    std::println("  .timing [on|off]                Toggle query execution timing display");
    std::println("  .mode [table|json]              Switch output format mode");
    std::println("  .quit / .exit                   Exit the REPL");
}

bool HandleReplCall(WhiskClient& client, std::string_view rest, bool json_mode, bool show_timing) {
    rest = Trim(rest);
    // Extract <mod>
    size_t sp1 = 0;
    while (sp1 < rest.size() && !std::isspace(static_cast<unsigned char>(rest[sp1]))) ++sp1;
    std::string_view mod = rest.substr(0, sp1);
    rest = Trim(rest.substr(sp1));
    // Extract <fn>
    size_t sp2 = 0;
    while (sp2 < rest.size() && !std::isspace(static_cast<unsigned char>(rest[sp2]))) ++sp2;
    std::string_view fn = rest.substr(0, sp2);
    rest = Trim(rest.substr(sp2));

    if (mod.empty() || fn.empty()) {
        std::println(stderr, "usage: .call <module> <func> [args_json | --hex <hex> | --bin <file>]");
        return false;
    }

    CallInput input;
    if (!rest.empty()) {
        if (rest.starts_with("--hex")) {
            auto toks = SplitWhitespaceTokens(rest);
            std::string_view flag;
            std::optional<std::string_view> inline_val;
            SplitFlagEq(toks[0], flag, inline_val);
            if (inline_val) {
                input.hex_args = std::string(*inline_val);
            } else if (toks.size() >= 2) {
                input.hex_args = toks[1];
            } else {
                std::println(stderr, "error: --hex requires a hex payload");
                return false;
            }
        } else if (rest.starts_with("--bin")) {
            auto toks = SplitWhitespaceTokens(rest);
            std::string_view flag;
            std::optional<std::string_view> inline_val;
            SplitFlagEq(toks[0], flag, inline_val);
            if (inline_val) {
                input.bin_file = std::filesystem::path(*inline_val);
            } else if (toks.size() >= 2) {
                input.bin_file = std::filesystem::path(toks[1]);
            } else {
                std::println(stderr, "error: --bin requires a file path");
                return false;
            }
        } else {
            input.json_args = std::string(StripMatchingSingleQuotes(rest));
        }
    }

    return RunCall(client, mod, fn, input, json_mode, show_timing);
}

int RunRepl(WhiskClient& client, std::string_view host, uint16_t port, bool initial_json_mode) {
    const bool interactive = (::isatty(STDIN_FILENO) != 0);
    bool json_mode = initial_json_mode;
    bool timing = false;

    if (interactive) {
        std::println("WhiskDB {} connected to {}:{}", WHISKDB_VERSION, host, port);
        std::println("Type SQL statements (ending with ';') or '.help' for commands.");
    }

    std::string sql_buf;
    std::string line;

    while (true) {
        if (interactive) {
            std::print("{}", sql_buf.empty() ? "whisk> " : "    -> ");
            std::fflush(stdout);
        }

        if (!std::getline(std::cin, line)) {
            if (!Trim(sql_buf).empty()) {
                (void)RunSqlStatements(client, sql_buf, json_mode, timing);
            }
            if (interactive) std::println("");
            break;
        }

        const std::string_view trimmed = Trim(line);
        if (sql_buf.empty() && trimmed.empty()) {
            continue;
        }

        if (sql_buf.empty() && trimmed.starts_with('.')) {
            auto toks = SplitWhitespaceTokens(trimmed);
            const std::string_view cmd = toks[0];

            if (cmd == ".quit" || cmd == ".exit") {
                break;
            } else if (cmd == ".help") {
                PrintReplHelp();
            } else if (cmd == ".tables") {
                (void)PrintTables(client, json_mode);
            } else if (cmd == ".schema") {
                if (toks.size() >= 2) (void)PrintSchema(client, toks[1], json_mode);
                else (void)PrintSchema(client, std::nullopt, json_mode);
            } else if (cmd == ".indexes") {
                if (toks.size() < 2) std::println(stderr, "usage: .indexes <table>");
                else (void)PrintIndexes(client, toks[1], json_mode);
            } else if (cmd == ".modules") {
                (void)PrintModules(client, json_mode);
            } else if (cmd == ".stats") {
                (void)PrintStats(client, json_mode);
            } else if (cmd == ".snapshot") {
                (void)RunSnapshot(client, json_mode);
            } else if (cmd == ".watch") {
                if (toks.size() < 2) std::println(stderr, "usage: .watch <table>");
                else (void)RunSubscribeStream(client, toks[1], true, json_mode);
            } else if (cmd == ".publish") {
                if (toks.size() < 3) std::println(stderr, "usage: .publish <name> <file.wasm>");
                else (void)RunPublish(client, toks[1], toks[2], json_mode);
            } else if (cmd == ".delete") {
                if (toks.size() < 2) std::println(stderr, "usage: .delete <name>");
                else (void)RunDeleteModule(client, toks[1], json_mode);
            } else if (cmd == ".logs") {
                if (toks.size() < 2) {
                    std::println(stderr, "usage: .logs <module> [limit]");
                } else {
                    uint32_t limit = 0;
                    if (toks.size() >= 3) {
                        auto p = ParseUintInRange(toks[2], 0, std::numeric_limits<uint32_t>::max());
                        if (!p) {
                            std::println(stderr, "error: invalid limit '{}'", toks[2]);
                            continue;
                        }
                        limit = static_cast<uint32_t>(*p);
                    }
                    (void)PrintModuleLogs(client, toks[1], limit, json_mode);
                }
            } else if (cmd == ".call") {
                (void)HandleReplCall(client, trimmed.substr(cmd.size()), json_mode, timing);
            } else if (cmd == ".timing") {
                if (toks.size() == 1) {
                    timing = !timing;
                } else if (toks[1] == "on") {
                    timing = true;
                } else if (toks[1] == "off") {
                    timing = false;
                } else {
                    std::println(stderr, "usage: .timing [on|off]");
                    continue;
                }
                std::println("Timing is {}.", timing ? "on" : "off");
            } else if (cmd == ".mode") {
                if (toks.size() == 1) {
                    std::println("Current output mode: {}", json_mode ? "json" : "table");
                } else if (toks[1] == "table") {
                    json_mode = false;
                    std::println("Output mode set to table.");
                } else if (toks[1] == "json") {
                    json_mode = true;
                    std::println("Output mode set to json.");
                } else {
                    std::println(stderr, "usage: .mode [table|json]");
                }
            } else {
                std::println(stderr, "Unknown meta-command '{}'. Type '.help' for commands.", cmd);
            }
            continue;
        }

        if (!sql_buf.empty()) sql_buf.push_back('\n');
        sql_buf += line;

        if (SqlHasTerminator(sql_buf)) {
            (void)RunSqlStatements(client, sql_buf, json_mode, timing);
            sql_buf.clear();
        }
    }

    return 0;
}

// -----------------------------------------------------------------------------
// Local Dev Workflow Printing Helpers
// -----------------------------------------------------------------------------
void PrintBuildResult(const BuildResult& res, bool json_mode) {
    if (json_mode) {
        std::string out = std::format(
            R"({{"ok":true,"module_name":{},"entry":{},"output":{},"binary_size":{},"compile_ms":{},"exported_funcs":[)",
            JsonQuote(res.module_name), JsonQuote(res.entry_path.string()),
            JsonQuote(res.output_path.string()), res.binary_size, res.compile_ms);
        for (size_t i = 0; i < res.exported_funcs.size(); ++i) {
            if (i > 0) out += ",";
            out += JsonQuote(res.exported_funcs[i]);
        }
        out += R"(],"test_funcs":[)";
        for (size_t i = 0; i < res.test_funcs.size(); ++i) {
            if (i > 0) out += ",";
            out += JsonQuote(res.test_funcs[i]);
        }
        out += R"(],"func_metas":[)";
        for (size_t i = 0; i < res.func_metas.size(); ++i) {
            const auto& fm = res.func_metas[i];
            if (i > 0) out += ",";
            out += std::format(R"({{"name":{},"args":[)", JsonQuote(fm.name));
            for (size_t a = 0; a < fm.args.size(); ++a) {
                if (a > 0) out += ",";
                out += std::format(R"({{"name":{},"type":{}}})",
                                   JsonQuote(fm.args[a].name), JsonQuote(ColumnTypeName(fm.args[a].type)));
            }
            out += R"(],"return_type":)";
            out += fm.return_type ? JsonQuote(ColumnTypeName(*fm.return_type)) : "null";
            out += "}";
        }
        out += "]}";
        std::println("{}", out);
        return;
    }

    std::println("Built '{}' -> {} ({} bytes, {} ms)",
                 res.module_name, res.output_path.string(), res.binary_size, res.compile_ms);
    if (!res.func_metas.empty()) {
        std::print("  exports: ");
        for (size_t i = 0; i < res.func_metas.size(); ++i) {
            if (i > 0) std::print(", ");
            std::print("{}", FormatFuncSignature(res.func_metas[i]));
        }
        std::println("");
    } else if (!res.exported_funcs.empty()) {
        std::print("  exports: ");
        for (size_t i = 0; i < res.exported_funcs.size(); ++i) {
            if (i > 0) std::print(", ");
            std::print("{}", res.exported_funcs[i]);
        }
        std::println("");
    }
    if (!res.test_funcs.empty()) {
        std::print("  tests:   ");
        for (size_t i = 0; i < res.test_funcs.size(); ++i) {
            if (i > 0) std::print(", ");
            std::print("{}", res.test_funcs[i]);
        }
        std::println("");
    }
}

void PrintUsage(std::FILE* out = stdout) {
    std::println(out, "WhiskDB {} CLI", WHISKDB_VERSION);
    std::println(out, "usage: whisk [global options] [command] [args...]");
    std::println(out, "");
    std::println(out, "Global options:");
    std::println(out, "  --host <ip>          Server hostname or IP (default: 127.0.0.1)");
    std::println(out, "  --port <n>           Server TCP port (default: 8080)");
    std::println(out, "  --token <tok>        Admin auth token (or WHISK_TOKEN env var)");
    std::println(out, "  --json               Format output as JSON");
    std::println(out, "  -v, --version        Show version information");
    std::println(out, "  -h, --help           Show this help message");
    std::println(out, "");
    std::println(out, "Local module development (no server required):");
    std::println(out, "  init <dir> [--template counter|drones|physics] [--force]");
    std::println(out, "  build [dir_or_cpp] [--debug] [--sdk-include <dir>]");
    std::println(out, "  test [dir] [--sdk-include <dir>]");
    std::println(out, "");
    std::println(out, "Build & deploy:");
    std::println(out, "  deploy [dir] [--name <override>] [--debug] [--sdk-include <dir>]");
    std::println(out, "");
    std::println(out, "SQL & data:");
    std::println(out, "  repl                 Interactive SQL & admin REPL (default on TTY)");
    std::println(out, "  sql \"<query>\"        Execute SQL query");
    std::println(out, "  sql -f <file.sql>    Execute SQL script file");
    std::println(out, "  tables               List tables");
    std::println(out, "  schema [table]       Show table schema and indexes");
    std::println(out, "  scan <table> [--limit N]");
    std::println(out, "  subscribe <table> [--no-snapshot]");
    std::println(out, "");
    std::println(out, "WASM modules & codegen:");
    std::println(out, "  publish <name> <file.wasm>");
    std::println(out, "  modules | list");
    std::println(out, "  call <mod> <fn> [args_json | --hex <hex> | --bin <file>]");
    std::println(out, "  logs <module> [--limit N]");
    std::println(out, "  generate ts [--out <file>] [--client-import <path>] [--module <name>]");
    std::println(out, "  delete-module | delete <name>");
    std::println(out, "");
    std::println(out, "Server admin:");
    std::println(out, "  ping");
    std::println(out, "  stats");
    std::println(out, "  snapshot");
}

void PrintSubcommandHelp(std::string_view cmd, std::FILE* out = stdout) {
    if (cmd == "init") {
        std::println(out, "usage: whisk init <dir> [--template counter|drones|physics] [--force] [--json]");
        std::println(out, "  Scaffold a new WhiskDB C++23 module project (whisk.toml, src/module.cpp, .gitignore).");
    } else if (cmd == "build") {
        std::println(out, "usage: whisk build [dir_or_cpp] [--debug] [--sdk-include <dir>] [--json]");
        std::println(out, "  Compile a Whisk module project or standalone .cpp file to WebAssembly and validate exports.");
    } else if (cmd == "test") {
        std::println(out, "usage: whisk test [dir] [--sdk-include <dir>] [--json]");
        std::println(out, "  Build and run every WHISK_TEST function inside an isolated ephemeral engine.");
    } else if (cmd == "deploy") {
        std::println(out, "usage: whisk deploy [dir] [--name <override>] [--debug] [--sdk-include <dir>] [--json]");
        std::println(out, "  Build a local Whisk module project and publish it to the running whiskdb server.");
    } else if (cmd == "repl") {
        std::println(out, "usage: whisk repl [--json]");
        std::println(out, "  Start the interactive SQL and admin REPL connected to whiskdb.");
    } else if (cmd == "sql") {
        std::println(out, "usage: whisk sql \"<query>\" [--json]");
        std::println(out, "       whisk sql -f <file.sql> [--json]");
        std::println(out, "  Execute one or more semicolon-separated SQL statements on the server.");
    } else if (cmd == "tables") {
        std::println(out, "usage: whisk tables [--json]");
        std::println(out, "  List all user tables with column, index, and primary key metadata.");
    } else if (cmd == "schema") {
        std::println(out, "usage: whisk schema [table] [--json]");
        std::println(out, "  Display column definitions and indexes for all tables or one specified table.");
    } else if (cmd == "scan") {
        std::println(out, "usage: whisk scan <table> [--limit N] [--json]");
        std::println(out, "  Scan rows directly from a table over binary WBIN without SQL overhead.");
    } else if (cmd == "subscribe") {
        std::println(out, "usage: whisk subscribe <table> [--no-snapshot] [--json]");
        std::println(out, "  Stream live TableSnapshot and TableDelta push events until Ctrl-C.");
    } else if (cmd == "publish") {
        std::println(out, "usage: whisk publish <module_name> <file.wasm> [--json]");
        std::println(out, "  Publish or hot-reload a compiled .wasm module (requires admin auth if enabled).");
    } else if (cmd == "modules" || cmd == "list") {
        std::println(out, "usage: whisk {} [--json]", cmd);
        std::println(out, "  List all published WASM modules, versions, SHA-256 digests, and exports.");
    } else if (cmd == "delete-module" || cmd == "delete") {
        std::println(out, "usage: whisk {} <module_name> [--json]", cmd);
        std::println(out, "  Delete a published WASM module from the server (requires admin auth if enabled).");
    } else if (cmd == "call") {
        std::println(out, "usage: whisk call <module> <func> [args_json | --hex <hex> | --bin <file>] [--json]");
        std::println(out, "  Invoke an exported WASM function with JSON args (via WHISK_EXPORT_META) or raw WBIN bytes.");
    } else if (cmd == "logs") {
        std::println(out, "usage: whisk logs <module> [--limit N] [--json]");
        std::println(out, "  Fetch recent in-memory log entries (last 1,000) emitted by a WASM module.");
    } else if (cmd == "generate") {
        std::println(out, "usage: whisk generate ts [--out <file>] [--client-import <path>] [--module <name>] [--json]");
        std::println(out, "  Generate strongly typed TypeScript bindings from live server schemas and module metadata.");
    } else if (cmd == "ping") {
        std::println(out, "usage: whisk ping [--json]");
        std::println(out, "  Ping the whiskdb server and report execution latency in microseconds.");
    } else if (cmd == "stats") {
        std::println(out, "usage: whisk stats [--json]");
        std::println(out, "  Show LSNs, table/module/subscription counts, durability mode, and memory breakdown.");
    } else if (cmd == "snapshot") {
        std::println(out, "usage: whisk snapshot [--json]");
        std::println(out, "  Trigger an incremental page snapshot checkpoint and prune old WAL segments.");
    } else {
        PrintUsage(out);
    }
}

bool ConnectAndAuth(WhiskClient& client,
                    const std::string& host,
                    uint16_t port,
                    std::string_view token) {
    if (auto c = client.Connect(host, port); !c) {
        std::println(stderr, "connect failed ({}:{}): {}", host, port, c.error().Message());
        return false;
    }
    if (!token.empty()) {
        if (auto a = client.Authenticate(token); !a) {
            std::println(stderr, "auth failed: {}", a.error().Message());
            return false;
        }
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);

    std::string host = "127.0.0.1";
    uint16_t port = 8080;
    std::string token;
    if (const char* env_tok = std::getenv("WHISK_TOKEN"); env_tok != nullptr && env_tok[0] != '\0') {
        token = env_tok;
    }
    bool json_mode = false;

    int i = 1;
    while (i < argc) {
        std::string_view flag;
        std::optional<std::string_view> inline_val;
        SplitFlagEq(argv[i], flag, inline_val);

        auto take_val = [&](std::string_view opt_name) -> std::optional<std::string_view> {
            if (inline_val) return *inline_val;
            if (i + 1 >= argc) {
                std::println(stderr, "error: {} requires a value", opt_name);
                return std::nullopt;
            }
            return std::string_view(argv[++i]);
        };

        if (flag == "-h" || flag == "--help") {
            PrintUsage(stdout);
            return 0;
        }
        if (flag == "-v" || flag == "--version") {
            std::println("whisk {}", WHISKDB_VERSION);
            return 0;
        }
        if (flag == "--json") {
            json_mode = true;
            ++i;
            continue;
        }
        if (flag == "--host") {
            auto val = take_val(flag);
            if (!val) return 2;
            host = std::string(*val);
            ++i;
            continue;
        }
        if (flag == "--port") {
            auto val = take_val(flag);
            if (!val) return 2;
            auto p = ParseUintInRange(*val, 1, 65535);
            if (!p) {
                std::println(stderr, "error: invalid port '{}' (expected 1-65535)", *val);
                return 2;
            }
            port = static_cast<uint16_t>(*p);
            ++i;
            continue;
        }
        if (flag == "--token") {
            auto val = take_val(flag);
            if (!val) return 2;
            token = std::string(*val);
            ++i;
            continue;
        }
        if (flag.starts_with("-")) {
            std::println(stderr, "error: unknown global option '{}'", argv[i]);
            PrintUsage(stderr);
            return 2;
        }
        break;
    }

    std::string_view cmd;
    if (i >= argc) {
        if (::isatty(STDIN_FILENO) != 0) {
            cmd = "repl";
        } else {
            PrintUsage(stderr);
            return 2;
        }
    } else {
        cmd = argv[i++];
    }

    auto take_sub_val = [&](int& idx, std::string_view flag,
                            const std::optional<std::string_view>& inline_val) -> std::optional<std::string_view> {
        if (inline_val) return *inline_val;
        if (idx + 1 >= argc) {
            std::println(stderr, "error: {} requires a value", flag);
            return std::nullopt;
        }
        return std::string_view(argv[++idx]);
    };

    // -------------------------------------------------------------------------
    // Local dev commands (no server connection needed!)
    // -------------------------------------------------------------------------
    if (cmd == "init") {
        std::optional<std::filesystem::path> dir;
        std::string tmpl = "counter";
        bool force = false;

        for (; i < argc; ++i) {
            std::string_view flag;
            std::optional<std::string_view> inline_val;
            SplitFlagEq(argv[i], flag, inline_val);

            if (flag == "-h" || flag == "--help") {
                PrintSubcommandHelp("init", stdout);
                return 0;
            }
            if (flag == "--json") { json_mode = true; continue; }
            if (flag == "--force") { force = true; continue; }
            if (flag == "--template" || flag == "-t") {
                auto val = take_sub_val(i, flag, inline_val);
                if (!val) return 2;
                tmpl = std::string(*val);
                continue;
            }
            if (flag.starts_with("-")) {
                std::println(stderr, "error: unknown option '{}' for init", argv[i]);
                return 2;
            }
            if (!dir) {
                dir = std::filesystem::path(argv[i]);
            } else {
                std::println(stderr, "error: unexpected argument '{}' for init", argv[i]);
                return 2;
            }
        }
        if (!dir) {
            std::println(stderr, "usage: whisk init <dir> [--template counter|drones|physics] [--force]");
            return 2;
        }

        auto res = InitProject(*dir, tmpl, force);
        if (!res) {
            std::println(stderr, "error: {}", res.error().Message());
            return 1;
        }
        if (json_mode) {
            std::println(
                R"({{"ok":true,"module_name":{},"template":{},"project_dir":{},"manifest":{},"entry":{},"gitignore":{}}})",
                JsonQuote(res->module_name), JsonQuote(res->template_name),
                JsonQuote(res->project_dir.string()), JsonQuote(res->manifest_path.string()),
                JsonQuote(res->entry_path.string()), JsonQuote(res->gitignore_path.string()));
        } else {
            std::println("Initialized WhiskDB module '{}' (template: {}) in {}",
                         res->module_name, res->template_name, res->project_dir.string());
            std::println("  manifest:  {}", res->manifest_path.string());
            std::println("  source:    {}", res->entry_path.string());
            std::println("  gitignore: {}", res->gitignore_path.string());
            std::println("Next steps:");
            std::println("  whisk test {}", res->project_dir.string());
            std::println("  whisk deploy {}", res->project_dir.string());
        }
        return 0;
    }

    if (cmd == "build") {
        std::filesystem::path target = ".";
        bool has_target = false;
        bool debug = false;
        std::optional<std::filesystem::path> sdk_include;

        for (; i < argc; ++i) {
            std::string_view flag;
            std::optional<std::string_view> inline_val;
            SplitFlagEq(argv[i], flag, inline_val);

            if (flag == "-h" || flag == "--help") {
                PrintSubcommandHelp("build", stdout);
                return 0;
            }
            if (flag == "--json") { json_mode = true; continue; }
            if (flag == "--debug" || flag == "-g") { debug = true; continue; }
            if (flag == "--sdk-include") {
                auto val = take_sub_val(i, flag, inline_val);
                if (!val) return 2;
                sdk_include = std::filesystem::path(*val);
                continue;
            }
            if (flag.starts_with("-")) {
                std::println(stderr, "error: unknown option '{}' for build", argv[i]);
                return 2;
            }
            if (!has_target) {
                target = std::filesystem::path(argv[i]);
                has_target = true;
            } else {
                std::println(stderr, "error: unexpected argument '{}' for build", argv[i]);
                return 2;
            }
        }

        auto res = BuildProject(target, sdk_include, debug);
        if (!res) {
            std::println(stderr, "error: {}", res.error().Message());
            return 1;
        }
        PrintBuildResult(*res, json_mode);
        return 0;
    }

    if (cmd == "test") {
        std::filesystem::path target = ".";
        bool has_target = false;
        std::optional<std::filesystem::path> sdk_include;

        for (; i < argc; ++i) {
            std::string_view flag;
            std::optional<std::string_view> inline_val;
            SplitFlagEq(argv[i], flag, inline_val);

            if (flag == "-h" || flag == "--help") {
                PrintSubcommandHelp("test", stdout);
                return 0;
            }
            if (flag == "--json") { json_mode = true; continue; }
            if (flag == "--sdk-include") {
                auto val = take_sub_val(i, flag, inline_val);
                if (!val) return 2;
                sdk_include = std::filesystem::path(*val);
                continue;
            }
            if (flag.starts_with("-")) {
                std::println(stderr, "error: unknown option '{}' for test", argv[i]);
                return 2;
            }
            if (!has_target) {
                target = std::filesystem::path(argv[i]);
                has_target = true;
            } else {
                std::println(stderr, "error: unexpected argument '{}' for test", argv[i]);
                return 2;
            }
        }

        auto res = TestProject(target, sdk_include);
        if (!res) {
            std::println(stderr, "error: {}", res.error().Message());
            return 1;
        }

        if (json_mode) {
            std::string out = std::format(
                R"({{"ok":{},"module_name":{},"total":{},"passed":{},"failed":{},"total_exec_us":{},"results":[)",
                res->failed == 0 ? "true" : "false",
                JsonQuote(res->module_name), res->total, res->passed, res->failed, res->total_exec_us);
            for (size_t idx = 0; idx < res->results.size(); ++idx) {
                const auto& tc = res->results[idx];
                if (idx > 0) out += ",";
                out += std::format(R"({{"name":{},"passed":{},"exec_us":{},"error":{}}})",
                                   JsonQuote(tc.name), tc.passed ? "true" : "false",
                                   tc.exec_us, JsonQuote(tc.error));
            }
            out += "]}";
            std::println("{}", out);
        } else {
            std::println("Running {} test(s) for '{}'...", res->total, res->module_name);
            for (const auto& tc : res->results) {
                if (tc.passed) {
                    std::println("  [PASS] {} ({} us)", tc.name, tc.exec_us);
                } else {
                    std::println("  [FAIL] {} ({} us): {}", tc.name, tc.exec_us, tc.error);
                }
            }
            std::println("Result: {}/{} passed ({} us)", res->passed, res->total, res->total_exec_us);
        }
        return res->failed == 0 ? 0 : 1;
    }

    // -------------------------------------------------------------------------
    // Deploy (build locally first, then connect & publish)
    // -------------------------------------------------------------------------
    if (cmd == "deploy") {
        std::filesystem::path target = ".";
        bool has_target = false;
        bool debug = false;
        std::optional<std::string> name_override;
        std::optional<std::filesystem::path> sdk_include;

        for (; i < argc; ++i) {
            std::string_view flag;
            std::optional<std::string_view> inline_val;
            SplitFlagEq(argv[i], flag, inline_val);

            if (flag == "-h" || flag == "--help") {
                PrintSubcommandHelp("deploy", stdout);
                return 0;
            }
            if (flag == "--json") { json_mode = true; continue; }
            if (flag == "--debug" || flag == "-g") { debug = true; continue; }
            if (flag == "--name") {
                auto val = take_sub_val(i, flag, inline_val);
                if (!val) return 2;
                name_override = std::string(*val);
                continue;
            }
            if (flag == "--sdk-include") {
                auto val = take_sub_val(i, flag, inline_val);
                if (!val) return 2;
                sdk_include = std::filesystem::path(*val);
                continue;
            }
            if (flag.starts_with("-")) {
                std::println(stderr, "error: unknown option '{}' for deploy", argv[i]);
                return 2;
            }
            if (!has_target) {
                target = std::filesystem::path(argv[i]);
                has_target = true;
            } else {
                std::println(stderr, "error: unexpected argument '{}' for deploy", argv[i]);
                return 2;
            }
        }

        auto build_res = BuildProject(target, sdk_include, debug);
        if (!build_res) {
            std::println(stderr, "error: {}", build_res.error().Message());
            return 1;
        }
        const std::string deploy_name = name_override.value_or(build_res->module_name);

        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        if (!json_mode) {
            PrintBuildResult(*build_res, false);
        }
        return RunPublish(client, deploy_name, build_res->output_path, json_mode) ? 0 : 1;
    }

    // -------------------------------------------------------------------------
    // Server commands: validate command name before connecting
    // -------------------------------------------------------------------------
    const bool known_server_cmd =
        cmd == "repl" || cmd == "sql" || cmd == "tables" || cmd == "schema" ||
        cmd == "scan" || cmd == "subscribe" || cmd == "publish" ||
        cmd == "modules" || cmd == "list" ||
        cmd == "delete-module" || cmd == "delete" ||
        cmd == "call" || cmd == "logs" || cmd == "generate" ||
        cmd == "ping" || cmd == "stats" || cmd == "snapshot";

    if (!known_server_cmd) {
        std::println(stderr, "error: unknown command '{}'", cmd);
        PrintUsage(stderr);
        return 2;
    }

    // Check per-subcommand help flags anywhere in remaining args before connecting
    for (int hi = i; hi < argc; ++hi) {
        const std::string_view arg(argv[hi]);
        if (arg == "-h" || arg == "--help") {
            PrintSubcommandHelp(cmd, stdout);
            return 0;
        }
    }

    // Parse subcommand options before connecting so invalid usage exits cleanly with code 2
    if (cmd == "ping") {
        for (; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--json") { json_mode = true; continue; }
            std::println(stderr, "error: unexpected argument '{}' for ping", argv[i]);
            return 2;
        }
        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        auto r = client.Ping();
        if (!r) { std::println(stderr, "error: {}", r.error().Message()); return 1; }
        const uint32_t us = client.LastExecUs();
        if (json_mode) {
            std::println(R"({{"ok":true,"pong":true,"exec_us":{}}})", us);
        } else {
            std::println("PONG ({} us)", us);
        }
        return 0;
    }

    if (cmd == "stats") {
        for (; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--json") { json_mode = true; continue; }
            std::println(stderr, "error: unexpected argument '{}' for stats", argv[i]);
            return 2;
        }
        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        return PrintStats(client, json_mode) ? 0 : 1;
    }

    if (cmd == "snapshot") {
        for (; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--json") { json_mode = true; continue; }
            std::println(stderr, "error: unexpected argument '{}' for snapshot", argv[i]);
            return 2;
        }
        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        return RunSnapshot(client, json_mode) ? 0 : 1;
    }

    if (cmd == "tables") {
        for (; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--json") { json_mode = true; continue; }
            std::println(stderr, "error: unexpected argument '{}' for tables", argv[i]);
            return 2;
        }
        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        return PrintTables(client, json_mode) ? 0 : 1;
    }

    if (cmd == "schema") {
        std::optional<std::string_view> tname;
        for (; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--json") { json_mode = true; continue; }
            if (!tname && !std::string_view(argv[i]).starts_with("-")) {
                tname = argv[i];
                continue;
            }
            std::println(stderr, "error: unexpected argument '{}' for schema", argv[i]);
            return 2;
        }
        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        return PrintSchema(client, tname, json_mode) ? 0 : 1;
    }

    if (cmd == "scan") {
        std::optional<std::string_view> tname;
        std::optional<size_t> limit;
        for (; i < argc; ++i) {
            std::string_view flag;
            std::optional<std::string_view> inline_val;
            SplitFlagEq(argv[i], flag, inline_val);

            if (flag == "--json") { json_mode = true; continue; }
            if (flag == "--limit") {
                auto val = take_sub_val(i, flag, inline_val);
                if (!val) return 2;
                auto lim = ParseUintInRange(*val, 0, std::numeric_limits<size_t>::max());
                if (!lim) {
                    std::println(stderr, "error: invalid --limit '{}'", *val);
                    return 2;
                }
                limit = static_cast<size_t>(*lim);
                continue;
            }
            if (flag.starts_with("-")) {
                std::println(stderr, "error: unknown option '{}' for scan", argv[i]);
                return 2;
            }
            if (!tname) {
                tname = argv[i];
            } else {
                std::println(stderr, "error: unexpected argument '{}' for scan", argv[i]);
                return 2;
            }
        }
        if (!tname) {
            std::println(stderr, "usage: whisk scan <table> [--limit N]");
            return 2;
        }
        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        return RunScan(client, *tname, limit, json_mode) ? 0 : 1;
    }

    if (cmd == "subscribe") {
        std::optional<std::string_view> tname;
        bool send_snapshot = true;
        for (; i < argc; ++i) {
            const std::string_view a = argv[i];
            if (a == "--json") { json_mode = true; continue; }
            if (a == "--no-snapshot") { send_snapshot = false; continue; }
            if (a.starts_with("-")) {
                std::println(stderr, "error: unknown option '{}' for subscribe", a);
                return 2;
            }
            if (!tname) {
                tname = a;
            } else {
                std::println(stderr, "error: unexpected argument '{}' for subscribe", a);
                return 2;
            }
        }
        if (!tname) {
            std::println(stderr, "usage: whisk subscribe <table> [--no-snapshot]");
            return 2;
        }
        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        return RunSubscribeStream(client, *tname, send_snapshot, json_mode) ? 0 : 1;
    }

    if (cmd == "sql") {
        std::optional<std::string> query;
        std::optional<std::filesystem::path> file_path;
        for (; i < argc; ++i) {
            std::string_view flag;
            std::optional<std::string_view> inline_val;
            SplitFlagEq(argv[i], flag, inline_val);

            if (flag == "--json") { json_mode = true; continue; }
            if (flag == "-f" || flag == "--file") {
                auto val = take_sub_val(i, flag, inline_val);
                if (!val) return 2;
                file_path = std::filesystem::path(*val);
                continue;
            }
            if (flag.starts_with("-")) {
                std::println(stderr, "error: unknown option '{}' for sql", argv[i]);
                return 2;
            }
            if (!query) {
                query = argv[i];
            } else {
                std::println(stderr, "error: unexpected argument '{}' for sql", argv[i]);
                return 2;
            }
        }
        if (query && file_path) {
            std::println(stderr, "error: specify either a SQL query or -f <file.sql>, not both");
            return 2;
        }
        if (!query && !file_path) {
            std::println(stderr, "usage: whisk sql \"<query>\" | whisk sql -f <file.sql>");
            return 2;
        }

        std::string sql_text;
        if (file_path) {
            auto txt = ReadFileText(*file_path);
            if (!txt) {
                std::println(stderr, "error: {}", txt.error().Message());
                return 1;
            }
            sql_text = std::move(*txt);
        } else {
            sql_text = std::move(*query);
        }

        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        return RunSqlStatements(client, sql_text, json_mode, false) ? 0 : 1;
    }

    if (cmd == "repl") {
        for (; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--json") { json_mode = true; continue; }
            std::println(stderr, "error: unexpected argument '{}' for repl", argv[i]);
            return 2;
        }
        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        return RunRepl(client, host, port, json_mode);
    }

    if (cmd == "modules" || cmd == "list") {
        for (; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--json") { json_mode = true; continue; }
            std::println(stderr, "error: unexpected argument '{}' for {}", argv[i], cmd);
            return 2;
        }
        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        return PrintModules(client, json_mode) ? 0 : 1;
    }

    if (cmd == "publish") {
        std::vector<std::string_view> pos;
        for (; i < argc; ++i) {
            const std::string_view a = argv[i];
            if (a == "--json") { json_mode = true; continue; }
            if (a.starts_with("-")) {
                std::println(stderr, "error: unknown option '{}' for publish", a);
                return 2;
            }
            pos.push_back(a);
        }
        if (pos.size() != 2) {
            std::println(stderr, "usage: whisk publish <module_name> <file.wasm>");
            return 2;
        }
        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        return RunPublish(client, pos[0], pos[1], json_mode) ? 0 : 1;
    }

    if (cmd == "delete-module" || cmd == "delete") {
        std::optional<std::string_view> mname;
        for (; i < argc; ++i) {
            const std::string_view a = argv[i];
            if (a == "--json") { json_mode = true; continue; }
            if (a.starts_with("-")) {
                std::println(stderr, "error: unknown option '{}' for {}", a, cmd);
                return 2;
            }
            if (!mname) mname = a;
            else {
                std::println(stderr, "error: unexpected argument '{}' for {}", a, cmd);
                return 2;
            }
        }
        if (!mname) {
            std::println(stderr, "usage: whisk {} <module_name>", cmd);
            return 2;
        }
        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        return RunDeleteModule(client, *mname, json_mode) ? 0 : 1;
    }

    if (cmd == "logs") {
        std::optional<std::string_view> mname;
        uint32_t limit = 0;
        for (; i < argc; ++i) {
            std::string_view flag;
            std::optional<std::string_view> inline_val;
            SplitFlagEq(argv[i], flag, inline_val);

            if (flag == "--json") { json_mode = true; continue; }
            if (flag == "--limit") {
                auto val = take_sub_val(i, flag, inline_val);
                if (!val) return 2;
                auto lim = ParseUintInRange(*val, 0, std::numeric_limits<uint32_t>::max());
                if (!lim) {
                    std::println(stderr, "error: invalid --limit '{}'", *val);
                    return 2;
                }
                limit = static_cast<uint32_t>(*lim);
                continue;
            }
            if (flag.starts_with("-")) {
                std::println(stderr, "error: unknown option '{}' for logs", argv[i]);
                return 2;
            }
            if (!mname) mname = argv[i];
            else {
                std::println(stderr, "error: unexpected argument '{}' for logs", argv[i]);
                return 2;
            }
        }
        if (!mname) {
            std::println(stderr, "usage: whisk logs <module> [--limit N] [--json]");
            return 2;
        }
        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        return PrintModuleLogs(client, *mname, limit, json_mode) ? 0 : 1;
    }

    if (cmd == "generate") {
        std::optional<std::string_view> target_lang;
        std::optional<std::filesystem::path> out_path;
        std::string client_import = "./whiskdb_client.ts";
        std::optional<std::string_view> module_filter;

        for (; i < argc; ++i) {
            std::string_view flag;
            std::optional<std::string_view> inline_val;
            SplitFlagEq(argv[i], flag, inline_val);

            if (flag == "--json") { json_mode = true; continue; }
            if (flag == "--out" || flag == "-o") {
                auto val = take_sub_val(i, flag, inline_val);
                if (!val) return 2;
                out_path = std::filesystem::path(*val);
                continue;
            }
            if (flag == "--client-import") {
                auto val = take_sub_val(i, flag, inline_val);
                if (!val) return 2;
                client_import = std::string(*val);
                continue;
            }
            if (flag == "--module") {
                auto val = take_sub_val(i, flag, inline_val);
                if (!val) return 2;
                module_filter = *val;
                continue;
            }
            if (flag.starts_with("-")) {
                std::println(stderr, "error: unknown option '{}' for generate", argv[i]);
                return 2;
            }
            if (!target_lang) target_lang = argv[i];
            else {
                std::println(stderr, "error: unexpected argument '{}' for generate", argv[i]);
                return 2;
            }
        }
        if (!target_lang || (*target_lang != "ts" && *target_lang != "typescript")) {
            std::println(stderr, "usage: whisk generate ts [--out <file>] [--client-import <path>] [--module <name>]");
            return 2;
        }
        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        return RunGenerateTs(client, out_path, client_import, module_filter, json_mode) ? 0 : 1;
    }

    if (cmd == "call") {
        std::optional<std::string_view> mod;
        std::optional<std::string_view> fn;
        CallInput input;

        for (; i < argc; ++i) {
            std::string_view flag;
            std::optional<std::string_view> inline_val;
            SplitFlagEq(argv[i], flag, inline_val);

            if (flag == "--json") { json_mode = true; continue; }
            if (flag == "--hex") {
                auto val = take_sub_val(i, flag, inline_val);
                if (!val) return 2;
                input.hex_args = std::string(*val);
                continue;
            }
            if (flag == "--bin") {
                auto val = take_sub_val(i, flag, inline_val);
                if (!val) return 2;
                input.bin_file = std::filesystem::path(*val);
                continue;
            }
            // Note: negative JSON numbers like "-5" shouldn't be mistaken for flags once mod+fn are parsed
            if (!mod) {
                if (flag.starts_with("-")) {
                    std::println(stderr, "error: unknown option '{}' for call", argv[i]);
                    return 2;
                }
                mod = argv[i];
            } else if (!fn) {
                if (flag.starts_with("-")) {
                    std::println(stderr, "error: unknown option '{}' for call", argv[i]);
                    return 2;
                }
                fn = argv[i];
            } else if (!input.json_args) {
                input.json_args = argv[i];
            } else {
                std::println(stderr, "error: unexpected argument '{}' for call", argv[i]);
                return 2;
            }
        }
        if (!mod || !fn) {
            std::println(stderr, "usage: whisk call <module> <func> [args_json | --hex <hex> | --bin <file>]");
            return 2;
        }
        WhiskClient client;
        if (!ConnectAndAuth(client, host, port, token)) {
            return 1;
        }
        return RunCall(client, *mod, *fn, input, json_mode, false) ? 0 : 1;
    }

    PrintUsage(stderr);
    return 2;
}
