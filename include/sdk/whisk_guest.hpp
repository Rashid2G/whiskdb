#ifndef WHISK_GUEST_HPP
#define WHISK_GUEST_HPP

#include <stddef.h>
#include <stdint.h>

// -----------------------------------------------------------------------------
// WhiskDB v2.1 Zero-Overhead Freestanding C++23 Guest SDK
//
// Compile modules with:
//   clang++ --target=wasm32 -std=c++23 -O3 -mbulk-memory -msimd128 -nostdlib \
//           -fno-exceptions -fno-rtti -Wl,--no-entry -Wl,--export-dynamic \
//           -Iinclude/sdk my_module.cpp -o my_module.wasm
// -----------------------------------------------------------------------------

#ifdef __wasm__
extern "C" {

// Native bulk-memory intrinsics (lower directly to memory.copy / memory.fill!)
__attribute__((weak, visibility("hidden")))
void* memcpy(void* dest, const void* src, size_t n) {
    return __builtin_memcpy(dest, src, n);
}

__attribute__((weak, visibility("hidden")))
void* memmove(void* dest, const void* src, size_t n) {
    return __builtin_memmove(dest, src, n);
}

__attribute__((weak, visibility("hidden")))
void* memset(void* dest, int c, size_t n) {
    return __builtin_memset(dest, c, n);
}

__attribute__((weak, visibility("hidden")))
int memcmp(const void* a, const void* b, size_t n) {
    const auto* pa = static_cast<const uint8_t*>(a);
    const auto* pb = static_cast<const uint8_t*>(b);
    for (size_t i = 0; i < n; ++i) {
        if (pa[i] != pb[i]) return static_cast<int>(pa[i]) - static_cast<int>(pb[i]);
    }
    return 0;
}

} // extern "C"
#endif

// -----------------------------------------------------------------------------
// Direct Zero-SQL Host ABI Imports ("whisk" module)
// -----------------------------------------------------------------------------
namespace whisk_abi {
inline constexpr int32_t kIterEofBit  = 0x40000000;
inline constexpr int32_t kIterLenMask = 0x3FFFFFFF;

inline constexpr int32_t kRangeHasLo  = 0x01;
inline constexpr int32_t kRangeLoInc  = 0x02;
inline constexpr int32_t kRangeHasHi  = 0x04;
inline constexpr int32_t kRangeHiInc  = 0x08;
} // namespace whisk_abi

extern "C" {
    [[clang::import_module("whisk"), clang::import_name("table_id")]]
    int32_t whisk_table_id(int32_t name_ptr, int32_t name_len);

    [[clang::import_module("whisk"), clang::import_name("index_id")]]
    int32_t whisk_index_id(int32_t table_id, int32_t name_ptr, int32_t name_len);

    [[clang::import_module("whisk"), clang::import_name("create_table")]]
    int32_t whisk_create_table(int32_t schema_ptr, int32_t schema_len);

    [[clang::import_module("whisk"), clang::import_name("create_index")]]
    int32_t whisk_create_index(int32_t table_id, int32_t name_ptr, int32_t name_len,
                               int32_t col_id, int32_t kind);

    [[clang::import_module("whisk"), clang::import_name("table_count")]]
    int64_t whisk_table_count(int32_t table_id);

    [[clang::import_module("whisk"), clang::import_name("row_get_pk")]]
    int32_t whisk_row_get_pk(int32_t table_id, int64_t pk_u64, int32_t dst_ptr, int32_t dst_cap);

    [[clang::import_module("whisk"), clang::import_name("table_scan_into")]]
    int32_t whisk_table_scan_into(int32_t table_id, int32_t dst_ptr, int32_t dst_cap);

    [[clang::import_module("whisk"), clang::import_name("table_scan")]]
    int32_t whisk_table_scan(int32_t table_id);

    [[clang::import_module("whisk"), clang::import_name("index_scan_point")]]
    int32_t whisk_index_scan_point(int32_t table_id, int32_t index_id, int32_t key_ptr, int32_t key_len);

    [[clang::import_module("whisk"), clang::import_name("index_scan_range")]]
    int32_t whisk_index_scan_range(int32_t table_id, int32_t index_id,
                                   int32_t lo_ptr, int32_t lo_len,
                                   int32_t hi_ptr, int32_t hi_len, int32_t flags);

    [[clang::import_module("whisk"), clang::import_name("iter_advance")]]
    int32_t whisk_iter_advance(int32_t iter_id, int32_t dst_ptr, int32_t dst_cap);

    [[clang::import_module("whisk"), clang::import_name("iter_close")]]
    void whisk_iter_close(int32_t iter_id);

    [[clang::import_module("whisk"), clang::import_name("row_insert")]]
    int32_t whisk_row_insert(int32_t table_id, int32_t row_ptr, int32_t row_len);

    [[clang::import_module("whisk"), clang::import_name("rows_insert_batch")]]
    int32_t whisk_rows_insert_batch(int32_t table_id, int32_t buf_ptr, int32_t buf_len);

    [[clang::import_module("whisk"), clang::import_name("row_update_by_index")]]
    int32_t whisk_row_update_by_index(int32_t table_id, int32_t index_id, int32_t row_ptr, int32_t row_len);

    [[clang::import_module("whisk"), clang::import_name("rows_update_batch")]]
    int32_t whisk_rows_update_batch(int32_t table_id, int32_t index_id, int32_t buf_ptr, int32_t buf_len);

    [[clang::import_module("whisk"), clang::import_name("row_delete_by_index")]]
    int32_t whisk_row_delete_by_index(int32_t table_id, int32_t index_id, int32_t key_ptr, int32_t key_len);

    [[clang::import_module("whisk"), clang::import_name("row_delete_range")]]
    int32_t whisk_row_delete_range(int32_t table_id, int32_t index_id,
                                   int32_t lo_ptr, int32_t lo_len,
                                   int32_t hi_ptr, int32_t hi_len, int32_t flags);

    [[clang::import_module("whisk"), clang::import_name("table_clear")]]
    int32_t whisk_table_clear(int32_t table_id);

    [[clang::import_module("whisk"), clang::import_name("log")]]
    void whisk_log(int32_t level, int32_t msg_ptr, int32_t msg_len);

    [[clang::import_module("whisk"), clang::import_name("now_ms")]]
    int64_t whisk_now_ms();

    [[clang::import_module("whisk"), clang::import_name("last_error")]]
    int32_t whisk_last_error(int32_t dst_ptr, int32_t dst_cap);

    [[clang::import_module("whisk"), clang::import_name("set_error")]]
    void whisk_set_error(int32_t msg_ptr, int32_t msg_len);

    [[clang::import_module("whisk"), clang::import_name("caller_id")]]
    uint64_t whisk_caller_id();

    [[clang::import_module("whisk"), clang::import_name("schedule_tick")]]
    int32_t whisk_schedule_tick(int64_t interval_ms);
}

// -----------------------------------------------------------------------------
// Compact Static Arenas + Direct ABI Layout v2.1 Descriptor (28 bytes)
// Eliminates 4 setup/teardown trampolines per RPC and syncs schema_epoch!
// -----------------------------------------------------------------------------
alignas(8) static uint8_t g_whisk_args_buf[16 * 1024];
alignas(8) static uint8_t g_whisk_result_buf[64 * 1024];
alignas(8) static uint8_t g_whisk_heap[64 * 1024];
alignas(8) static uint8_t g_whisk_scan_buf[32 * 1024];
static uint32_t g_whisk_result_len = 0;
static uint32_t g_whisk_heap_offset = 8;
static uint32_t g_whisk_schema_epoch = 0;
static bool g_whisk_scan_buf_in_use = false;

struct WhiskAbiLayoutDesc {
    uint32_t args_buf_offset;
    uint32_t args_buf_cap;
    uint32_t result_buf_offset;
    uint32_t result_buf_cap;
    uint32_t result_len_offset;
    uint32_t heap_offset_addr;
    uint32_t schema_epoch_offset;
};
static_assert(sizeof(WhiskAbiLayoutDesc) == 28, "WhiskAbiLayoutDesc must be 28 bytes (v2.1)");
static WhiskAbiLayoutDesc g_whisk_abi_desc{};

extern "C" {

__attribute__((used, visibility("default")))
int32_t whisk_abi_layout() {
    g_whisk_abi_desc.args_buf_offset     = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_whisk_args_buf));
    g_whisk_abi_desc.args_buf_cap        = sizeof(g_whisk_args_buf);
    g_whisk_abi_desc.result_buf_offset   = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_whisk_result_buf));
    g_whisk_abi_desc.result_buf_cap      = sizeof(g_whisk_result_buf);
    g_whisk_abi_desc.result_len_offset   = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&g_whisk_result_len));
    g_whisk_abi_desc.heap_offset_addr    = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&g_whisk_heap_offset));
    g_whisk_abi_desc.schema_epoch_offset = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&g_whisk_schema_epoch));
    return static_cast<int32_t>(reinterpret_cast<uintptr_t>(&g_whisk_abi_desc));
}

__attribute__((used, visibility("default")))
int32_t whisk_alloc(int32_t size) {
    if (size < 0) return 0;
    const uint32_t aligned = (g_whisk_heap_offset + 7U) & ~7U;
    if (static_cast<uint64_t>(aligned) + static_cast<uint64_t>(size) > sizeof(g_whisk_heap)) {
        return 0;
    }
    const int32_t ptr = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&g_whisk_heap[aligned]));
    g_whisk_heap_offset = aligned + static_cast<uint32_t>(size);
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
    return static_cast<int32_t>(g_whisk_result_len);
}

} // extern "C"

// -----------------------------------------------------------------------------
// Function, Lifecycle, Test & Metadata Export Macros
// -----------------------------------------------------------------------------
#define WHISK_STR_IMPL_(x) #x
#define WHISK_STR_(x) WHISK_STR_IMPL_(x)

#define WHISK_INIT() \
    extern "C" __attribute__((used, visibility("default"))) int32_t __init__( \
        [[maybe_unused]] int32_t _args_ptr, [[maybe_unused]] int32_t _args_len)

#define WHISK_UPDATE() \
    extern "C" __attribute__((used, visibility("default"))) int32_t __update__( \
        [[maybe_unused]] int32_t _args_ptr, [[maybe_unused]] int32_t _args_len)

#define WHISK_ON_CONNECT() \
    extern "C" __attribute__((used, visibility("default"))) int32_t __on_connect__( \
        [[maybe_unused]] int32_t _args_ptr, [[maybe_unused]] int32_t _args_len)

#define WHISK_ON_DISCONNECT() \
    extern "C" __attribute__((used, visibility("default"))) int32_t __on_disconnect__( \
        [[maybe_unused]] int32_t _args_ptr, [[maybe_unused]] int32_t _args_len)

#define WHISK_TICK() \
    extern "C" __attribute__((used, visibility("default"))) int32_t __tick__( \
        [[maybe_unused]] int32_t _args_ptr, [[maybe_unused]] int32_t _args_len)

#define WHISK_FUNC(name) \
    extern "C" __attribute__((used, visibility("default"))) int32_t name( \
        [[maybe_unused]] int32_t _args_ptr, [[maybe_unused]] int32_t _args_len)

#define WHISK_TEST(name) \
    extern "C" __attribute__((used, visibility("default"))) int32_t test_##name( \
        [[maybe_unused]] int32_t _args_ptr, [[maybe_unused]] int32_t _args_len)

#define WHISK_ASSERT(cond) \
    do { \
        if (!(cond)) { \
            return ::whisk::err("WHISK_ASSERT failed at line " WHISK_STR_(__LINE__) ": " #cond, -1); \
        } \
    } while (0)

#define WHISK_ASSERT_EQ(a, b) \
    do { \
        const auto _whisk_lhs = (a); \
        const auto _whisk_rhs = (b); \
        if (!(_whisk_lhs == _whisk_rhs)) { \
            return ::whisk::err("WHISK_ASSERT_EQ failed at line " WHISK_STR_(__LINE__) ": " #a " == " #b, -1); \
        } \
    } while (0)

// -----------------------------------------------------------------------------
// Zero-Overhead Modern C++23 Guest API
// -----------------------------------------------------------------------------
namespace whisk {

inline int32_t PtrToI32(const void* p) noexcept {
    return static_cast<int32_t>(reinterpret_cast<uintptr_t>(p));
}

constexpr size_t StrLen(const char* s) noexcept {
    if (!s) return 0;
    size_t n = 0;
    while (s[n] != '\0') ++n;
    return n;
}

inline bool BytesEqual(const void* a, const void* b, size_t n) noexcept {
    const auto* pa = static_cast<const uint8_t*>(a);
    const auto* pb = static_cast<const uint8_t*>(b);
    for (size_t i = 0; i < n; ++i) {
        if (pa[i] != pb[i]) return false;
    }
    return true;
}

inline bool StrEqual(const char* a, const char* b) noexcept {
    if (a == b) return true;
    if (!a || !b) return false;
    size_t i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) return false;
        ++i;
    }
    return a[i] == b[i];
}

// -----------------------------------------------------------------------------
// Freestanding String / Bytes Views & Optional<T>
// -----------------------------------------------------------------------------
struct Str {
    const char* data{nullptr};
    uint32_t len{0};

    constexpr Str() noexcept = default;
    constexpr Str(const char* s, uint32_t n) noexcept : data(s), len(n) {}
    constexpr Str(const char* s) noexcept : data(s), len(static_cast<uint32_t>(StrLen(s))) {}

    constexpr uint32_t size() const noexcept { return len; }
    constexpr bool empty() const noexcept { return len == 0; }
    constexpr Str view() const noexcept { return *this; }
    constexpr const char* begin() const noexcept { return data; }
    constexpr const char* end() const noexcept { return data ? data + len : nullptr; }

    bool operator==(const Str& o) const noexcept {
        if (len != o.len) return false;
        if (len == 0 || data == o.data) return true;
        return BytesEqual(data, o.data, len);
    }
    bool operator==(const char* s) const noexcept { return *this == Str(s); }
    bool operator!=(const Str& o) const noexcept { return !(*this == o); }
    bool operator!=(const char* s) const noexcept { return !(*this == s); }
};

struct Bytes {
    const uint8_t* data{nullptr};
    uint32_t len{0};

    constexpr Bytes() noexcept = default;
    constexpr Bytes(const uint8_t* p, uint32_t n) noexcept : data(p), len(n) {}

    constexpr uint32_t size() const noexcept { return len; }
    constexpr bool empty() const noexcept { return len == 0; }
    constexpr Bytes view() const noexcept { return *this; }
    constexpr const uint8_t* begin() const noexcept { return data; }
    constexpr const uint8_t* end() const noexcept { return data ? data + len : nullptr; }

    bool operator==(const Bytes& o) const noexcept {
        if (len != o.len) return false;
        if (len == 0 || data == o.data) return true;
        return BytesEqual(data, o.data, len);
    }
    bool operator!=(const Bytes& o) const noexcept { return !(*this == o); }
};

template <typename T>
class Optional {
public:
    constexpr Optional() noexcept : value_{}, has_(false) {}
    constexpr Optional(const T& v) noexcept : value_(v), has_(true) {}

    constexpr bool has_value() const noexcept { return has_; }
    constexpr explicit operator bool() const noexcept { return has_; }

    constexpr T& value() noexcept { return value_; }
    constexpr const T& value() const noexcept { return value_; }
    constexpr T& operator*() noexcept { return value_; }
    constexpr const T& operator*() const noexcept { return value_; }
    constexpr T* operator->() noexcept { return &value_; }
    constexpr const T* operator->() const noexcept { return &value_; }
    constexpr T value_or(const T& fallback) const noexcept { return has_ ? value_ : fallback; }

private:
    T value_{};
    bool has_{false};
};

// -----------------------------------------------------------------------------
// Schema Type System & Minimal Freestanding Type Traits
// -----------------------------------------------------------------------------
enum class ColumnType : uint8_t {
    Bool   = 1,
    I32    = 2,
    I64    = 3,
    U32    = 4,
    U64    = 5,
    F32    = 6,
    F64    = 7,
    String = 8,
    Bytes  = 9,
};

enum class IndexKind : uint8_t {
    UniqueDirect = 0,
    UniqueHash   = 1,
    Hash         = 2,
    UniqueBTree  = 3,
    BTree        = 4,
};

inline constexpr uint8_t kColFlagNullable = 0x01;
inline constexpr uint8_t kColFlagPk       = 0x02;
inline constexpr uint8_t kColFlagAutoInc  = 0x04;

namespace detail {

template <typename T> struct RemoveCvRef { using type = T; };
template <typename T> struct RemoveCvRef<const T> : RemoveCvRef<T> {};
template <typename T> struct RemoveCvRef<volatile T> : RemoveCvRef<T> {};
template <typename T> struct RemoveCvRef<T&> : RemoveCvRef<T> {};
template <typename T> struct RemoveCvRef<T&&> : RemoveCvRef<T> {};
template <typename T> using RemoveCvRefT = typename RemoveCvRef<T>::type;

template <typename T, typename U> inline constexpr bool IsSameV = false;
template <typename T> inline constexpr bool IsSameV<T, T> = true;

template <typename T> inline constexpr bool IsCharArrayV = false;
template <size_t N> inline constexpr bool IsCharArrayV<char[N]> = true;
template <size_t N> inline constexpr bool IsCharArrayV<const char[N]> = true;

template <typename T>
inline constexpr bool IsStringLikeV =
    IsSameV<RemoveCvRefT<T>, const char*> ||
    IsSameV<RemoveCvRefT<T>, char*> ||
    IsCharArrayV<RemoveCvRefT<T>>;

template <typename T> inline constexpr bool IsIntegralImpl = false;
template <> inline constexpr bool IsIntegralImpl<bool> = true;
template <> inline constexpr bool IsIntegralImpl<int32_t> = true;
template <> inline constexpr bool IsIntegralImpl<uint32_t> = true;
template <> inline constexpr bool IsIntegralImpl<int64_t> = true;
template <> inline constexpr bool IsIntegralImpl<uint64_t> = true;
template <> inline constexpr bool IsIntegralImpl<long> = true;
template <> inline constexpr bool IsIntegralImpl<unsigned long> = true;
template <typename T> inline constexpr bool IsIntegralV = IsIntegralImpl<RemoveCvRefT<T>>;

template <typename T> inline constexpr bool IsNumericImpl = IsIntegralImpl<T>;
template <> inline constexpr bool IsNumericImpl<float> = true;
template <> inline constexpr bool IsNumericImpl<double> = true;
template <typename T> inline constexpr bool IsNumericV = IsNumericImpl<RemoveCvRefT<T>>;

template <typename T> struct TypeTagImpl { static constexpr uint8_t value = 0; };
template <> struct TypeTagImpl<bool>     { static constexpr uint8_t value = 1; };
template <> struct TypeTagImpl<int32_t>  { static constexpr uint8_t value = 2; };
template <> struct TypeTagImpl<int64_t>  { static constexpr uint8_t value = 3; };
template <> struct TypeTagImpl<uint32_t> { static constexpr uint8_t value = 4; };
template <> struct TypeTagImpl<uint64_t> { static constexpr uint8_t value = 5; };
template <> struct TypeTagImpl<float>    { static constexpr uint8_t value = 6; };
template <> struct TypeTagImpl<double>   { static constexpr uint8_t value = 7; };
template <> struct TypeTagImpl<Str>      { static constexpr uint8_t value = 8; };
template <> struct TypeTagImpl<Bytes>    { static constexpr uint8_t value = 9; };

template <size_t I, typename T>
struct Leaf {
    T value;
};

template <size_t... Is>
struct IndexSeq {};

template <size_t N, size_t... Is>
struct MakeIndexSeqImpl : MakeIndexSeqImpl<N - 1, N - 1, Is...> {};

template <size_t... Is>
struct MakeIndexSeqImpl<0, Is...> {
    using type = IndexSeq<Is...>;
};

template <size_t N>
using MakeIndexSeq = typename MakeIndexSeqImpl<N>::type;

template <typename Seq, typename... Ts>
struct PackImpl;

template <size_t... Is, typename... Ts>
struct PackImpl<IndexSeq<Is...>, Ts...> : Leaf<Is, Ts>... {
    constexpr PackImpl(Ts... vs) noexcept : Leaf<Is, Ts>{vs}... {}

    template <typename Fn>
    constexpr void for_each(Fn&& fn) const noexcept {
        (fn(static_cast<const Leaf<Is, Ts>&>(*this).value, static_cast<uint16_t>(Is)), ...);
    }

    template <typename Fn>
    constexpr bool for_each_while(Fn&& fn) const noexcept {
        return (fn(static_cast<const Leaf<Is, Ts>&>(*this).value, static_cast<uint16_t>(Is)) && ...);
    }
};

struct ScanBufGuard {
    bool owns_global{false};
    ScanBufGuard() noexcept {
        if (!g_whisk_scan_buf_in_use) {
            g_whisk_scan_buf_in_use = true;
            owns_global = true;
        }
    }
    ~ScanBufGuard() noexcept {
        if (owns_global) {
            g_whisk_scan_buf_in_use = false;
        }
    }
};

} // namespace detail

template <typename T>
inline constexpr uint8_t TypeTag = detail::TypeTagImpl<detail::RemoveCvRefT<T>>::value;

template <typename T>
inline constexpr bool IsVarLenV = (TypeTag<T> == 8 || TypeTag<T> == 9);

// -----------------------------------------------------------------------------
// Result, Error & Logging Helpers (No Silent Truncation!)
// -----------------------------------------------------------------------------
inline int32_t err(const char* msg, int32_t code = -1) noexcept {
    if (msg) {
        whisk_set_error(PtrToI32(msg), static_cast<int32_t>(StrLen(msg)));
    }
    return code;
}

inline int32_t err(Str msg, int32_t code = -1) noexcept {
    if (msg.data && msg.len > 0) {
        whisk_set_error(PtrToI32(msg.data), static_cast<int32_t>(msg.len));
    }
    return code;
}

inline int32_t SetResult(const void* data, uint32_t len) noexcept {
    if (len > sizeof(g_whisk_result_buf)) {
        g_whisk_result_len = 0;
        return err("result exceeds 64 KiB buffer", -1);
    }
    if (len > 0) {
        __builtin_memcpy(g_whisk_result_buf, data, len);
    }
    g_whisk_result_len = len;
    return 0;
}

template <typename T>
inline int32_t SetResultPod(const T& v) noexcept {
    return SetResult(&v, static_cast<uint32_t>(sizeof(T)));
}

inline int32_t ok() noexcept {
    g_whisk_result_len = 0;
    return 0;
}

inline int32_t ok(Str s) noexcept {
    return SetResult(s.data, s.len);
}

inline int32_t ok(const char* s) noexcept {
    return ok(Str(s));
}

inline int32_t ok(Bytes b) noexcept {
    return SetResult(b.data, b.len);
}

template <typename T>
inline int32_t ok(const T& val) noexcept {
    static_assert(__is_trivially_copyable(T),
                  "whisk::ok(val) requires trivially copyable POD, whisk::Str, or whisk::Bytes");
    return SetResult(&val, static_cast<uint32_t>(sizeof(T)));
}

inline void LogTrace(const char* msg) noexcept {
    whisk_log(0, PtrToI32(msg), static_cast<int32_t>(StrLen(msg)));
}

inline void LogDebug(const char* msg) noexcept {
    whisk_log(1, PtrToI32(msg), static_cast<int32_t>(StrLen(msg)));
}

inline void LogInfo(const char* msg) noexcept {
    whisk_log(2, PtrToI32(msg), static_cast<int32_t>(StrLen(msg)));
}

inline void LogWarn(const char* msg) noexcept {
    whisk_log(3, PtrToI32(msg), static_cast<int32_t>(StrLen(msg)));
}

inline void LogError(const char* msg) noexcept {
    whisk_log(4, PtrToI32(msg), static_cast<int32_t>(StrLen(msg)));
}

inline void LogTrace(Str msg) noexcept {
    if (msg.data && msg.len > 0) whisk_log(0, PtrToI32(msg.data), static_cast<int32_t>(msg.len));
}

inline void LogDebug(Str msg) noexcept {
    if (msg.data && msg.len > 0) whisk_log(1, PtrToI32(msg.data), static_cast<int32_t>(msg.len));
}

inline void LogInfo(Str msg) noexcept {
    if (msg.data && msg.len > 0) whisk_log(2, PtrToI32(msg.data), static_cast<int32_t>(msg.len));
}

inline void LogWarn(Str msg) noexcept {
    if (msg.data && msg.len > 0) whisk_log(3, PtrToI32(msg.data), static_cast<int32_t>(msg.len));
}

inline void LogError(Str msg) noexcept {
    if (msg.data && msg.len > 0) whisk_log(4, PtrToI32(msg.data), static_cast<int32_t>(msg.len));
}

/// Freestanding stack-allocated string formatter for guest logs and errors.
template <size_t N = 256>
class FmtBuf {
    static_assert(N >= 2, "FmtBuf requires capacity >= 2");

public:
    constexpr FmtBuf() noexcept { buf_[0] = '\0'; }

    void clear() noexcept {
        pos_ = 0;
        buf_[0] = '\0';
    }

    size_t size() const noexcept { return pos_; }
    const char* c_str() const noexcept { return buf_; }
    Str view() const noexcept { return Str(buf_, static_cast<uint32_t>(pos_)); }

    FmtBuf& ch(char c) noexcept {
        if (pos_ + 1 < N) {
            buf_[pos_++] = c;
            buf_[pos_] = '\0';
        }
        return *this;
    }

    FmtBuf& str(Str s) noexcept {
        if (!s.data || s.len == 0) return *this;
        const size_t avail = (N - 1) - pos_;
        const size_t n = static_cast<size_t>(s.len) < avail ? static_cast<size_t>(s.len) : avail;
        if (n > 0) {
            __builtin_memcpy(buf_ + pos_, s.data, n);
            pos_ += n;
            buf_[pos_] = '\0';
        }
        return *this;
    }

    FmtBuf& str(const char* s) noexcept {
        return s ? str(Str(s)) : *this;
    }

    FmtBuf& u64(uint64_t v) noexcept {
        char rev[24]{};
        size_t n = 0;
        if (v == 0) {
            rev[n++] = '0';
        } else {
            while (v > 0 && n < sizeof(rev)) {
                rev[n++] = static_cast<char>('0' + (v % 10ULL));
                v /= 10ULL;
            }
        }
        while (n > 0) ch(rev[--n]);
        return *this;
    }

    FmtBuf& i64(int64_t v) noexcept {
        if (v < 0) {
            ch('-');
            const uint64_t mag = uint64_t{0} - static_cast<uint64_t>(v);
            return u64(mag);
        }
        return u64(static_cast<uint64_t>(v));
    }

    FmtBuf& f64(double v, int decimals = 2) noexcept {
        if (__builtin_isnan(v)) return str("nan");
        if (__builtin_isinf(v)) return str(v < 0.0 ? "-inf" : "inf");
        if (v < 0.0) {
            ch('-');
            v = -v;
        }
        if (decimals < 0) decimals = 0;
        if (decimals > 9) decimals = 9;
        uint64_t scale = 1;
        for (int i = 0; i < decimals; ++i) scale *= 10ULL;
        if (v >= 1e15) {
            return str("ovf");
        }
        const uint64_t scaled = static_cast<uint64_t>(v * static_cast<double>(scale) + 0.5);
        u64(scaled / scale);
        if (decimals > 0) {
            ch('.');
            uint64_t frac = scaled % scale;
            char digits[10]{};
            for (int i = decimals - 1; i >= 0; --i) {
                digits[i] = static_cast<char>('0' + (frac % 10ULL));
                frac /= 10ULL;
            }
            str(Str(digits, static_cast<uint32_t>(decimals)));
        }
        return *this;
    }

private:
    char buf_[N]{};
    size_t pos_{0};
};

inline int64_t NowMs() noexcept {
    return whisk_now_ms();
}

inline uint64_t CallerId() noexcept {
    return whisk_caller_id();
}

inline int32_t ScheduleTick(uint64_t interval_ms) noexcept {
    return whisk_schedule_tick(static_cast<int64_t>(interval_ms));
}

// -----------------------------------------------------------------------------
// Zero-Copy WBIN Reader & Writer (Supports POD, bool, Str, Bytes)
// -----------------------------------------------------------------------------
class Reader {
public:
    Reader(const uint8_t* data, size_t len) noexcept : data_(data), len_(len), pos_(0) {}
    Reader(int32_t ptr, int32_t len) noexcept
        : data_(reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(ptr))),
          len_(len > 0 ? static_cast<size_t>(len) : 0),
          pos_(0) {}

    size_t Remaining() const noexcept { return len_ - pos_; }
    bool Eof() const noexcept { return pos_ >= len_; }
    const uint8_t* Cur() const noexcept { return data_ + pos_; }
    size_t Offset() const noexcept { return pos_; }

    template <typename T>
    bool Read(T& out) noexcept {
        if constexpr (detail::IsSameV<T, Str>) {
            const uint8_t* p = nullptr;
            uint32_t n = 0;
            if (!ReadBytes(p, n)) return false;
            out = Str(reinterpret_cast<const char*>(p), n);
            return true;
        } else if constexpr (detail::IsSameV<T, Bytes>) {
            const uint8_t* p = nullptr;
            uint32_t n = 0;
            if (!ReadBytes(p, n)) return false;
            out = Bytes(p, n);
            return true;
        } else if constexpr (detail::IsSameV<T, bool>) {
            uint8_t b = 0;
            if (1 > Remaining()) return false;
            b = data_[pos_++];
            if (b > 1) return false;
            out = (b != 0);
            return true;
        } else {
            if (sizeof(T) > Remaining()) return false;
            __builtin_memcpy(&out, data_ + pos_, sizeof(T));
            pos_ += sizeof(T);
            return true;
        }
    }

    template <typename... Args>
    bool ReadAll(Args&... args) noexcept {
        return (Read(args) && ...);
    }

    bool ReadBytes(const uint8_t*& out_ptr, uint32_t& out_len) noexcept {
        if (4 > Remaining()) return false;
        __builtin_memcpy(&out_len, data_ + pos_, 4);
        pos_ += 4;
        if (out_len > Remaining()) return false;
        out_ptr = data_ + pos_;
        pos_ += out_len;
        return true;
    }

    bool Skip(size_t n) noexcept {
        if (n > Remaining()) return false;
        pos_ += n;
        return true;
    }

private:
    const uint8_t* data_;
    size_t len_;
    size_t pos_;
};

class Writer {
public:
    Writer(uint8_t* buf, size_t cap) noexcept : buf_(buf), cap_(cap), pos_(0) {}

    size_t Size() const noexcept { return pos_; }
    size_t Capacity() const noexcept { return cap_; }
    uint8_t* Data() noexcept { return buf_; }
    const uint8_t* Data() const noexcept { return buf_; }
    void Reset() noexcept { pos_ = 0; }

    template <typename T>
    bool Write(const T& v) noexcept {
        if constexpr (detail::IsSameV<T, Str>) {
            return WriteBytes(v.data, v.len);
        } else if constexpr (detail::IsSameV<T, Bytes>) {
            return WriteBytes(v.data, v.len);
        } else if constexpr (detail::IsStringLikeV<T>) {
            return WriteString(static_cast<const char*>(v));
        } else if constexpr (detail::IsSameV<T, bool>) {
            if (pos_ + 1 > cap_) return false;
            buf_[pos_++] = v ? 1 : 0;
            return true;
        } else {
            if (pos_ + sizeof(T) > cap_) return false;
            __builtin_memcpy(buf_ + pos_, &v, sizeof(T));
            pos_ += sizeof(T);
            return true;
        }
    }

    template <typename... Args>
    bool WriteAll(const Args&... args) noexcept {
        return (Write(args) && ...);
    }

    bool WriteString(const char* s) noexcept {
        const uint32_t len = static_cast<uint32_t>(StrLen(s));
        return WriteBytes(s, len);
    }

    bool WriteString(Str s) noexcept {
        return WriteBytes(s.data, s.len);
    }

    bool WriteBytes(const void* data, uint32_t len) noexcept {
        if (pos_ + 4 + static_cast<size_t>(len) > cap_) return false;
        __builtin_memcpy(buf_ + pos_, &len, 4);
        pos_ += 4;
        if (len > 0) {
            __builtin_memcpy(buf_ + pos_, data, len);
            pos_ += len;
        }
        return true;
    }

private:
    uint8_t* buf_;
    size_t cap_;
    size_t pos_;
};

// -----------------------------------------------------------------------------
// Packed POD Table Handle (Backwards-Compatible + Schema Epoch Invalidation)
// -----------------------------------------------------------------------------
template <typename Row>
class Table {
public:
    explicit Table(const char* table_name, const char* pk_index_name = nullptr) noexcept
        : name_(table_name), pk_index_name_(pk_index_name) {}

    void SyncEpoch() noexcept {
        if (cached_epoch_ != g_whisk_schema_epoch) [[unlikely]] {
            table_id_ = -1;
            pk_index_id_ = -1;
            cached_epoch_ = g_whisk_schema_epoch;
        }
    }

    int32_t Id() noexcept {
        SyncEpoch();
        if (table_id_ < 0) [[unlikely]] {
            table_id_ = whisk_table_id(PtrToI32(name_), static_cast<int32_t>(StrLen(name_)));
        }
        return table_id_;
    }

    int32_t IndexId(const char* idx_name) noexcept {
        return whisk_index_id(Id(), PtrToI32(idx_name), static_cast<int32_t>(StrLen(idx_name)));
    }

    int32_t PkIndexId() noexcept {
        SyncEpoch();
        if (pk_index_id_ < 0 && pk_index_name_ != nullptr) [[unlikely]] {
            pk_index_id_ = IndexId(pk_index_name_);
        }
        return pk_index_id_;
    }

    int64_t Count() noexcept {
        return whisk_table_count(Id());
    }

    /// 1 host call, 0 iterators, direct UniqueDirectIndex lookup straight into `out`!
    bool GetByPk(uint64_t pk, Row& out) noexcept {
        return whisk_row_get_pk(Id(), static_cast<int64_t>(pk), PtrToI32(&out),
                                static_cast<int32_t>(sizeof(Row))) == static_cast<int32_t>(sizeof(Row));
    }

    int32_t Insert(Row& row) noexcept {
        return whisk_row_insert(Id(), PtrToI32(&row), static_cast<int32_t>(sizeof(Row)));
    }

    int32_t InsertBatch(const Row* rows, size_t count) noexcept {
        return whisk_rows_insert_batch(Id(), PtrToI32(rows), static_cast<int32_t>(count * sizeof(Row)));
    }

    int32_t UpdateByIndex(int32_t idx_id, const Row& row) noexcept {
        return whisk_row_update_by_index(Id(), idx_id, PtrToI32(&row), static_cast<int32_t>(sizeof(Row)));
    }

    int32_t UpdateBatch(int32_t idx_id, const Row* rows, size_t count) noexcept {
        return whisk_rows_update_batch(Id(), idx_id, PtrToI32(rows), static_cast<int32_t>(count * sizeof(Row)));
    }

    int32_t Clear() noexcept {
        return whisk_table_clear(Id());
    }

    /// Batched 32 KiB scan invoking `fn(const Row&)` with 1 host call per 32 KiB of rows!
    template <typename Fn>
    int32_t ForEach(Fn&& fn) noexcept {
        const int32_t iter = whisk_table_scan(Id());
        if (iter < 0) return iter;
        detail::ScanBufGuard guard;
        uint8_t nested_buf[4096];
        uint8_t* buf = guard.owns_global ? g_whisk_scan_buf : nested_buf;
        const size_t buf_sz = guard.owns_global ? sizeof(g_whisk_scan_buf) : sizeof(nested_buf);
        constexpr int32_t kRowSz = static_cast<int32_t>(sizeof(Row));
        const int32_t chunk_cap = (static_cast<int32_t>(buf_sz) / kRowSz) * kRowSz;
        while (true) {
            const int32_t res = whisk_iter_advance(iter, PtrToI32(buf), chunk_cap);
            if (res < 0) return res;
            const bool eof = (res & whisk_abi::kIterEofBit) != 0;
            const int32_t nbytes = res & whisk_abi::kIterLenMask;
            const int32_t nrows = nbytes / kRowSz;
            const auto* rows = reinterpret_cast<const Row*>(buf);
            for (int32_t i = 0; i < nrows; ++i) {
                fn(rows[i]);
            }
            if (eof) break;
        }
        return 0;
    }

    /// Loads entire table directly into a caller-provided guest array in 1 host call (zero-copy fast path)!
    int32_t LoadAllInto(Row* dst, size_t max_rows) noexcept {
        constexpr int32_t kRowSz = static_cast<int32_t>(sizeof(Row));
        const int32_t direct = whisk_table_scan_into(
            Id(), PtrToI32(dst), static_cast<int32_t>(max_rows * sizeof(Row)));
        if (direct >= 0) {
            return direct / kRowSz;
        }
        const int32_t iter = whisk_table_scan(Id());
        if (iter < 0) return iter;
        size_t loaded = 0;
        while (loaded < max_rows) {
            const int32_t cap = static_cast<int32_t>((max_rows - loaded) * sizeof(Row));
            const int32_t res = whisk_iter_advance(iter, PtrToI32(dst + loaded), cap);
            if (res < 0) return res;
            const bool eof = (res & whisk_abi::kIterEofBit) != 0;
            const int32_t nbytes = res & whisk_abi::kIterLenMask;
            loaded += static_cast<size_t>(nbytes / kRowSz);
            if (eof) return static_cast<int32_t>(loaded);
        }
        whisk_iter_close(iter);
        return static_cast<int32_t>(loaded);
    }

private:
    const char* name_;
    const char* pk_index_name_;
    int32_t table_id_{-1};
    int32_t pk_index_id_{-1};
    uint32_t cached_epoch_{0xFFFFFFFFU};
};

// -----------------------------------------------------------------------------
// Modern C++23 Declarative Schema Descriptors (Fixed, Padded & Varlen Structs!)
// -----------------------------------------------------------------------------
template <typename Row, typename Field>
struct ColSpec {
    using row_type = Row;
    using field_type = Field;

    const char* name;
    Field Row::* member;
    uint8_t flags;

    static constexpr uint8_t type_tag = TypeTag<Field>;
    static_assert(type_tag != 0,
                  "Unsupported WhiskDB column field type (supported: bool, i32, i64, u32, u64, f32, f64, Str, Bytes)");
};

struct IndexSpec {
    const char* name;
    const char* col_name;
    IndexKind kind;
};

template <typename Row, typename Field>
constexpr ColSpec<Row, Field> col(const char* name, Field Row::* member, uint8_t flags = 0) noexcept {
    return ColSpec<Row, Field>{name, member, flags};
}

template <typename Row, typename Field>
constexpr ColSpec<Row, Field> pk(const char* name, Field Row::* member) noexcept {
    return ColSpec<Row, Field>{name, member, kColFlagPk};
}

template <typename Row, typename Field>
constexpr ColSpec<Row, Field> pk_auto(const char* name, Field Row::* member) noexcept {
    return ColSpec<Row, Field>{name, member, static_cast<uint8_t>(kColFlagPk | kColFlagAutoInc)};
}

constexpr IndexSpec index(const char* name, const char* col_name, IndexKind kind = IndexKind::BTree) noexcept {
    return IndexSpec{name, col_name, kind};
}

template <typename... Specs>
struct ColList {
    static constexpr size_t count = sizeof...(Specs);
    static constexpr bool has_varlen = (IsVarLenV<typename Specs::field_type> || ...);
    static constexpr size_t fixed_wbin_size = has_varlen ? 0 : (sizeof(typename Specs::field_type) + ... + 0);

    detail::PackImpl<detail::MakeIndexSeq<sizeof...(Specs)>, Specs...> items;

    constexpr explicit ColList(Specs... s) noexcept : items(s...) {}

    template <typename Fn>
    constexpr void for_each(Fn&& fn) const noexcept {
        items.for_each(fn);
    }

    template <typename Fn>
    constexpr bool for_each_while(Fn&& fn) const noexcept {
        return items.for_each_while(fn);
    }
};

template <typename... Specs>
constexpr ColList<Specs...> columns(Specs... s) noexcept {
    return ColList<Specs...>(s...);
}

// -----------------------------------------------------------------------------
// Lightweight Mutable Row Batch (1 table_scan_into + 1 rows_update_batch!)
// -----------------------------------------------------------------------------
template <typename Row, size_t N>
class Batch {
public:
    using CommitFn = int32_t (*)(void*, const Row*, size_t) noexcept;

    Batch() noexcept = default;
    Batch(void* table_ptr, CommitFn commit_fn) noexcept
        : table_ptr_(table_ptr), commit_fn_(commit_fn) {}

    Row* begin() noexcept { return data_; }
    Row* end() noexcept { return data_ + count_; }
    const Row* begin() const noexcept { return data_; }
    const Row* end() const noexcept { return data_ + count_; }
    Row* data() noexcept { return data_; }
    const Row* data() const noexcept { return data_; }

    size_t size() const noexcept { return count_; }
    bool empty() const noexcept { return count_ == 0; }
    static constexpr size_t capacity() noexcept { return N; }

    Row& operator[](size_t i) noexcept { return data_[i]; }
    const Row& operator[](size_t i) const noexcept { return data_[i]; }

    int32_t error() const noexcept { return err_; }
    bool ok() const noexcept { return err_ >= 0; }

    /// Persists all rows in this batch back to WhiskDB in a single rows_update_batch call.
    int32_t commit() noexcept {
        if (err_ < 0) return err_;
        if (!commit_fn_ || !table_ptr_ || count_ == 0) return 0;
        return commit_fn_(table_ptr_, data_, count_);
    }

    void set_count(size_t n) noexcept { count_ = n; }
    void set_error(int32_t e) noexcept { err_ = e; }

private:
    Row data_[N]{};
    size_t count_{0};
    int32_t err_{0};
    void* table_ptr_{nullptr};
    CommitFn commit_fn_{nullptr};
};

// -----------------------------------------------------------------------------
// TypedTable<Row, ColTuple>: Zero-Overhead Declarative Table Binding
// Works transparently with packed PODs, padded structs, and varlen Str/Bytes!
// -----------------------------------------------------------------------------
template <typename Row, typename ColTuple>
class TypedTable {
public:
    constexpr TypedTable(const char* table_name,
                         const ColTuple& cols,
                         const char* pk_index_name = nullptr) noexcept
        : name_(table_name), cols_(cols), pk_index_name_(pk_index_name) {}

    void sync_epoch() noexcept {
        if (cached_epoch_ != g_whisk_schema_epoch) [[unlikely]] {
            table_id_ = -1;
            pk_index_id_ = -1;
            cached_epoch_ = g_whisk_schema_epoch;
        }
    }

    int32_t id() noexcept {
        sync_epoch();
        if (table_id_ < 0) [[unlikely]] {
            table_id_ = whisk_table_id(PtrToI32(name_), static_cast<int32_t>(StrLen(name_)));
        }
        return table_id_;
    }

    int32_t index_id(const char* idx_name) noexcept {
        return whisk_index_id(id(), PtrToI32(idx_name), static_cast<int32_t>(StrLen(idx_name)));
    }

    int32_t pk_index_id() noexcept {
        sync_epoch();
        if (pk_index_id_ >= 0) [[likely]] return pk_index_id_;
        if (pk_index_name_ != nullptr) {
            pk_index_id_ = index_id(pk_index_name_);
            return pk_index_id_;
        }
        const char* pk_col = PkColName();
        if (!pk_col) return -1;
        // Auto-created primary key index name matches Datastore: "pk_" + col_name
        char idx_name_buf[128];
        const size_t clen = StrLen(pk_col);
        if (3 + clen >= sizeof(idx_name_buf)) return -1;
        idx_name_buf[0] = 'p';
        idx_name_buf[1] = 'k';
        idx_name_buf[2] = '_';
        __builtin_memcpy(idx_name_buf + 3, pk_col, clen + 1);
        pk_index_id_ = whisk_index_id(id(), PtrToI32(idx_name_buf), static_cast<int32_t>(3 + clen));
        return pk_index_id_;
    }

    /// Idempotently creates the table (and optional extra indexes) if it does not yet exist.
    template <typename... IdxSpecs>
    int32_t ensure_exists(IdxSpecs... extra_indexes) noexcept {
        uint8_t stack_buf[2048];
        Writer w(stack_buf, sizeof(stack_buf));
        if (!w.WriteString(name_) || !w.Write(static_cast<uint16_t>(ColTuple::count))) {
            return err("schema buffer overflow");
        }
        bool ok_enc = cols_.for_each_while([&](const auto& spec, uint16_t) {
            return w.WriteString(spec.name) && w.Write(spec.type_tag) && w.Write(spec.flags);
        });
        if (!ok_enc) return err("schema buffer overflow");

        if constexpr (sizeof...(IdxSpecs) > 0) {
            if (!w.Write(static_cast<uint16_t>(sizeof...(IdxSpecs)))) {
                return err("schema buffer overflow");
            }
            const IndexSpec idx_arr[sizeof...(IdxSpecs)] = {extra_indexes...};
            for (size_t i = 0; i < sizeof...(IdxSpecs); ++i) {
                const int32_t cid = FindColId(idx_arr[i].col_name);
                if (cid < 0) return err("unknown column name in ensure_exists index spec");
                if (!w.WriteString(idx_arr[i].name) ||
                    !w.Write(static_cast<uint16_t>(cid)) ||
                    !w.Write(static_cast<uint8_t>(idx_arr[i].kind))) {
                    return err("schema buffer overflow");
                }
            }
        } else {
            if (!w.Write(static_cast<uint16_t>(0))) return err("schema buffer overflow");
        }

        const int32_t tid = whisk_create_table(PtrToI32(w.Data()), static_cast<int32_t>(w.Size()));
        if (tid >= 0) {
            table_id_ = tid;
            pk_index_id_ = -1;
            cached_epoch_ = g_whisk_schema_epoch;
        }
        return tid;
    }

    /// Idempotently creates a secondary index on column `col_name`.
    int32_t ensure_index(const char* idx_name, const char* col_name,
                         IndexKind kind = IndexKind::BTree) noexcept {
        const int32_t cid = FindColId(col_name);
        if (cid < 0) return err("unknown column name in ensure_index");
        return ensure_index(idx_name, static_cast<uint16_t>(cid), kind);
    }

    int32_t ensure_index(const char* idx_name, uint16_t col_id,
                         IndexKind kind = IndexKind::BTree) noexcept {
        return whisk_create_index(id(), PtrToI32(idx_name), static_cast<int32_t>(StrLen(idx_name)),
                                  static_cast<int32_t>(col_id), static_cast<int32_t>(kind));
    }

    int64_t count() noexcept {
        return whisk_table_count(id());
    }

    int32_t clear() noexcept {
        return whisk_table_clear(id());
    }

    /// Direct PK lookup (1 host call for u64/u32 PKs; automatic index lookup for Str/i64 PKs).
    template <typename Key>
    Optional<Row> find(const Key& pk_key) noexcept {
        const uint8_t pk_tag = PkColType();
        if constexpr (detail::IsIntegralV<Key>) {
            if (pk_tag == 0 || pk_tag == 4 || pk_tag == 5) {
                return FindByU64Fast(static_cast<uint64_t>(pk_key));
            }
        }
        uint8_t key_buf[512];
        Writer kw(key_buf, sizeof(key_buf));
        if (!EncodePkKey(kw, pk_key)) return Optional<Row>{};
        return FindFirstByIndexRaw(pk_index_id(), kw.Data(), static_cast<int32_t>(kw.Size()));
    }

    /// Point lookup returning the first matching row on a secondary/unique index.
    template <typename Key>
    Optional<Row> find_by(const char* idx_name, const Key& key) noexcept {
        const int32_t iid = index_id(idx_name);
        if (iid < 0) return Optional<Row>{};
        uint8_t key_buf[512];
        Writer kw(key_buf, sizeof(key_buf));
        if (!kw.Write(key)) return Optional<Row>{};
        return FindFirstByIndexRaw(iid, kw.Data(), static_cast<int32_t>(kw.Size()));
    }

    /// Inserts `row`; writes host-assigned `auto_inc` ID back into `row` when present!
    int32_t insert(Row& row) noexcept {
        if (IsIdentityPacked()) {
            return whisk_row_insert(id(), PtrToI32(&row), static_cast<int32_t>(sizeof(Row)));
        }
        const size_t sz = EncodedRowSize(row);
        uint8_t stack_buf[1024];
        uint8_t* dst = stack_buf;
        if (sz > sizeof(stack_buf)) {
            const int32_t hp = whisk_alloc(static_cast<int32_t>(sz));
            if (hp == 0) return err("row exceeds guest heap capacity");
            dst = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(hp));
        }
        Writer w(dst, sz);
        size_t auto_inc_off = 0;
        bool has_auto = false;
        if (!EncodeRow(row, w, &auto_inc_off, &has_auto)) {
            return err("failed to encode row");
        }
        const int32_t rc = whisk_row_insert(id(), PtrToI32(dst), static_cast<int32_t>(w.Size()));
        if (rc == 0 && has_auto) {
            cols_.for_each([&](const auto& spec, uint16_t) {
                using F = typename detail::RemoveCvRefT<decltype(spec)>::field_type;
                if constexpr (!IsVarLenV<F>) {
                    if ((spec.flags & kColFlagAutoInc) != 0) {
                        __builtin_memcpy(&(row.*(spec.member)), dst + auto_inc_off, sizeof(F));
                    }
                }
            });
        }
        return rc;
    }

    int32_t insert(const Row& row) noexcept {
        Row copy = row;
        return insert(copy);
    }

    int32_t insert_batch(const Row* rows, size_t count) noexcept {
        if (count == 0) return 0;
        if (IsIdentityPacked()) {
            return whisk_rows_insert_batch(id(), PtrToI32(rows), static_cast<int32_t>(count * sizeof(Row)));
        }
        return BatchWriteImpl(rows, count, false);
    }

    int32_t update(const Row& row) noexcept {
        return update_by_id(pk_index_id(), row);
    }

    /// Updates existing row by primary key, or inserts if not present (returns 1 if updated, 0 if inserted, < 0 on error).
    int32_t upsert(Row& row) noexcept {
        const int32_t upd = update(row);
        if (upd != 0) return upd;
        return insert(row);
    }

    int32_t upsert(const Row& row) noexcept {
        Row copy = row;
        return upsert(copy);
    }

    int32_t update_by(const char* idx_name, const Row& row) noexcept {
        return update_by_id(index_id(idx_name), row);
    }

    int32_t update_by_id(int32_t idx_id, const Row& row) noexcept {
        if (idx_id < 0) return idx_id;
        if (IsIdentityPacked()) {
            return whisk_row_update_by_index(id(), idx_id, PtrToI32(&row), static_cast<int32_t>(sizeof(Row)));
        }
        const size_t sz = EncodedRowSize(row);
        uint8_t stack_buf[1024];
        uint8_t* dst = stack_buf;
        if (sz > sizeof(stack_buf)) {
            const int32_t hp = whisk_alloc(static_cast<int32_t>(sz));
            if (hp == 0) return err("row exceeds guest heap capacity");
            dst = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(hp));
        }
        Writer w(dst, sz);
        if (!EncodeRow(row, w)) return err("failed to encode row");
        return whisk_row_update_by_index(id(), idx_id, PtrToI32(dst), static_cast<int32_t>(w.Size()));
    }

    int32_t update_batch(const Row* rows, size_t count) noexcept {
        if (count == 0) return 0;
        const int32_t pk_idx = pk_index_id();
        if (pk_idx < 0) return pk_idx;
        if (IsIdentityPacked()) {
            return whisk_rows_update_batch(id(), pk_idx, PtrToI32(rows), static_cast<int32_t>(count * sizeof(Row)));
        }
        return BatchWriteImpl(rows, count, true, pk_idx);
    }

    template <typename Key>
    int32_t erase(const Key& pk_key) noexcept {
        const int32_t pk_idx = pk_index_id();
        if (pk_idx < 0) return pk_idx;
        uint8_t key_buf[512];
        Writer kw(key_buf, sizeof(key_buf));
        if (!EncodePkKey(kw, pk_key)) return err("failed to encode pk key");
        return whisk_row_delete_by_index(id(), pk_idx, PtrToI32(kw.Data()), static_cast<int32_t>(kw.Size()));
    }

    template <typename Key>
    int32_t erase_by(const char* idx_name, const Key& key) noexcept {
        const int32_t iid = index_id(idx_name);
        if (iid < 0) return iid;
        uint8_t key_buf[512];
        Writer kw(key_buf, sizeof(key_buf));
        if (!kw.Write(key)) return err("failed to encode index key");
        return whisk_row_delete_by_index(id(), iid, PtrToI32(kw.Data()), static_cast<int32_t>(kw.Size()));
    }

    template <typename Key>
    int32_t erase_range(const char* idx_name, const Key& lo, const Key& hi,
                        bool lo_inc = true, bool hi_inc = true) noexcept {
        const int32_t iid = index_id(idx_name);
        if (iid < 0) return iid;
        uint8_t lo_buf[512];
        uint8_t hi_buf[512];
        Writer lw(lo_buf, sizeof(lo_buf));
        Writer hw(hi_buf, sizeof(hi_buf));
        if (!lw.Write(lo) || !hw.Write(hi)) return err("failed to encode range bounds");
        int32_t flags = whisk_abi::kRangeHasLo | whisk_abi::kRangeHasHi;
        if (lo_inc) flags |= whisk_abi::kRangeLoInc;
        if (hi_inc) flags |= whisk_abi::kRangeHiInc;
        return whisk_row_delete_range(id(), iid,
                                      PtrToI32(lw.Data()), static_cast<int32_t>(lw.Size()),
                                      PtrToI32(hw.Data()), static_cast<int32_t>(hw.Size()),
                                      flags);
    }

    /// Streams every row in the table (supports packed, padded, and varlen structs; void or bool callback).
    template <typename Fn>
    int32_t for_each(Fn&& fn) noexcept {
        const int32_t iter = whisk_table_scan(id());
        if (iter < 0) return iter;
        return ConsumeIterator(iter, fn);
    }

    /// Streams rows matching `key` on `idx_name`.
    template <typename Key, typename Fn>
    int32_t scan_index(const char* idx_name, const Key& key, Fn&& fn) noexcept {
        const int32_t iid = index_id(idx_name);
        if (iid < 0) return iid;
        uint8_t key_buf[512];
        Writer kw(key_buf, sizeof(key_buf));
        if (!kw.Write(key)) return err("failed to encode index key");
        const int32_t iter = whisk_index_scan_point(id(), iid, PtrToI32(kw.Data()), static_cast<int32_t>(kw.Size()));
        if (iter < 0) return iter;
        return ConsumeIterator(iter, fn);
    }

    /// Streams rows in `[lo, hi]` (inclusive by default) on ordered index `idx_name`.
    template <typename Key, typename Fn>
    int32_t scan_range(const char* idx_name, const Key& lo, const Key& hi, Fn&& fn,
                       bool lo_inc = true, bool hi_inc = true) noexcept {
        const int32_t iid = index_id(idx_name);
        if (iid < 0) return iid;
        uint8_t lo_buf[512];
        uint8_t hi_buf[512];
        Writer lw(lo_buf, sizeof(lo_buf));
        Writer hw(hi_buf, sizeof(hi_buf));
        if (!lw.Write(lo) || !hw.Write(hi)) return err("failed to encode range bounds");
        int32_t flags = whisk_abi::kRangeHasLo | whisk_abi::kRangeHasHi;
        if (lo_inc) flags |= whisk_abi::kRangeLoInc;
        if (hi_inc) flags |= whisk_abi::kRangeHiInc;
        const int32_t iter = whisk_index_scan_range(id(), iid,
                                                    PtrToI32(lw.Data()), static_cast<int32_t>(lw.Size()),
                                                    PtrToI32(hw.Data()), static_cast<int32_t>(hw.Size()),
                                                    flags);
        if (iter < 0) return iter;
        return ConsumeIterator(iter, fn);
    }

    /// Loads up to `N` rows into a lightweight `whisk::Batch<Row, N>` (1 table_scan_into + 1 commit!).
    template <size_t N>
    Batch<Row, N> load_all() noexcept {
        static_assert(N > 0, "load_all<N>() requires N > 0");
        Batch<Row, N> batch(this, &CommitThunk);

        if constexpr (!ColTuple::has_varlen) {
            constexpr size_t kWbinSz = ColTuple::fixed_wbin_size;
            if (IsIdentityPacked()) {
                const int32_t direct = whisk_table_scan_into(
                    id(), PtrToI32(batch.data()), static_cast<int32_t>(N * sizeof(Row)));
                if (direct >= 0) {
                    batch.set_count(static_cast<size_t>(direct) / sizeof(Row));
                    return batch;
                }
                const int32_t iter = whisk_table_scan(id());
                if (iter < 0) { batch.set_error(iter); return batch; }
                size_t loaded = 0;
                bool hit_eof = false;
                while (loaded < N) {
                    const int32_t cap = static_cast<int32_t>((N - loaded) * sizeof(Row));
                    const int32_t res = whisk_iter_advance(iter, PtrToI32(batch.data() + loaded), cap);
                    if (res < 0) { batch.set_error(res); return batch; }
                    hit_eof = (res & whisk_abi::kIterEofBit) != 0;
                    const int32_t nbytes = res & whisk_abi::kIterLenMask;
                    loaded += static_cast<size_t>(nbytes) / sizeof(Row);
                    if (hit_eof) break;
                }
                if (!hit_eof) whisk_iter_close(iter);
                batch.set_count(loaded);
                return batch;
            }

            // Fixed-size but padded struct (e.g. alignof=8 tail padding):
            // 1 single table_scan_into into g_whisk_scan_buf + fast register unpack!
            if (N * kWbinSz <= sizeof(g_whisk_scan_buf) && !g_whisk_scan_buf_in_use) {
                const int32_t direct = whisk_table_scan_into(
                    id(), PtrToI32(g_whisk_scan_buf), static_cast<int32_t>(N * kWbinSz));
                if (direct >= 0) {
                    Reader rd(g_whisk_scan_buf, static_cast<size_t>(direct));
                    size_t loaded = 0;
                    while (!rd.Eof() && loaded < N) {
                        if (!DecodeRow(rd, batch[loaded])) break;
                        ++loaded;
                    }
                    batch.set_count(loaded);
                    return batch;
                }
            }

            const int32_t iter = whisk_table_scan(id());
            if (iter < 0) { batch.set_error(iter); return batch; }
            detail::ScanBufGuard guard;
            uint8_t nested_buf[4096];
            uint8_t* buf = guard.owns_global ? g_whisk_scan_buf : nested_buf;
            const size_t buf_sz = guard.owns_global ? sizeof(g_whisk_scan_buf) : sizeof(nested_buf);
            size_t loaded = 0;
            while (loaded < N) {
                const size_t want_bytes = (N - loaded) * kWbinSz;
                const int32_t cap = static_cast<int32_t>(want_bytes < buf_sz ? want_bytes : buf_sz);
                const int32_t res = whisk_iter_advance(iter, PtrToI32(buf), cap);
                if (res < 0) { batch.set_error(res); return batch; }
                const bool eof = (res & whisk_abi::kIterEofBit) != 0;
                const int32_t nbytes = res & whisk_abi::kIterLenMask;
                Reader rd(buf, static_cast<size_t>(nbytes));
                while (!rd.Eof() && loaded < N) {
                    if (!DecodeRow(rd, batch[loaded])) break;
                    ++loaded;
                }
                if (eof) {
                    batch.set_count(loaded);
                    return batch;
                }
            }
            whisk_iter_close(iter);
            batch.set_count(loaded);
            return batch;
        } else {
            // Varlen table: stream into call-scoped g_whisk_heap so Str/Bytes views stay alive!
            const int32_t iter = whisk_table_scan(id());
            if (iter < 0) { batch.set_error(iter); return batch; }
            size_t loaded = 0;
            while (loaded < N) {
                const uint32_t aligned = (g_whisk_heap_offset + 7U) & ~7U;
                if (aligned >= sizeof(g_whisk_heap)) {
                    whisk_iter_close(iter);
                    batch.set_error(err("load_all exceeded 64 KiB guest heap"));
                    return batch;
                }
                const int32_t avail = static_cast<int32_t>(sizeof(g_whisk_heap) - aligned);
                uint8_t* dst = &g_whisk_heap[aligned];
                const int32_t res = whisk_iter_advance(iter, PtrToI32(dst), avail);
                if (res < 0) { batch.set_error(res); return batch; }
                const bool eof = (res & whisk_abi::kIterEofBit) != 0;
                const int32_t nbytes = res & whisk_abi::kIterLenMask;
                g_whisk_heap_offset = aligned + static_cast<uint32_t>(nbytes);
                Reader rd(dst, static_cast<size_t>(nbytes));
                while (!rd.Eof() && loaded < N) {
                    if (!DecodeRow(rd, batch[loaded])) break;
                    ++loaded;
                }
                if (eof) {
                    batch.set_count(loaded);
                    return batch;
                }
            }
            whisk_iter_close(iter);
            batch.set_count(loaded);
            return batch;
        }
    }

private:
    static int32_t CommitThunk(void* self, const Row* rows, size_t n) noexcept {
        return static_cast<TypedTable*>(self)->update_batch(rows, n);
    }

    bool IsIdentityPacked() const noexcept {
        if constexpr (ColTuple::has_varlen) {
            return false;
        } else {
            if (sizeof(Row) != ColTuple::fixed_wbin_size) return false;
            Row dummy{};
            const uintptr_t base_addr = reinterpret_cast<uintptr_t>(&dummy);
            size_t expected_off = 0;
            bool ok = true;
            cols_.for_each([&](const auto& spec, uint16_t) {
                using F = typename detail::RemoveCvRefT<decltype(spec)>::field_type;
                const uintptr_t field_addr = reinterpret_cast<uintptr_t>(&(dummy.*(spec.member)));
                if (field_addr - base_addr != expected_off) {
                    ok = false;
                }
                expected_off += sizeof(F);
            });
            return ok && expected_off == sizeof(Row);
        }
    }

    int32_t FindColId(const char* col_name) const noexcept {
        int32_t found = -1;
        cols_.for_each([&](const auto& spec, uint16_t idx) {
            if (found < 0 && StrEqual(spec.name, col_name)) {
                found = static_cast<int32_t>(idx);
            }
        });
        return found;
    }

    const char* PkColName() const noexcept {
        const char* found = nullptr;
        cols_.for_each([&](const auto& spec, uint16_t) {
            if (!found && (spec.flags & kColFlagPk) != 0) {
                found = spec.name;
            }
        });
        return found;
    }

    uint8_t PkColType() const noexcept {
        uint8_t found = 0;
        cols_.for_each([&](const auto& spec, uint16_t) {
            if (found == 0 && (spec.flags & kColFlagPk) != 0) {
                found = spec.type_tag;
            }
        });
        return found;
    }

    template <typename F, typename K>
    static bool WriteTypedKey(Writer& w, const K& key) noexcept {
        if constexpr (detail::IsNumericV<F> && detail::IsNumericV<K>) {
            return w.Write(static_cast<F>(key));
        } else if constexpr (detail::IsSameV<F, Str> &&
                             (detail::IsStringLikeV<K> || detail::IsSameV<detail::RemoveCvRefT<K>, Str>)) {
            return w.Write(Str(key));
        } else if constexpr (detail::IsSameV<F, detail::RemoveCvRefT<K>>) {
            return w.Write(key);
        } else {
            return false;
        }
    }

    template <typename Key>
    bool EncodePkKey(Writer& w, const Key& pk_key) const noexcept {
        bool encoded = false;
        bool ok = false;
        cols_.for_each([&](const auto& spec, uint16_t) {
            if (encoded || (spec.flags & kColFlagPk) == 0) return;
            encoded = true;
            using F = typename detail::RemoveCvRefT<decltype(spec)>::field_type;
            ok = WriteTypedKey<F>(w, pk_key);
        });
        if (!encoded) return w.Write(pk_key);
        return ok;
    }

    size_t EncodedRowSize(const Row& row) const noexcept {
        if constexpr (!ColTuple::has_varlen) {
            return ColTuple::fixed_wbin_size;
        } else {
            size_t total = 0;
            cols_.for_each([&](const auto& spec, uint16_t) {
                using F = typename detail::RemoveCvRefT<decltype(spec)>::field_type;
                if constexpr (detail::IsSameV<F, Str> || detail::IsSameV<F, Bytes>) {
                    total += 4 + (row.*(spec.member)).len;
                } else {
                    total += sizeof(F);
                }
            });
            return total;
        }
    }

    bool EncodeRow(const Row& row, Writer& w,
                   size_t* out_auto_inc_off = nullptr,
                   bool* out_has_auto_inc = nullptr) const noexcept {
        return cols_.for_each_while([&](const auto& spec, uint16_t) {
            if (out_auto_inc_off && out_has_auto_inc && (spec.flags & kColFlagAutoInc) != 0) {
                *out_auto_inc_off = w.Size();
                *out_has_auto_inc = true;
            }
            return w.Write(row.*(spec.member));
        });
    }

    bool DecodeRow(Reader& rd, Row& row) const noexcept {
        return cols_.for_each_while([&](const auto& spec, uint16_t) {
            return rd.Read(row.*(spec.member));
        });
    }

    Optional<Row> FindByU64Fast(uint64_t pk_val) noexcept {
        if constexpr (!ColTuple::has_varlen) {
            if (IsIdentityPacked()) {
                Row row{};
                if (whisk_row_get_pk(id(), static_cast<int64_t>(pk_val),
                                     PtrToI32(&row), static_cast<int32_t>(sizeof(Row))) !=
                    static_cast<int32_t>(sizeof(Row))) {
                    return Optional<Row>{};
                }
                return Optional<Row>(row);
            }
            uint8_t buf[ColTuple::fixed_wbin_size > 0 ? ColTuple::fixed_wbin_size : 1];
            const int32_t n = whisk_row_get_pk(id(), static_cast<int64_t>(pk_val),
                                               PtrToI32(buf), static_cast<int32_t>(ColTuple::fixed_wbin_size));
            if (n != static_cast<int32_t>(ColTuple::fixed_wbin_size)) return Optional<Row>{};
            Row row{};
            Reader rd(buf, static_cast<size_t>(n));
            if (!DecodeRow(rd, row)) return Optional<Row>{};
            return Optional<Row>(row);
        } else {
            const uint32_t aligned = (g_whisk_heap_offset + 7U) & ~7U;
            if (aligned >= sizeof(g_whisk_heap)) return Optional<Row>{};
            const int32_t avail = static_cast<int32_t>(sizeof(g_whisk_heap) - aligned);
            uint8_t* dst = &g_whisk_heap[aligned];
            const int32_t n = whisk_row_get_pk(id(), static_cast<int64_t>(pk_val), PtrToI32(dst), avail);
            if (n <= 0) return Optional<Row>{};
            g_whisk_heap_offset = aligned + static_cast<uint32_t>(n);
            Row row{};
            Reader rd(dst, static_cast<size_t>(n));
            if (!DecodeRow(rd, row)) return Optional<Row>{};
            return Optional<Row>(row);
        }
    }

    Optional<Row> FindFirstByIndexRaw(int32_t iid, const uint8_t* key_ptr, int32_t key_len) noexcept {
        if (iid < 0) return Optional<Row>{};
        const int32_t iter = whisk_index_scan_point(id(), iid, PtrToI32(key_ptr), key_len);
        if (iter < 0) return Optional<Row>{};

        if constexpr (!ColTuple::has_varlen) {
            uint8_t buf[ColTuple::fixed_wbin_size > 0 ? ColTuple::fixed_wbin_size : 1];
            const int32_t res = whisk_iter_advance(iter, PtrToI32(buf), static_cast<int32_t>(sizeof(buf)));
            if (res < 0) { whisk_iter_close(iter); return Optional<Row>{}; }
            const bool eof = (res & whisk_abi::kIterEofBit) != 0;
            const int32_t n = res & whisk_abi::kIterLenMask;
            if (!eof) whisk_iter_close(iter);
            if (n < static_cast<int32_t>(ColTuple::fixed_wbin_size)) return Optional<Row>{};
            Row row{};
            Reader rd(buf, static_cast<size_t>(n));
            if (!DecodeRow(rd, row)) return Optional<Row>{};
            return Optional<Row>(row);
        } else {
            const uint32_t aligned = (g_whisk_heap_offset + 7U) & ~7U;
            if (aligned >= sizeof(g_whisk_heap)) { whisk_iter_close(iter); return Optional<Row>{}; }
            const int32_t avail = static_cast<int32_t>(sizeof(g_whisk_heap) - aligned);
            uint8_t* dst = &g_whisk_heap[aligned];
            const int32_t res = whisk_iter_advance(iter, PtrToI32(dst), avail);
            if (res < 0) { whisk_iter_close(iter); return Optional<Row>{}; }
            const bool eof = (res & whisk_abi::kIterEofBit) != 0;
            const int32_t n = res & whisk_abi::kIterLenMask;
            if (!eof) whisk_iter_close(iter);
            if (n <= 0) return Optional<Row>{};
            Row row{};
            Reader rd(dst, static_cast<size_t>(n));
            if (!DecodeRow(rd, row)) return Optional<Row>{};
            g_whisk_heap_offset = aligned + static_cast<uint32_t>(rd.Offset());
            return Optional<Row>(row);
        }
    }

    int32_t BatchWriteImpl(const Row* rows, size_t count, bool is_update, int32_t idx_id = -1) noexcept {
        detail::ScanBufGuard guard;
        uint8_t stack_buf[4096];
        uint8_t* buf = guard.owns_global ? g_whisk_scan_buf : stack_buf;
        const size_t cap = guard.owns_global ? sizeof(g_whisk_scan_buf) : sizeof(stack_buf);

        Writer w(buf, cap);
        int32_t total = 0;

        auto flush = [&]() -> int32_t {
            if (w.Size() == 0) return 0;
            const int32_t rc = is_update
                ? whisk_rows_update_batch(id(), idx_id, PtrToI32(w.Data()), static_cast<int32_t>(w.Size()))
                : whisk_rows_insert_batch(id(), PtrToI32(w.Data()), static_cast<int32_t>(w.Size()));
            w.Reset();
            return rc;
        };

        for (size_t i = 0; i < count; ++i) {
            const size_t rsz = EncodedRowSize(rows[i]);
            if (rsz > cap) {
                if (const int32_t fr = flush(); fr < 0) return fr;
                else total += fr;
                const int32_t single = is_update ? update_by_id(idx_id, rows[i]) : insert(rows[i]);
                if (single < 0) return single;
                total += is_update ? single : 1;
                continue;
            }
            if (w.Size() + rsz > cap) {
                const int32_t fr = flush();
                if (fr < 0) return fr;
                total += fr;
            }
            if (!EncodeRow(rows[i], w)) return err("failed to encode batch row");
        }
        const int32_t fr = flush();
        if (fr < 0) return fr;
        return total + fr;
    }

    template <typename Fn>
    int32_t ConsumeIterator(int32_t iter, Fn&& fn) noexcept {
        detail::ScanBufGuard guard;
        uint8_t nested_buf[4096];
        uint8_t* buf = guard.owns_global ? g_whisk_scan_buf : nested_buf;
        const size_t buf_sz = guard.owns_global ? sizeof(g_whisk_scan_buf) : sizeof(nested_buf);

        int32_t chunk_cap = static_cast<int32_t>(buf_sz);
        if constexpr (!ColTuple::has_varlen) {
            constexpr int32_t kWbinSz = static_cast<int32_t>(ColTuple::fixed_wbin_size);
            if constexpr (kWbinSz > 0) {
                chunk_cap = (static_cast<int32_t>(buf_sz) / kWbinSz) * kWbinSz;
            }
        }

        while (true) {
            const int32_t res = whisk_iter_advance(iter, PtrToI32(buf), chunk_cap);
            if (res < 0) return res;
            const bool eof = (res & whisk_abi::kIterEofBit) != 0;
            const int32_t nbytes = res & whisk_abi::kIterLenMask;

            if constexpr (!ColTuple::has_varlen) {
                if (IsIdentityPacked()) {
                    constexpr int32_t kRowSz = static_cast<int32_t>(sizeof(Row));
                    const int32_t nrows = nbytes / kRowSz;
                    const auto* rows = reinterpret_cast<const Row*>(buf);
                    for (int32_t i = 0; i < nrows; ++i) {
                        if constexpr (detail::IsSameV<decltype(fn(rows[i])), bool>) {
                            if (!fn(rows[i])) {
                                if (!eof) whisk_iter_close(iter);
                                return 0;
                            }
                        } else {
                            fn(rows[i]);
                        }
                    }
                    if (eof) break;
                    continue;
                }
            }

            Reader rd(buf, static_cast<size_t>(nbytes));
            while (!rd.Eof()) {
                Row row{};
                if (!DecodeRow(rd, row)) break;
                if constexpr (detail::IsSameV<decltype(fn(row)), bool>) {
                    if (!fn(row)) {
                        if (!eof) whisk_iter_close(iter);
                        return 0;
                    }
                } else {
                    fn(row);
                }
            }
            if (eof) break;
        }
        return 0;
    }

    const char* name_;
    ColTuple cols_;
    const char* pk_index_name_;
    int32_t table_id_{-1};
    int32_t pk_index_id_{-1};
    uint32_t cached_epoch_{0xFFFFFFFFU};
};

// CTAD deduction guide: `static whisk::TypedTable drones("drones", kDroneCols);`
template <typename First, typename... Rest>
TypedTable(const char*, ColList<First, Rest...>, const char* = nullptr)
    -> TypedTable<typename First::row_type, ColList<First, Rest...>>;

/// Convenience alias for `TypedTable<Row, ColList<ColSpecs...>>`.
template <typename Row, typename... ColSpecs>
using SchemaTable = TypedTable<Row, ColList<ColSpecs...>>;

// -----------------------------------------------------------------------------
// Typed Function Metadata Export (`whisk_func_meta` for CLI JSON -> WBIN)
// -----------------------------------------------------------------------------
struct ArgDesc {
    const char* name{nullptr};
    ColumnType type{ColumnType::U64};
};

template <typename T>
constexpr ArgDesc arg(const char* name) noexcept {
    static_assert(TypeTag<T> != 0, "Unsupported WhiskDB argument type");
    return ArgDesc{name, static_cast<ColumnType>(TypeTag<T>)};
}

template <size_t N>
struct ArgArray {
    ArgDesc items[N];
    static constexpr uint8_t count = static_cast<uint8_t>(N);
};

template <typename... Ts>
constexpr ArgArray<sizeof...(Ts)> args(Ts... a) noexcept {
    return ArgArray<sizeof...(Ts)>{{a...}};
}

template <size_t N = 0>
struct FnMetaSpec {
    const char* name{nullptr};
    uint8_t ret_type{0}; // 0 = void / raw bytes, 1..9 = ColumnType
    ArgDesc items[N > 0 ? N : 1]{};
    static constexpr uint8_t nargs = static_cast<uint8_t>(N);

    bool WriteTo(Writer& w) const noexcept {
        if (!w.WriteString(name)) return false;
        if (!w.Write(nargs)) return false;
        for (uint8_t i = 0; i < nargs; ++i) {
            if (!w.WriteString(items[i].name)) return false;
            if (!w.Write(static_cast<uint8_t>(items[i].type))) return false;
        }
        return w.Write(ret_type);
    }
};

template <typename Ret = void>
constexpr FnMetaSpec<0> fn_meta(const char* name) noexcept {
    constexpr uint8_t rt = detail::IsSameV<Ret, void> ? 0 : TypeTag<Ret>;
    return FnMetaSpec<0>{name, rt, {}};
}

template <typename Ret = void, size_t N>
constexpr FnMetaSpec<N> fn_meta(const char* name, const ArgArray<N>& a) noexcept {
    constexpr uint8_t rt = detail::IsSameV<Ret, void> ? 0 : TypeTag<Ret>;
    FnMetaSpec<N> spec{name, rt, {}};
    for (size_t i = 0; i < N; ++i) spec.items[i] = a.items[i];
    return spec;
}

template <typename... Specs>
inline int32_t EncodeFuncMeta(uint8_t* buf, size_t cap, const Specs&... specs) noexcept {
    Writer w(buf, cap);
    const uint32_t count = static_cast<uint32_t>(sizeof...(Specs));
    if (!w.Write(count)) return 0;
    const bool ok_all = (specs.WriteTo(w) && ...);
    return ok_all ? PtrToI32(buf) : 0;
}

// -----------------------------------------------------------------------------
// Unit Test Invocation Helpers (`whisk::test::call`, `result`, `result_str`)
// -----------------------------------------------------------------------------
namespace test {

template <typename Fn, typename... Args>
inline int32_t call(Fn fn, const Args&... args) noexcept {
    alignas(8) static uint8_t buf[16 * 1024];
    Writer w(buf, sizeof(buf));
    if constexpr (sizeof...(Args) > 0) {
        if (!(w.Write(args) && ...)) {
            return err("whisk::test::call argument buffer overflow");
        }
    }
    g_whisk_result_len = 0;
    return fn(PtrToI32(w.Data()), static_cast<int32_t>(w.Size()));
}

template <typename T>
inline T result() noexcept {
    static_assert(__is_trivially_copyable(T),
                  "whisk::test::result<T>() requires a trivially copyable type (use result_str() for Str)");
    T out{};
    if (g_whisk_result_len >= sizeof(T)) {
        __builtin_memcpy(&out, g_whisk_result_buf, sizeof(T));
    }
    return out;
}

inline Str result_str() noexcept {
    return Str(reinterpret_cast<const char*>(g_whisk_result_buf), g_whisk_result_len);
}

} // namespace test

} // namespace whisk

// -----------------------------------------------------------------------------
// Optional Ergonomic Declarative Table & Metadata Macros
// -----------------------------------------------------------------------------
#define WHISK_PK(Row, field)      ::whisk::pk(#field, &Row::field)
#define WHISK_PK_AUTO(Row, field) ::whisk::pk_auto(#field, &Row::field)
#define WHISK_COL(Row, field)     ::whisk::col(#field, &Row::field)
#define WHISK_INDEX(name, col_name, kind) ::whisk::index(name, col_name, kind)

#define WHISK_TABLE(var, table_name, Row, ...) \
    inline constexpr auto _whisk_cols_##var = ::whisk::columns(__VA_ARGS__); \
    static ::whisk::TypedTable<Row, decltype(_whisk_cols_##var)> var(table_name, _whisk_cols_##var)

#define WHISK_EXPORT_META(...) \
    extern "C" __attribute__((used, visibility("default"))) int32_t whisk_func_meta() { \
        alignas(4) static uint8_t g_whisk_meta_buf[8192]; \
        return ::whisk::EncodeFuncMeta(g_whisk_meta_buf, sizeof(g_whisk_meta_buf), __VA_ARGS__); \
    }

#endif // WHISK_GUEST_HPP
