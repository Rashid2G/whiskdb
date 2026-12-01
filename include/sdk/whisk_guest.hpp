#ifndef WHISK_GUEST_HPP
#define WHISK_GUEST_HPP

#include <stddef.h>
#include <stdint.h>

// -----------------------------------------------------------------------------
// Freestanding Memory Intrinsics for -nostdlib --target=wasm32
// Marked visibility("hidden") so -Wl,--export-dynamic does not export them.
// Volatile byte loops prevent LLVM loop-idiom recognition from self-recursing.
// -----------------------------------------------------------------------------
#ifdef __wasm__
extern "C" {

__attribute__((weak, visibility("hidden")))
void* memcpy(void* dest, const void* src, size_t n) {
    auto* d = static_cast<volatile uint8_t*>(dest);
    const auto* s = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < n; ++i) {
        d[i] = s[i];
    }
    return dest;
}

__attribute__((weak, visibility("hidden")))
void* memmove(void* dest, const void* src, size_t n) {
    auto* d = static_cast<volatile uint8_t*>(dest);
    const auto* s = static_cast<const uint8_t*>(src);
    if (d < s) {
        for (size_t i = 0; i < n; ++i) {
            d[i] = s[i];
        }
    } else if (d > s) {
        for (size_t i = n; i > 0; --i) {
            d[i - 1] = s[i - 1];
        }
    }
    return dest;
}

__attribute__((weak, visibility("hidden")))
void* memset(void* dest, int c, size_t n) {
    auto* d = static_cast<volatile uint8_t*>(dest);
    uint8_t val = static_cast<uint8_t>(c);
    for (size_t i = 0; i < n; ++i) {
        d[i] = val;
    }
    return dest;
}

} // extern "C"
#endif

// -----------------------------------------------------------------------------
// Host Imports (exact match to Whisk Host ABI in src/wasm/host_abi.cpp)
// -----------------------------------------------------------------------------
extern "C" {
    [[clang::import_module("whisk"), clang::import_name("whisk_db_exec")]]
    int64_t whisk_db_exec(int32_t sql_ptr, int32_t sql_len, int32_t params_ptr, int32_t params_len);

    [[clang::import_module("whisk"), clang::import_name("whisk_db_query")]]
    int32_t whisk_db_query(int32_t sql_ptr, int32_t sql_len, int32_t params_ptr, int32_t params_len,
                           int32_t out_ptr, int32_t out_cap);

    [[clang::import_module("whisk"), clang::import_name("whisk_log")]]
    void whisk_log(int32_t level, int32_t msg_ptr, int32_t msg_len);

    [[clang::import_module("whisk"), clang::import_name("whisk_now_ms")]]
    int64_t whisk_now_ms();

    [[clang::import_module("whisk"), clang::import_name("whisk_last_insert_rowid")]]
    int64_t whisk_last_insert_rowid();

    [[clang::import_module("whisk"), clang::import_name("whisk_last_error")]]
    int32_t whisk_last_error(int32_t out_ptr, int32_t out_cap);
}

// -----------------------------------------------------------------------------
// Guest Static Arenas and Required Exports
// -----------------------------------------------------------------------------
alignas(8) static uint8_t g_whisk_heap[1024 * 1024];
static int32_t g_whisk_heap_offset = 8; // initial offset 8 so valid pointers are non-zero

alignas(8) static uint8_t g_whisk_result_buf[256 * 1024];
static int32_t g_whisk_result_len = 0;

extern "C" {

__attribute__((used, visibility("default")))
int32_t whisk_alloc(int32_t size) {
    if (size < 0) {
        return 0;
    }
    int32_t aligned = (g_whisk_heap_offset + 7) & ~7;
    if (static_cast<uint64_t>(aligned) + static_cast<uint64_t>(size) > sizeof(g_whisk_heap)) {
        return 0;
    }
    int32_t ptr = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&g_whisk_heap[aligned]));
    g_whisk_heap_offset = aligned + size;
    return ptr;
}

__attribute__((used, visibility("default")))
void whisk_reset_heap() {
    g_whisk_heap_offset = 8;
}

__attribute__((used, visibility("default")))
int32_t whisk_result_ptr() {
    return static_cast<int32_t>(reinterpret_cast<uintptr_t>(g_whisk_result_buf));
}

__attribute__((used, visibility("default")))
int32_t whisk_result_len() {
    return g_whisk_result_len;
}

} // extern "C"

// -----------------------------------------------------------------------------
// Developer Macros
// -----------------------------------------------------------------------------
#define WHISK_INIT() extern "C" __attribute__((used, visibility("default"))) int32_t __init__()
#define WHISK_UPDATE() extern "C" __attribute__((used, visibility("default"))) int32_t __update__()
#define WHISK_FUNC(name) extern "C" __attribute__((used, visibility("default"))) int32_t name([[maybe_unused]] int32_t _whisk_args_ptr, [[maybe_unused]] int32_t _whisk_args_len)
#define WHISK_TEST(name) extern "C" __attribute__((used, visibility("default"))) int32_t test_##name([[maybe_unused]] int32_t _whisk_args_ptr, [[maybe_unused]] int32_t _whisk_args_len)
#define WHISK_ARGS() whisk::Args(_whisk_args_ptr, _whisk_args_len)

// -----------------------------------------------------------------------------
// Namespace whisk: Zero-Libc Ergonomic Helpers
// -----------------------------------------------------------------------------
namespace whisk {

struct StrView {
    const char* ptr{nullptr};
    size_t len{0};

    constexpr StrView() noexcept = default;
    constexpr StrView(const char* p, size_t n) noexcept : ptr(p), len(n) {}
    constexpr StrView(const char* s) noexcept : ptr(s), len(0) {
        if (s != nullptr) {
            while (s[len] != '\0') {
                ++len;
            }
        }
    }

    constexpr const char* data() const noexcept { return ptr; }
    constexpr size_t size() const noexcept { return len; }
    constexpr bool empty() const noexcept { return len == 0; }
    constexpr char operator[](size_t idx) const noexcept { return ptr[idx]; }

    constexpr bool equals(StrView o) const noexcept {
        if (len != o.len) return false;
        if (ptr == o.ptr) return true;
        for (size_t i = 0; i < len; ++i) {
            if (ptr[i] != o.ptr[i]) return false;
        }
        return true;
    }

    constexpr bool operator==(StrView o) const noexcept { return equals(o); }
    constexpr bool operator!=(StrView o) const noexcept { return !equals(o); }

    constexpr size_t find(StrView needle, size_t start = 0) const noexcept {
        if (needle.len == 0) {
            return (start <= len) ? start : ~size_t{0};
        }
        if (start + needle.len > len) {
            return ~size_t{0};
        }
        for (size_t i = start; i + needle.len <= len; ++i) {
            bool match = true;
            for (size_t j = 0; j < needle.len; ++j) {
                if (ptr[i + j] != needle.ptr[j]) {
                    match = false;
                    break;
                }
            }
            if (match) {
                return i;
            }
        }
        return ~size_t{0};
    }

    constexpr size_t find(char c, size_t start = 0) const noexcept {
        for (size_t i = start; i < len; ++i) {
            if (ptr[i] == c) return i;
        }
        return ~size_t{0};
    }

    constexpr StrView substr(size_t pos, size_t count = ~size_t{0}) const noexcept {
        if (pos >= len) {
            return StrView();
        }
        size_t rem = len - pos;
        if (count > rem) {
            count = rem;
        }
        return StrView(ptr + pos, count);
    }
};

inline StrView Args(int32_t ptr, int32_t len) {
    if (ptr <= 0 || len <= 0) {
        return StrView();
    }
    return StrView(reinterpret_cast<const char*>(static_cast<uintptr_t>(ptr)), static_cast<size_t>(len));
}

template <size_t N>
class Buf {
public:
    constexpr Buf() noexcept = default;

    void append_char(char c) noexcept {
        if (len_ < N) {
            data_[len_++] = c;
        } else {
            overflow_ = true;
        }
    }

    void append(StrView sv) noexcept {
        for (size_t i = 0; i < sv.size(); ++i) {
            append_char(sv[i]);
        }
    }

    void append_int(int64_t v) noexcept {
        if (v == 0) {
            append_char('0');
            return;
        }
        uint64_t u = 0;
        if (v < 0) {
            append_char('-');
            u = ~static_cast<uint64_t>(v) + 1ULL;
        } else {
            u = static_cast<uint64_t>(v);
        }
        char tmp[24];
        size_t count = 0;
        while (u > 0) {
            tmp[count++] = static_cast<char>('0' + (u % 10));
            u /= 10;
        }
        for (size_t i = count; i > 0; --i) {
            append_char(tmp[i - 1]);
        }
    }

    void append_double(double d) noexcept {
        if (d != d || d >= 1e18 || d <= -1e18) {
            append("null");
            return;
        }
        if (d < 0) {
            append_char('-');
            d = -d;
        }
        auto int_part = static_cast<uint64_t>(d);
        append_int(static_cast<int64_t>(int_part));
        append_char('.');
        double frac = d - static_cast<double>(int_part);
        for (int i = 0; i < 6; ++i) {
            frac *= 10.0;
            auto digit = static_cast<uint32_t>(frac);
            append_char(static_cast<char>('0' + digit));
            frac -= static_cast<double>(digit);
        }
        while (len_ > 2 && data_[len_ - 1] == '0' && data_[len_ - 2] != '.') {
            --len_;
        }
    }

    void append_json_str(StrView sv) noexcept {
        append_char('"');
        for (size_t i = 0; i < sv.size(); ++i) {
            char c = sv[i];
            switch (c) {
                case '"': append_char('\\'); append_char('"'); break;
                case '\\': append_char('\\'); append_char('\\'); break;
                case '\b': append_char('\\'); append_char('b'); break;
                case '\f': append_char('\\'); append_char('f'); break;
                case '\n': append_char('\\'); append_char('n'); break;
                case '\r': append_char('\\'); append_char('r'); break;
                case '\t': append_char('\\'); append_char('t'); break;
                default: {
                    unsigned char uc = static_cast<unsigned char>(c);
                    if (uc < 0x20) {
                        append("\\u00");
                        char hi = static_cast<char>(uc >> 4);
                        char lo = static_cast<char>(uc & 0x0F);
                        append_char(static_cast<char>(hi < 10 ? '0' + hi : 'a' + hi - 10));
                        append_char(static_cast<char>(lo < 10 ? '0' + lo : 'a' + lo - 10));
                    } else {
                        append_char(c);
                    }
                    break;
                }
            }
        }
        append_char('"');
    }

    constexpr StrView view() const noexcept {
        return StrView(data_, len_);
    }

    constexpr const char* data() const noexcept {
        return data_;
    }

    void clear() noexcept {
        len_ = 0;
        overflow_ = false;
    }

    constexpr size_t size() const noexcept {
        return len_;
    }

    constexpr size_t capacity() const noexcept {
        return N;
    }

    constexpr bool overflowed() const noexcept {
        return overflow_;
    }

private:
    char data_[N]{};
    size_t len_{0};
    bool overflow_{false};
};

namespace detail {

constexpr bool IsWs(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

inline size_t SkipWs(StrView s, size_t p) noexcept {
    while (p < s.size() && IsWs(s[p])) {
        ++p;
    }
    return p;
}

inline size_t SkipString(StrView s, size_t p) noexcept {
    if (p >= s.size() || s[p] != '"') {
        return ~size_t{0};
    }
    ++p;
    while (p < s.size()) {
        if (s[p] == '\\') {
            if (p + 1 >= s.size()) {
                return ~size_t{0};
            }
            p += 2;
            continue;
        }
        if (s[p] == '"') {
            return p + 1;
        }
        ++p;
    }
    return ~size_t{0};
}

inline size_t SkipValue(StrView s, size_t p) noexcept {
    p = SkipWs(s, p);
    if (p >= s.size()) {
        return ~size_t{0};
    }
    if (s[p] == '"') {
        return SkipString(s, p);
    }
    if (s[p] == '{' || s[p] == '[') {
        size_t depth = 0;
        while (p < s.size()) {
            char c = s[p];
            if (c == '"') {
                p = SkipString(s, p);
                if (p == ~size_t{0}) {
                    return ~size_t{0};
                }
                continue;
            }
            if (c == '{' || c == '[') {
                ++depth;
            } else if (c == '}' || c == ']') {
                if (depth == 0) {
                    return ~size_t{0};
                }
                --depth;
                if (depth == 0) {
                    return p + 1;
                }
            }
            ++p;
        }
        return ~size_t{0};
    }
    size_t start = p;
    while (p < s.size() && !IsWs(s[p]) && s[p] != ',' && s[p] != '}' && s[p] != ']') {
        ++p;
    }
    return (p > start) ? p : ~size_t{0};
}

inline int32_t HexVal(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

inline bool ParseHex4(StrView s, size_t pos, uint32_t& out) noexcept {
    if (pos + 4 > s.size()) {
        return false;
    }
    uint32_t val = 0;
    for (size_t i = 0; i < 4; ++i) {
        int32_t d = HexVal(s[pos + i]);
        if (d < 0) {
            return false;
        }
        val = (val << 4) | static_cast<uint32_t>(d);
    }
    out = val;
    return true;
}

inline size_t EncodeUtf8(uint32_t cp, char* dst, size_t cap, size_t written) noexcept {
    if (cp <= 0x7F) {
        if (written + 1 > cap) return ~size_t{0};
        dst[written] = static_cast<char>(cp);
        return written + 1;
    }
    if (cp <= 0x7FF) {
        if (written + 2 > cap) return ~size_t{0};
        dst[written] = static_cast<char>(0xC0 | (cp >> 6));
        dst[written + 1] = static_cast<char>(0x80 | (cp & 0x3F));
        return written + 2;
    }
    if (cp <= 0xFFFF) {
        if (written + 3 > cap) return ~size_t{0};
        dst[written] = static_cast<char>(0xE0 | (cp >> 12));
        dst[written + 1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        dst[written + 2] = static_cast<char>(0x80 | (cp & 0x3F));
        return written + 3;
    }
    if (written + 4 > cap) return ~size_t{0};
    dst[written] = static_cast<char>(0xF0 | (cp >> 18));
    dst[written + 1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    dst[written + 2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    dst[written + 3] = static_cast<char>(0x80 | (cp & 0x3F));
    return written + 4;
}

inline size_t FindTopLevelField(StrView json, StrView key) noexcept {
    if (json.empty() || key.empty()) {
        return ~size_t{0};
    }
    size_t p = SkipWs(json, 0);
    if (p >= json.size() || json[p] != '{') {
        return ~size_t{0};
    }
    ++p;
    while (p < json.size()) {
        p = SkipWs(json, p);
        if (p >= json.size() || json[p] == '}') {
            return ~size_t{0};
        }
        if (json[p] == ',') {
            p = SkipWs(json, p + 1);
            if (p >= json.size() || json[p] == '}') {
                return ~size_t{0};
            }
        }
        if (json[p] != '"') {
            return ~size_t{0};
        }
        size_t end_q = SkipString(json, p);
        if (end_q == ~size_t{0}) {
            return ~size_t{0};
        }
        StrView raw_key(json.data() + p + 1, end_q - p - 2);
        p = SkipWs(json, end_q);
        if (p >= json.size() || json[p] != ':') {
            return ~size_t{0};
        }
        p = SkipWs(json, p + 1);
        if (raw_key == key) {
            return p;
        }
        p = SkipValue(json, p);
        if (p == ~size_t{0}) {
            return ~size_t{0};
        }
    }
    return ~size_t{0};
}

inline bool ParseIntToken(StrView tok, int64_t& out) noexcept {
    if (tok.empty()) {
        return false;
    }
    size_t p = 0;
    bool neg = false;
    if (tok[p] == '-') {
        neg = true;
        ++p;
    }
    if (p >= tok.size() || tok[p] < '0' || tok[p] > '9') {
        return false;
    }
    uint64_t val = 0;
    const uint64_t limit = neg ? (uint64_t{1} << 63) : (uint64_t{0x7FFFFFFFFFFFFFFFULL});
    while (p < tok.size() && tok[p] >= '0' && tok[p] <= '9') {
        uint64_t digit = static_cast<uint64_t>(tok[p] - '0');
        if (val > (limit - digit) / 10ULL) {
            return false;
        }
        val = val * 10ULL + digit;
        ++p;
    }
    if (p != tok.size()) {
        return false;
    }
    if (neg) {
        out = (val == (uint64_t{1} << 63)) ? static_cast<int64_t>(-9223372036854775807LL - 1LL)
                                          : -static_cast<int64_t>(val);
    } else {
        out = static_cast<int64_t>(val);
    }
    return true;
}

inline bool ParseDoubleToken(StrView tok, double& out) noexcept {
    if (tok.empty()) {
        return false;
    }
    size_t p = 0;
    bool neg = false;
    if (tok[p] == '-') {
        neg = true;
        ++p;
    }
    if (p >= tok.size() || tok[p] < '0' || tok[p] > '9') {
        return false;
    }
    double val = 0.0;
    while (p < tok.size() && tok[p] >= '0' && tok[p] <= '9') {
        val = val * 10.0 + static_cast<double>(tok[p] - '0');
        ++p;
    }
    if (p < tok.size() && tok[p] == '.') {
        ++p;
        if (p >= tok.size() || tok[p] < '0' || tok[p] > '9') {
            return false;
        }
        double scale = 0.1;
        while (p < tok.size() && tok[p] >= '0' && tok[p] <= '9') {
            val += static_cast<double>(tok[p] - '0') * scale;
            scale *= 0.1;
            ++p;
        }
    }
    if (p < tok.size() && (tok[p] == 'e' || tok[p] == 'E')) {
        ++p;
        bool exp_neg = false;
        if (p < tok.size() && (tok[p] == '+' || tok[p] == '-')) {
            exp_neg = (tok[p] == '-');
            ++p;
        }
        if (p >= tok.size() || tok[p] < '0' || tok[p] > '9') {
            return false;
        }
        int exp = 0;
        while (p < tok.size() && tok[p] >= '0' && tok[p] <= '9') {
            if (exp < 1000) {
                exp = exp * 10 + (tok[p] - '0');
            }
            ++p;
        }
        double factor = 1.0;
        double base = exp_neg ? 0.1 : 10.0;
        while (exp > 0) {
            if (exp & 1) factor *= base;
            base *= base;
            exp >>= 1;
        }
        val *= factor;
    }
    if (p != tok.size()) {
        return false;
    }
    out = neg ? -val : val;
    return true;
}

inline StrView TrimWs(StrView s) noexcept {
    size_t b = 0;
    while (b < s.size() && IsWs(s[b])) ++b;
    size_t e = s.size();
    while (e > b && IsWs(s[e - 1])) --e;
    return s.substr(b, e - b);
}

} // namespace detail

inline int32_t JsonUnescape(StrView escaped, char* out_buf, size_t out_cap) noexcept {
    if (out_buf == nullptr && out_cap > 0) {
        return -1;
    }
    size_t written = 0;
    for (size_t i = 0; i < escaped.size(); ++i) {
        char c = escaped[i];
        if (c != '\\') {
            if (written + 1 > out_cap) return -1;
            out_buf[written++] = c;
            continue;
        }
        ++i;
        if (i >= escaped.size()) {
            return -1;
        }
        char esc = escaped[i];
        char decoded = 0;
        switch (esc) {
            case '"': decoded = '"'; break;
            case '\\': decoded = '\\'; break;
            case '/': decoded = '/'; break;
            case 'b': decoded = '\b'; break;
            case 'f': decoded = '\f'; break;
            case 'n': decoded = '\n'; break;
            case 'r': decoded = '\r'; break;
            case 't': decoded = '\t'; break;
            case 'u': {
                uint32_t cp = 0;
                if (!detail::ParseHex4(escaped, i + 1, cp)) {
                    return -1;
                }
                i += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 2 < escaped.size() &&
                    escaped[i + 1] == '\\' && escaped[i + 2] == 'u') {
                    uint32_t low = 0;
                    if (detail::ParseHex4(escaped, i + 3, low) && low >= 0xDC00 && low <= 0xDFFF) {
                        cp = 0x10000U + (((cp - 0xD800U) << 10) | (low - 0xDC00U));
                        i += 6;
                    }
                }
                size_t next_written = detail::EncodeUtf8(cp, out_buf, out_cap, written);
                if (next_written == ~size_t{0}) {
                    return -1;
                }
                written = next_written;
                continue;
            }
            default:
                return -1;
        }
        if (written + 1 > out_cap) return -1;
        out_buf[written++] = decoded;
    }
    return static_cast<int32_t>(written);
}

inline bool JsonGetInt(StrView json, StrView key, int64_t& out) {
    size_t p = detail::FindTopLevelField(json, key);
    if (p == ~size_t{0}) {
        return false;
    }
    size_t end = detail::SkipValue(json, p);
    if (end == ~size_t{0} || json[p] == '"' || json[p] == '{' || json[p] == '[') {
        return false;
    }
    return detail::ParseIntToken(detail::TrimWs(json.substr(p, end - p)), out);
}

inline int64_t JsonGetIntOr(StrView json, StrView key, int64_t fallback = 0) {
    int64_t val = fallback;
    if (JsonGetInt(json, key, val)) {
        return val;
    }
    return fallback;
}

inline bool JsonGetDouble(StrView json, StrView key, double& out) {
    size_t p = detail::FindTopLevelField(json, key);
    if (p == ~size_t{0}) {
        return false;
    }
    size_t end = detail::SkipValue(json, p);
    if (end == ~size_t{0} || json[p] == '"' || json[p] == '{' || json[p] == '[') {
        return false;
    }
    return detail::ParseDoubleToken(detail::TrimWs(json.substr(p, end - p)), out);
}

inline bool JsonGetBool(StrView json, StrView key, bool& out) {
    size_t p = detail::FindTopLevelField(json, key);
    if (p == ~size_t{0}) {
        return false;
    }
    size_t end = detail::SkipValue(json, p);
    if (end == ~size_t{0}) {
        return false;
    }
    StrView tok = detail::TrimWs(json.substr(p, end - p));
    if (tok == StrView("true", 4)) {
        out = true;
        return true;
    }
    if (tok == StrView("false", 5)) {
        out = false;
        return true;
    }
    return false;
}

inline bool JsonGetStr(StrView json, StrView key, StrView& out) {
    size_t p = detail::FindTopLevelField(json, key);
    if (p == ~size_t{0} || p >= json.size() || json[p] != '"') {
        return false;
    }
    size_t end_q = detail::SkipString(json, p);
    if (end_q == ~size_t{0}) {
        return false;
    }
    out = StrView(json.data() + p + 1, end_q - p - 2);
    return true;
}

inline bool JsonGetStrUnescaped(StrView json, StrView key, char* scratch, size_t cap, StrView& out) {
    StrView raw;
    if (!JsonGetStr(json, key, raw)) {
        return false;
    }
    int32_t decoded = JsonUnescape(raw, scratch, cap);
    if (decoded < 0) {
        return false;
    }
    out = StrView(scratch, static_cast<size_t>(decoded));
    return true;
}

class QueryCursor {
public:
    explicit QueryCursor(StrView query_json) noexcept {
        size_t rows_p = detail::FindTopLevelField(query_json, StrView("rows", 4));
        if (rows_p == ~size_t{0} || rows_p >= query_json.size() || query_json[rows_p] != '[') {
            return;
        }
        size_t rows_end = detail::SkipValue(query_json, rows_p);
        if (rows_end == ~size_t{0} || rows_end < rows_p + 2) {
            return;
        }
        rows_inner_ = query_json.substr(rows_p + 1, rows_end - rows_p - 2);
        valid_ = true;

        size_t p = detail::SkipWs(rows_inner_, 0);
        while (p < rows_inner_.size()) {
            if (rows_inner_[p] != '[') {
                valid_ = false;
                row_count_ = 0;
                return;
            }
            size_t next = detail::SkipValue(rows_inner_, p);
            if (next == ~size_t{0}) {
                valid_ = false;
                row_count_ = 0;
                return;
            }
            ++row_count_;
            p = detail::SkipWs(rows_inner_, next);
            if (p < rows_inner_.size()) {
                if (rows_inner_[p] != ',') {
                    valid_ = false;
                    row_count_ = 0;
                    return;
                }
                p = detail::SkipWs(rows_inner_, p + 1);
                if (p >= rows_inner_.size()) {
                    valid_ = false;
                    row_count_ = 0;
                    return;
                }
            }
        }
    }

    bool Valid() const noexcept { return valid_; }
    size_t RowCount() const noexcept { return row_count_; }
    bool Empty() const noexcept { return row_count_ == 0; }

    bool IsNull(size_t row_idx, size_t col_idx) const noexcept {
        return CellToken(row_idx, col_idx) == StrView("null", 4);
    }

    bool GetInt(size_t row_idx, size_t col_idx, int64_t& out) const noexcept {
        StrView tok = CellToken(row_idx, col_idx);
        if (tok.empty() || tok[0] == '"') {
            return false;
        }
        return detail::ParseIntToken(tok, out);
    }

    bool GetDouble(size_t row_idx, size_t col_idx, double& out) const noexcept {
        StrView tok = CellToken(row_idx, col_idx);
        if (tok.empty() || tok[0] == '"') {
            return false;
        }
        return detail::ParseDoubleToken(tok, out);
    }

    bool GetStr(size_t row_idx, size_t col_idx, StrView& out) const noexcept {
        StrView tok = CellToken(row_idx, col_idx);
        if (tok.size() < 2 || tok[0] != '"' || tok[tok.size() - 1] != '"') {
            return false;
        }
        out = tok.substr(1, tok.size() - 2);
        return true;
    }

    bool GetStrUnescaped(size_t row_idx, size_t col_idx, char* scratch, size_t cap,
                         StrView& out) const noexcept {
        StrView raw;
        if (!GetStr(row_idx, col_idx, raw)) {
            return false;
        }
        int32_t decoded = JsonUnescape(raw, scratch, cap);
        if (decoded < 0) {
            return false;
        }
        out = StrView(scratch, static_cast<size_t>(decoded));
        return true;
    }

private:
    StrView RowSlice(size_t row_idx) const noexcept {
        if (!valid_ || row_idx >= row_count_) {
            return StrView();
        }
        size_t idx = 0;
        size_t p = detail::SkipWs(rows_inner_, 0);
        if (row_idx >= last_row_idx_) {
            idx = last_row_idx_;
            p = last_row_pos_;
        }
        while (idx < row_idx) {
            p = detail::SkipValue(rows_inner_, p);
            if (p == ~size_t{0}) return StrView();
            p = detail::SkipWs(rows_inner_, p);
            if (p >= rows_inner_.size() || rows_inner_[p] != ',') return StrView();
            p = detail::SkipWs(rows_inner_, p + 1);
            ++idx;
        }
        last_row_idx_ = idx;
        last_row_pos_ = p;
        size_t end = detail::SkipValue(rows_inner_, p);
        if (end == ~size_t{0} || end < p + 2) {
            return StrView();
        }
        return rows_inner_.substr(p + 1, end - p - 2);
    }

    StrView CellToken(size_t row_idx, size_t col_idx) const noexcept {
        StrView row = RowSlice(row_idx);
        if (row.empty()) {
            return StrView();
        }
        size_t p = detail::SkipWs(row, 0);
        for (size_t c = 0; c < col_idx; ++c) {
            if (p >= row.size()) return StrView();
            size_t next = detail::SkipValue(row, p);
            if (next == ~size_t{0}) return StrView();
            p = detail::SkipWs(row, next);
            if (p >= row.size() || row[p] != ',') return StrView();
            p = detail::SkipWs(row, p + 1);
        }
        if (p >= row.size()) return StrView();
        size_t end = detail::SkipValue(row, p);
        if (end == ~size_t{0}) return StrView();
        return detail::TrimWs(row.substr(p, end - p));
    }

    StrView rows_inner_;
    size_t row_count_{0};
    bool valid_{false};
    mutable size_t last_row_idx_{~size_t{0}};
    mutable size_t last_row_pos_{0};
};

inline bool QueryHasRows(StrView query_json) {
    QueryCursor cursor(query_json);
    return !cursor.Empty();
}

inline bool QueryRowInt(StrView query_json, size_t col_idx, int64_t& out) {
    QueryCursor cursor(query_json);
    return cursor.GetInt(0, col_idx, out);
}

inline bool QueryFirstInt(StrView query_json, int64_t& out) {
    return QueryRowInt(query_json, 0, out);
}

// -----------------------------------------------------------------------------
// Database, Log & Response Helpers
// -----------------------------------------------------------------------------
inline int64_t Exec(StrView sql, StrView params_json = StrView("[]", 2)) {
    int32_t sql_ptr = static_cast<int32_t>(reinterpret_cast<uintptr_t>(sql.data()));
    int32_t sql_len = static_cast<int32_t>(sql.size());
    int32_t p_ptr = static_cast<int32_t>(reinterpret_cast<uintptr_t>(params_json.data()));
    int32_t p_len = static_cast<int32_t>(params_json.size());
    return whisk_db_exec(sql_ptr, sql_len, p_ptr, p_len);
}

alignas(8) static char g_whisk_query_buf[256 * 1024];
alignas(8) static char g_whisk_error_buf[4 * 1024];
static int32_t g_last_query_status = 0;

inline StrView QueryInto(char* out_buf, size_t out_cap, StrView sql,
                         StrView params_json = StrView("[]", 2)) {
    if (out_buf == nullptr || out_cap == 0) {
        g_last_query_status = -1;
        return StrView();
    }
    int32_t sql_ptr = static_cast<int32_t>(reinterpret_cast<uintptr_t>(sql.data()));
    int32_t sql_len = static_cast<int32_t>(sql.size());
    int32_t p_ptr = static_cast<int32_t>(reinterpret_cast<uintptr_t>(params_json.data()));
    int32_t p_len = static_cast<int32_t>(params_json.size());
    int32_t out_ptr = static_cast<int32_t>(reinterpret_cast<uintptr_t>(out_buf));
    int32_t cap_i32 = static_cast<int32_t>(out_cap);

    int32_t rc = whisk_db_query(sql_ptr, sql_len, p_ptr, p_len, out_ptr, cap_i32);
    g_last_query_status = rc;
    if (rc < 0) {
        return StrView();
    }
    return StrView(out_buf, static_cast<size_t>(rc));
}

inline StrView Query(StrView sql, StrView params_json = StrView("[]", 2)) {
    return QueryInto(g_whisk_query_buf, sizeof(g_whisk_query_buf), sql, params_json);
}

inline int32_t LastQueryStatus() {
    return g_last_query_status;
}

inline int64_t NowMs() {
    return whisk_now_ms();
}

inline int64_t LastInsertRowId() {
    return whisk_last_insert_rowid();
}

inline StrView LastError() {
    int32_t out_ptr = static_cast<int32_t>(reinterpret_cast<uintptr_t>(g_whisk_error_buf));
    int32_t out_cap = static_cast<int32_t>(sizeof(g_whisk_error_buf));
    int32_t rc = whisk_last_error(out_ptr, out_cap);
    if (rc <= 0) {
        return StrView();
    }
    return StrView(g_whisk_error_buf, static_cast<size_t>(rc));
}

inline void LogTrace(StrView msg) {
    whisk_log(0, static_cast<int32_t>(reinterpret_cast<uintptr_t>(msg.data())), static_cast<int32_t>(msg.size()));
}

inline void LogDebug(StrView msg) {
    whisk_log(1, static_cast<int32_t>(reinterpret_cast<uintptr_t>(msg.data())), static_cast<int32_t>(msg.size()));
}

inline void LogInfo(StrView msg) {
    whisk_log(2, static_cast<int32_t>(reinterpret_cast<uintptr_t>(msg.data())), static_cast<int32_t>(msg.size()));
}

inline void LogWarn(StrView msg) {
    whisk_log(3, static_cast<int32_t>(reinterpret_cast<uintptr_t>(msg.data())), static_cast<int32_t>(msg.size()));
}

inline void LogError(StrView msg) {
    whisk_log(4, static_cast<int32_t>(reinterpret_cast<uintptr_t>(msg.data())), static_cast<int32_t>(msg.size()));
}

inline int32_t Ok(StrView json_response) {
    if (json_response.size() > sizeof(g_whisk_result_buf)) {
        constexpr char kTooLarge[] = "{\"error\":\"response exceeds 256 KiB result buffer\"}";
        constexpr size_t kLen = sizeof(kTooLarge) - 1;
        for (size_t i = 0; i < kLen; ++i) {
            g_whisk_result_buf[i] = static_cast<uint8_t>(kTooLarge[i]);
        }
        g_whisk_result_len = static_cast<int32_t>(kLen);
        return 1;
    }
    for (size_t i = 0; i < json_response.size(); ++i) {
        g_whisk_result_buf[i] = static_cast<uint8_t>(json_response[i]);
    }
    g_whisk_result_len = static_cast<int32_t>(json_response.size());
    return 0;
}

inline int32_t Error(StrView error_msg) {
    size_t to_copy = error_msg.size();
    if (to_copy > sizeof(g_whisk_result_buf)) {
        to_copy = sizeof(g_whisk_result_buf);
    }
    for (size_t i = 0; i < to_copy; ++i) {
        g_whisk_result_buf[i] = static_cast<uint8_t>(error_msg[i]);
    }
    g_whisk_result_len = static_cast<int32_t>(to_copy);
    return 1;
}

} // namespace whisk

#endif // WHISK_GUEST_HPP
