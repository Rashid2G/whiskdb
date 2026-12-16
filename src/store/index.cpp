#include "store/index.hpp"

#include <limits>
#include <type_traits>

namespace database {

namespace {

inline uint64_t KeyToU64(const KeyView& k) noexcept {
    switch (k.type) {
        case ColumnType::Bool: return k.scalar.b ? 1ULL : 0ULL;
        case ColumnType::U32:  return k.scalar.u32;
        case ColumnType::U64:  return k.scalar.u64;
        case ColumnType::I32:  return static_cast<uint64_t>(static_cast<uint32_t>(k.scalar.i32));
        case ColumnType::I64:  return static_cast<uint64_t>(k.scalar.i64);
        default: return 0;
    }
}

inline int64_t KeyToI64(const KeyView& k) noexcept {
    switch (k.type) {
        case ColumnType::I32: return k.scalar.i32;
        case ColumnType::I64: return k.scalar.i64;
        case ColumnType::U32: return static_cast<int64_t>(k.scalar.u32);
        case ColumnType::U64: return static_cast<int64_t>(k.scalar.u64);
        default: return 0;
    }
}

inline double KeyToF64(const KeyView& k) noexcept {
    return (k.type == ColumnType::F32) ? static_cast<double>(k.scalar.f32) : k.scalar.f64;
}

} // namespace

TypedIndex TypedIndex::Create(IndexDef def, ColumnType col_type) {
    // Auto-select UniqueDirectIndex for unsigned integer unique PKs/indexes
    if (def.kind == IndexKind::UniqueDirect) {
        if (col_type == ColumnType::U32 || col_type == ColumnType::U64) {
            return TypedIndex(std::move(def), col_type, UniqueDirectIndex{});
        }
        // Fallback to UniqueHash for non-unsigned types
        def.kind = IndexKind::UniqueHash;
    }

    const bool unique = IsUniqueIndexKind(def.kind);
    const bool is_hash = (def.kind == IndexKind::UniqueHash || def.kind == IndexKind::Hash);

    switch (col_type) {
        case ColumnType::Bool:
        case ColumnType::U32:
        case ColumnType::U64:
            if (is_hash) {
                if (unique) return TypedIndex(std::move(def), col_type, FlatHashMap<uint64_t, RowPointer>{});
                return TypedIndex(std::move(def), col_type, FlatHashMap<uint64_t, SameKeyEntry>{});
            } else {
                if (unique) return TypedIndex(std::move(def), col_type, BTreeMap<uint64_t, RowPointer>{});
                return TypedIndex(std::move(def), col_type, BTreeMap<uint64_t, SameKeyEntry>{});
            }
        case ColumnType::I32:
        case ColumnType::I64:
            if (is_hash) {
                if (unique) return TypedIndex(std::move(def), col_type, FlatHashMap<int64_t, RowPointer>{});
                return TypedIndex(std::move(def), col_type, FlatHashMap<int64_t, SameKeyEntry>{});
            } else {
                if (unique) return TypedIndex(std::move(def), col_type, BTreeMap<int64_t, RowPointer>{});
                return TypedIndex(std::move(def), col_type, BTreeMap<int64_t, SameKeyEntry>{});
            }
        case ColumnType::F32:
        case ColumnType::F64:
            if (is_hash) {
                if (unique) return TypedIndex(std::move(def), col_type, FlatHashMap<double, RowPointer>{});
                return TypedIndex(std::move(def), col_type, FlatHashMap<double, SameKeyEntry>{});
            } else {
                if (unique) return TypedIndex(std::move(def), col_type, BTreeMap<double, RowPointer>{});
                return TypedIndex(std::move(def), col_type, BTreeMap<double, SameKeyEntry>{});
            }
        case ColumnType::String:
        case ColumnType::Bytes:
            if (is_hash) {
                if (unique) return TypedIndex(std::move(def), col_type, FlatHashMap<std::string, RowPointer>{});
                return TypedIndex(std::move(def), col_type, FlatHashMap<std::string, SameKeyEntry>{});
            } else {
                if (unique) return TypedIndex(std::move(def), col_type, BTreeMap<std::string, RowPointer>{});
                return TypedIndex(std::move(def), col_type, BTreeMap<std::string, SameKeyEntry>{});
            }
    }
    return TypedIndex(std::move(def), col_type, FlatHashMap<uint64_t, RowPointer>{});
}

Result<void> TypedIndex::Insert(const KeyView& key, RowPointer ptr) {
    if (key.is_null) return {};
    bool ok = std::visit(
        [&](auto& idx) -> bool {
            using T = std::decay_t<decltype(idx)>;
            if constexpr (std::is_same_v<T, UniqueDirectIndex>) {
                return idx.Insert(KeyToU64(key), ptr);
            } else if constexpr (std::is_same_v<T, FlatHashMap<uint64_t, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<uint64_t, RowPointer>>) {
                return idx.Emplace(KeyToU64(key), ptr).second;
            } else if constexpr (std::is_same_v<T, FlatHashMap<int64_t, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<int64_t, RowPointer>>) {
                return idx.Emplace(KeyToI64(key), ptr).second;
            } else if constexpr (std::is_same_v<T, FlatHashMap<double, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<double, RowPointer>>) {
                return idx.Emplace(KeyToF64(key), ptr).second;
            } else if constexpr (std::is_same_v<T, FlatHashMap<std::string, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<std::string, RowPointer>>) {
                return idx.Emplace(std::string(key.bytes), ptr).second;
            } else if constexpr (std::is_same_v<T, FlatHashMap<uint64_t, SameKeyEntry>> ||
                                 std::is_same_v<T, BTreeMap<uint64_t, SameKeyEntry>>) {
                idx.GetOrEmplace(KeyToU64(key)).Insert(ptr);
                return true;
            } else if constexpr (std::is_same_v<T, FlatHashMap<int64_t, SameKeyEntry>> ||
                                 std::is_same_v<T, BTreeMap<int64_t, SameKeyEntry>>) {
                idx.GetOrEmplace(KeyToI64(key)).Insert(ptr);
                return true;
            } else if constexpr (std::is_same_v<T, FlatHashMap<double, SameKeyEntry>> ||
                                 std::is_same_v<T, BTreeMap<double, SameKeyEntry>>) {
                idx.GetOrEmplace(KeyToF64(key)).Insert(ptr);
                return true;
            } else if constexpr (std::is_same_v<T, FlatHashMap<std::string, SameKeyEntry>> ||
                                 std::is_same_v<T, BTreeMap<std::string, SameKeyEntry>>) {
                idx.GetOrEmplace(key.bytes).Insert(ptr);
                return true;
            }
            return false;
        },
        impl_);

    if (!ok) {
        return MAKE_ERROR(ErrorCode::AlreadyExists, "Unique constraint violation on index '{}'", def_.name);
    }
    return {};
}

bool TypedIndex::Erase(const KeyView& key, RowPointer ptr) noexcept {
    if (key.is_null) return false;
    return std::visit(
        [&](auto& idx) -> bool {
            using T = std::decay_t<decltype(idx)>;
            if constexpr (std::is_same_v<T, UniqueDirectIndex>) {
                return idx.Erase(KeyToU64(key));
            } else if constexpr (std::is_same_v<T, FlatHashMap<uint64_t, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<uint64_t, RowPointer>>) {
                return idx.Erase(KeyToU64(key));
            } else if constexpr (std::is_same_v<T, FlatHashMap<int64_t, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<int64_t, RowPointer>>) {
                return idx.Erase(KeyToI64(key));
            } else if constexpr (std::is_same_v<T, FlatHashMap<double, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<double, RowPointer>>) {
                return idx.Erase(KeyToF64(key));
            } else if constexpr (std::is_same_v<T, FlatHashMap<std::string, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<std::string, RowPointer>>) {
                return idx.Erase(key.bytes);
            } else if constexpr (std::is_same_v<T, FlatHashMap<uint64_t, SameKeyEntry>> ||
                                 std::is_same_v<T, BTreeMap<uint64_t, SameKeyEntry>>) {
                auto* e = idx.Find(KeyToU64(key));
                if (!e) return false;
                const bool removed = e->Erase(ptr);
                if (e->Empty()) idx.Erase(KeyToU64(key));
                return removed;
            } else if constexpr (std::is_same_v<T, FlatHashMap<int64_t, SameKeyEntry>> ||
                                 std::is_same_v<T, BTreeMap<int64_t, SameKeyEntry>>) {
                auto* e = idx.Find(KeyToI64(key));
                if (!e) return false;
                const bool removed = e->Erase(ptr);
                if (e->Empty()) idx.Erase(KeyToI64(key));
                return removed;
            } else if constexpr (std::is_same_v<T, FlatHashMap<double, SameKeyEntry>> ||
                                 std::is_same_v<T, BTreeMap<double, SameKeyEntry>>) {
                auto* e = idx.Find(KeyToF64(key));
                if (!e) return false;
                const bool removed = e->Erase(ptr);
                if (e->Empty()) idx.Erase(KeyToF64(key));
                return removed;
            } else if constexpr (std::is_same_v<T, FlatHashMap<std::string, SameKeyEntry>> ||
                                 std::is_same_v<T, BTreeMap<std::string, SameKeyEntry>>) {
                auto* e = idx.Find(key.bytes);
                if (!e) return false;
                const bool removed = e->Erase(ptr);
                if (e->Empty()) idx.Erase(key.bytes);
                return removed;
            }
            return false;
        },
        impl_);
}

RowPointer TypedIndex::FindUnique(const KeyView& key) const noexcept {
    if (key.is_null) return RowPointer::Null();
    return std::visit(
        [&](const auto& idx) -> RowPointer {
            using T = std::decay_t<decltype(idx)>;
            if constexpr (std::is_same_v<T, UniqueDirectIndex>) {
                return idx.Find(KeyToU64(key));
            } else if constexpr (std::is_same_v<T, FlatHashMap<uint64_t, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<uint64_t, RowPointer>>) {
                const auto* p = idx.Find(KeyToU64(key));
                return p ? *p : RowPointer::Null();
            } else if constexpr (std::is_same_v<T, FlatHashMap<int64_t, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<int64_t, RowPointer>>) {
                const auto* p = idx.Find(KeyToI64(key));
                return p ? *p : RowPointer::Null();
            } else if constexpr (std::is_same_v<T, FlatHashMap<double, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<double, RowPointer>>) {
                const auto* p = idx.Find(KeyToF64(key));
                return p ? *p : RowPointer::Null();
            } else if constexpr (std::is_same_v<T, FlatHashMap<std::string, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<std::string, RowPointer>>) {
                const auto* p = idx.Find(key.bytes);
                return p ? *p : RowPointer::Null();
            } else {
                return RowPointer::Null();
            }
        },
        impl_);
}

void TypedIndex::FindEq(const KeyView& key, const std::function<bool(RowPointer)>& fn) const {
    if (key.is_null) return;
    std::visit(
        [&](const auto& idx) {
            using T = std::decay_t<decltype(idx)>;
            if constexpr (std::is_same_v<T, UniqueDirectIndex>) {
                const RowPointer p = idx.Find(KeyToU64(key));
                if (p) fn(p);
            } else if constexpr (std::is_same_v<T, FlatHashMap<uint64_t, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<uint64_t, RowPointer>>) {
                if (const auto* p = idx.Find(KeyToU64(key))) fn(*p);
            } else if constexpr (std::is_same_v<T, FlatHashMap<int64_t, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<int64_t, RowPointer>>) {
                if (const auto* p = idx.Find(KeyToI64(key))) fn(*p);
            } else if constexpr (std::is_same_v<T, FlatHashMap<double, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<double, RowPointer>>) {
                if (const auto* p = idx.Find(KeyToF64(key))) fn(*p);
            } else if constexpr (std::is_same_v<T, FlatHashMap<std::string, RowPointer>> ||
                                 std::is_same_v<T, BTreeMap<std::string, RowPointer>>) {
                if (const auto* p = idx.Find(key.bytes)) fn(*p);
            } else if constexpr (std::is_same_v<T, FlatHashMap<uint64_t, SameKeyEntry>> ||
                                 std::is_same_v<T, BTreeMap<uint64_t, SameKeyEntry>>) {
                if (const auto* e = idx.Find(KeyToU64(key))) e->ForEach(fn);
            } else if constexpr (std::is_same_v<T, FlatHashMap<int64_t, SameKeyEntry>> ||
                                 std::is_same_v<T, BTreeMap<int64_t, SameKeyEntry>>) {
                if (const auto* e = idx.Find(KeyToI64(key))) e->ForEach(fn);
            } else if constexpr (std::is_same_v<T, FlatHashMap<double, SameKeyEntry>> ||
                                 std::is_same_v<T, BTreeMap<double, SameKeyEntry>>) {
                if (const auto* e = idx.Find(KeyToF64(key))) e->ForEach(fn);
            } else if constexpr (std::is_same_v<T, FlatHashMap<std::string, SameKeyEntry>> ||
                                 std::is_same_v<T, BTreeMap<std::string, SameKeyEntry>>) {
                if (const auto* e = idx.Find(key.bytes)) e->ForEach(fn);
            }
        },
        impl_);
}

void TypedIndex::SeekRange(const KeyView* lo, bool lo_inc,
                           const KeyView* hi, bool hi_inc,
                           const std::function<bool(RowPointer)>& fn) const {
    if ((lo && lo->is_null) || (hi && hi->is_null)) return;
    std::visit(
        [&](const auto& idx) {
            using T = std::decay_t<decltype(idx)>;
            if constexpr (std::is_same_v<T, UniqueDirectIndex>) {
                uint64_t lo_v = lo ? KeyToU64(*lo) : 0ULL;
                if (lo && !lo_inc) {
                    if (lo_v == std::numeric_limits<uint64_t>::max()) return;
                    ++lo_v;
                }
                uint64_t hi_v = hi ? KeyToU64(*hi) : std::numeric_limits<uint64_t>::max();
                if (hi && !hi_inc) {
                    if (hi_v == 0) return;
                    --hi_v;
                }
                idx.RangeScan(lo_v, hi_v, fn);
            } else if constexpr (std::is_same_v<T, BTreeMap<uint64_t, RowPointer>>) {
                uint64_t lv = lo ? KeyToU64(*lo) : 0;
                uint64_t hv = hi ? KeyToU64(*hi) : 0;
                idx.RangeScan(lo ? &lv : nullptr, lo_inc, hi ? &hv : nullptr, hi_inc,
                              [&](uint64_t, RowPointer p) { return fn(p); });
            } else if constexpr (std::is_same_v<T, BTreeMap<int64_t, RowPointer>>) {
                int64_t lv = lo ? KeyToI64(*lo) : 0;
                int64_t hv = hi ? KeyToI64(*hi) : 0;
                idx.RangeScan(lo ? &lv : nullptr, lo_inc, hi ? &hv : nullptr, hi_inc,
                              [&](int64_t, RowPointer p) { return fn(p); });
            } else if constexpr (std::is_same_v<T, BTreeMap<double, RowPointer>>) {
                double lv = lo ? KeyToF64(*lo) : 0.0;
                double hv = hi ? KeyToF64(*hi) : 0.0;
                idx.RangeScan(lo ? &lv : nullptr, lo_inc, hi ? &hv : nullptr, hi_inc,
                              [&](double, RowPointer p) { return fn(p); });
            } else if constexpr (std::is_same_v<T, BTreeMap<std::string, RowPointer>>) {
                std::string_view lv = lo ? lo->bytes : std::string_view{};
                std::string_view hv = hi ? hi->bytes : std::string_view{};
                idx.RangeScan(lo ? &lv : nullptr, lo_inc, hi ? &hv : nullptr, hi_inc,
                              [&](const std::string&, RowPointer p) { return fn(p); });
            } else if constexpr (std::is_same_v<T, BTreeMap<uint64_t, SameKeyEntry>>) {
                uint64_t lv = lo ? KeyToU64(*lo) : 0;
                uint64_t hv = hi ? KeyToU64(*hi) : 0;
                idx.RangeScan(lo ? &lv : nullptr, lo_inc, hi ? &hv : nullptr, hi_inc,
                              [&](uint64_t, const SameKeyEntry& e) { return e.ForEach(fn); });
            } else if constexpr (std::is_same_v<T, BTreeMap<int64_t, SameKeyEntry>>) {
                int64_t lv = lo ? KeyToI64(*lo) : 0;
                int64_t hv = hi ? KeyToI64(*hi) : 0;
                idx.RangeScan(lo ? &lv : nullptr, lo_inc, hi ? &hv : nullptr, hi_inc,
                              [&](int64_t, const SameKeyEntry& e) { return e.ForEach(fn); });
            } else if constexpr (std::is_same_v<T, BTreeMap<double, SameKeyEntry>>) {
                double lv = lo ? KeyToF64(*lo) : 0.0;
                double hv = hi ? KeyToF64(*hi) : 0.0;
                idx.RangeScan(lo ? &lv : nullptr, lo_inc, hi ? &hv : nullptr, hi_inc,
                              [&](double, const SameKeyEntry& e) { return e.ForEach(fn); });
            } else if constexpr (std::is_same_v<T, BTreeMap<std::string, SameKeyEntry>>) {
                std::string_view lv = lo ? lo->bytes : std::string_view{};
                std::string_view hv = hi ? hi->bytes : std::string_view{};
                idx.RangeScan(lo ? &lv : nullptr, lo_inc, hi ? &hv : nullptr, hi_inc,
                              [&](const std::string&, const SameKeyEntry& e) { return e.ForEach(fn); });
            }
        },
        impl_);
}

void TypedIndex::Clear() noexcept {
    std::visit([](auto& idx) { idx.Clear(); }, impl_);
}

void TypedIndex::ClearRetainCapacity() noexcept {
    std::visit(
        [](auto& idx) {
            using T = std::decay_t<decltype(idx)>;
            if constexpr (std::is_same_v<T, UniqueDirectIndex>) {
                idx.ClearRetainCapacity();
            } else {
                idx.Clear();
            }
        },
        impl_);
}

} // namespace database
