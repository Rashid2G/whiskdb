#ifndef WHISKDB_STORE_TYPES_HPP
#define WHISKDB_STORE_TYPES_HPP

#include "common/types.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace database {

using TableId = uint32_t;
using IndexId = uint32_t;
using ColId = uint16_t;
using PageIndex = uint32_t;
using PageOffset = uint16_t;

inline constexpr TableId kInvalidTableId = std::numeric_limits<TableId>::max();
inline constexpr IndexId kInvalidIndexId = std::numeric_limits<IndexId>::max();
inline constexpr ColId kInvalidColId = std::numeric_limits<ColId>::max();

/// Reserved TableId / IndexId range for engine-managed system tables (e.g. `_whisk_modules`).
inline constexpr TableId kSystemTableIdBase = 0xFFFF0000u;
inline constexpr TableId kSystemModulesTableId = kSystemTableIdBase + 0u;
inline constexpr IndexId kSystemModulesPkIndexId = 0xFFFF0001u;
inline constexpr std::string_view kSystemModulesTableName = "_whisk_modules";

constexpr bool IsSystemTableId(TableId id) noexcept {
    return id >= kSystemTableIdBase && id != kInvalidTableId;
}

constexpr bool IsReservedSystemTableName(std::string_view name) noexcept {
    if (name.size() != kSystemModulesTableName.size()) return false;
    for (size_t i = 0; i < name.size(); ++i) {
        char a = name[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + ('a' - 'A'));
        if (a != kSystemModulesTableName[i]) return false;
    }
    return true;
}

/// SquashedOffset differentiates committed state vs active transaction overlay.
enum class SquashedOffset : uint8_t {
    TxState = 0,
    CommittedState = 1,
};

/**
 * @brief Bit-packed 64-bit physical row handle (modeled after SpacetimeDB RowPointer).
 *
 * Bit layout:
 *  - bit  0     : tag bit (0 = direct row pointer, 1 = reserved/collider)
 *  - bits 1..39 : PageIndex (39 bits)
 *  - bits 40..55: PageOffset (16 bits)
 *  - bits 56..63: SquashedOffset (8 bits)
 */
struct RowPointer {
    uint64_t raw{kNullRaw};

    static constexpr uint64_t kNullRaw = std::numeric_limits<uint64_t>::max();
    static constexpr uint64_t kPageIndexMask = (uint64_t{1} << 39) - 1;

    constexpr RowPointer() noexcept = default;
    constexpr explicit RowPointer(uint64_t r) noexcept : raw(r) {}

    static constexpr RowPointer Null() noexcept { return RowPointer{kNullRaw}; }

    static constexpr RowPointer Make(SquashedOffset state, PageIndex page_idx, PageOffset page_off) noexcept {
        return RowPointer{
            (static_cast<uint64_t>(state) << 56) |
            (static_cast<uint64_t>(page_off) << 40) |
            ((static_cast<uint64_t>(page_idx) & kPageIndexMask) << 1)
        };
    }

    constexpr bool IsNull() const noexcept { return raw == kNullRaw; }
    constexpr explicit operator bool() const noexcept { return raw != kNullRaw; }

    constexpr bool TagBit() const noexcept { return (raw & 1ULL) != 0; }
    constexpr PageIndex GetPageIndex() const noexcept {
        return static_cast<PageIndex>((raw >> 1) & kPageIndexMask);
    }
    constexpr PageOffset GetPageOffset() const noexcept {
        return static_cast<PageOffset>((raw >> 40) & 0xFFFFULL);
    }
    constexpr SquashedOffset GetState() const noexcept {
        return static_cast<SquashedOffset>(raw >> 56);
    }
    constexpr bool IsCommitted() const noexcept {
        return GetState() == SquashedOffset::CommittedState;
    }
    constexpr bool IsTxState() const noexcept {
        return GetState() == SquashedOffset::TxState;
    }

    constexpr RowPointer WithState(SquashedOffset state) const noexcept {
        return RowPointer{(raw & ~(0xFFULL << 56)) | (static_cast<uint64_t>(state) << 56)};
    }

    constexpr bool operator==(const RowPointer& o) const noexcept = default;
    constexpr auto operator<=>(const RowPointer& o) const noexcept = default;
};

/// Typed column kinds in WhiskDB v2.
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

constexpr bool IsVarLenType(ColumnType t) noexcept {
    return t == ColumnType::String || t == ColumnType::Bytes;
}

constexpr uint16_t FixedTypeSize(ColumnType t) noexcept {
    switch (t) {
        case ColumnType::Bool:   return 1;
        case ColumnType::I32:    return 4;
        case ColumnType::U32:    return 4;
        case ColumnType::F32:    return 4;
        case ColumnType::I64:    return 8;
        case ColumnType::U64:    return 8;
        case ColumnType::F64:    return 8;
        case ColumnType::String: return 4; // VarLenRef in-page
        case ColumnType::Bytes:  return 4; // VarLenRef in-page
    }
    return 0;
}

constexpr uint16_t FixedTypeAlign(ColumnType t) noexcept {
    switch (t) {
        case ColumnType::Bool:   return 1;
        case ColumnType::I32:    return 4;
        case ColumnType::U32:    return 4;
        case ColumnType::F32:    return 4;
        case ColumnType::I64:    return 8;
        case ColumnType::U64:    return 8;
        case ColumnType::F64:    return 8;
        case ColumnType::String: return 2; // VarLenRef { u16 len, u16 first_granule }
        case ColumnType::Bytes:  return 2;
    }
    return 1;
}

constexpr std::string_view ColumnTypeName(ColumnType t) noexcept {
    switch (t) {
        case ColumnType::Bool:   return "bool";
        case ColumnType::I32:    return "i32";
        case ColumnType::I64:    return "i64";
        case ColumnType::U32:    return "u32";
        case ColumnType::U64:    return "u64";
        case ColumnType::F32:    return "f32";
        case ColumnType::F64:    return "f64";
        case ColumnType::String: return "string";
        case ColumnType::Bytes:  return "bytes";
    }
    return "unknown";
}

/// Index implementation strategy.
enum class IndexKind : uint8_t {
    UniqueDirect = 0, // 2-level 4 KiB array for dense integer PKs (despecializes to UniqueHash)
    UniqueHash   = 1,
    Hash         = 2,
    UniqueBTree  = 3,
    BTree        = 4,
};

constexpr bool IsUniqueIndexKind(IndexKind k) noexcept {
    return k == IndexKind::UniqueDirect || k == IndexKind::UniqueHash || k == IndexKind::UniqueBTree;
}

constexpr bool SupportsRangeScan(IndexKind k) noexcept {
    return k == IndexKind::UniqueBTree || k == IndexKind::BTree || k == IndexKind::UniqueDirect;
}

struct ColumnDef {
    std::string name;
    ColumnType type{ColumnType::I64};
    bool nullable{false};
    bool primary_key{false};
    bool auto_inc{false};
};

struct IndexDef {
    IndexId id{kInvalidIndexId};
    std::string name;
    ColId col_id{0};
    IndexKind kind{IndexKind::BTree};
};

/// Zero-allocation typed key view for index lookups (never heap-allocates).
struct KeyView {
    ColumnType type{ColumnType::U64};
    bool is_null{false};
    union {
        bool b;
        int32_t i32;
        int64_t i64;
        uint32_t u32;
        uint64_t u64;
        float f32;
        double f64;
    } scalar{.u64 = 0};
    std::string_view bytes{};

    static KeyView Null(ColumnType t) noexcept { KeyView k; k.type = t; k.is_null = true; return k; }
    static KeyView FromBool(bool v) noexcept { KeyView k; k.type = ColumnType::Bool; k.scalar.b = v; return k; }
    static KeyView FromI32(int32_t v) noexcept { KeyView k; k.type = ColumnType::I32; k.scalar.i32 = v; return k; }
    static KeyView FromI64(int64_t v) noexcept { KeyView k; k.type = ColumnType::I64; k.scalar.i64 = v; return k; }
    static KeyView FromU32(uint32_t v) noexcept { KeyView k; k.type = ColumnType::U32; k.scalar.u32 = v; return k; }
    static KeyView FromU64(uint64_t v) noexcept { KeyView k; k.type = ColumnType::U64; k.scalar.u64 = v; return k; }
    static KeyView FromF32(float v) noexcept { KeyView k; k.type = ColumnType::F32; k.scalar.f32 = v; return k; }
    static KeyView FromF64(double v) noexcept { KeyView k; k.type = ColumnType::F64; k.scalar.f64 = v; return k; }
    static KeyView FromString(std::string_view s) noexcept { KeyView k; k.type = ColumnType::String; k.bytes = s; return k; }
    static KeyView FromBytes(std::string_view s) noexcept { KeyView k; k.type = ColumnType::Bytes; k.bytes = s; return k; }
};

/// Cold-path owned Value for CLI / debug / table formatting (never used on hot WBIN path).
using Blob = std::vector<uint8_t>;
using Value = std::variant<
    std::monostate,
    bool,
    int32_t,
    int64_t,
    uint32_t,
    uint64_t,
    float,
    double,
    std::string,
    Blob>;

/// Fast 64-bit mixing hash (SplitMix64 finalizer).
inline uint64_t HashU64(uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

/// Fast byte-slice hash (FNV-1a / Wyhash-inspired 64-bit mixer).
inline uint64_t HashBytes(const void* data, size_t len) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = 0x243f6a8885a308d3ULL ^ (len * 0x9e3779b97f4a7c15ULL);
    while (len >= 8) {
        uint64_t v = 0;
        std::memcpy(&v, p, 8);
        h ^= v;
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= h >> 31;
        p += 8;
        len -= 8;
    }
    if (len > 0) {
        uint64_t tail = 0;
        std::memcpy(&tail, p, len);
        h ^= tail;
        h *= 0x94d049bb133111ebULL;
        h ^= h >> 31;
    }
    return h;
}

} // namespace database

namespace Database = database;

#endif // WHISKDB_STORE_TYPES_HPP
