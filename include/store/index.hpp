#ifndef WHISKDB_STORE_INDEX_HPP
#define WHISKDB_STORE_INDEX_HPP

#include "errors.hpp"
#include "store/btree.hpp"
#include "store/flat_hash_map.hpp"
#include "store/types.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace database {

/**
 * @brief Compact 24-byte inline small-set of RowPointers for non-unique index keys.
 *
 * Inlines up to 2 RowPointers (zero heap alloc for 1-2 collisions), spills to a raw
 * heap array above 2. Halves B-tree leaf footprint vs std::vector-based entries.
 */
struct SameKeyEntry {
    static constexpr uint32_t kInlineCap = 2;

    uint32_t count{0};
    uint32_t cap{kInlineCap};
    union Storage {
        RowPointer inline_ptrs[kInlineCap];
        RowPointer* heap_ptr;
        Storage() noexcept : inline_ptrs{RowPointer::Null(), RowPointer::Null()} {}
    } storage;

    SameKeyEntry() noexcept = default;
    ~SameKeyEntry() {
        if (cap > kInlineCap && storage.heap_ptr) {
            delete[] storage.heap_ptr;
        }
    }

    SameKeyEntry(const SameKeyEntry&) = delete;
    SameKeyEntry& operator=(const SameKeyEntry&) = delete;

    SameKeyEntry(SameKeyEntry&& o) noexcept : count(o.count), cap(o.cap) {
        if (cap > kInlineCap) {
            storage.heap_ptr = o.storage.heap_ptr;
            o.storage.heap_ptr = nullptr;
            o.cap = kInlineCap;
            o.count = 0;
        } else {
            storage.inline_ptrs[0] = o.storage.inline_ptrs[0];
            storage.inline_ptrs[1] = o.storage.inline_ptrs[1];
            o.count = 0;
        }
    }

    SameKeyEntry& operator=(SameKeyEntry&& o) noexcept {
        if (this != &o) {
            if (cap > kInlineCap && storage.heap_ptr) {
                delete[] storage.heap_ptr;
            }
            count = o.count;
            cap = o.cap;
            if (cap > kInlineCap) {
                storage.heap_ptr = o.storage.heap_ptr;
                o.storage.heap_ptr = nullptr;
                o.cap = kInlineCap;
                o.count = 0;
            } else {
                storage.inline_ptrs[0] = o.storage.inline_ptrs[0];
                storage.inline_ptrs[1] = o.storage.inline_ptrs[1];
                o.count = 0;
            }
        }
        return *this;
    }

    bool Empty() const noexcept { return count == 0; }
    size_t Size() const noexcept { return count; }

    void Insert(RowPointer ptr) {
        if (count < cap) {
            RowPointer* arr = (cap > kInlineCap) ? storage.heap_ptr : storage.inline_ptrs;
            arr[count++] = ptr;
            return;
        }
        const uint32_t new_cap = (cap == kInlineCap) ? 8U : (cap * 2U);
        auto* next = new RowPointer[new_cap];
        const RowPointer* old_arr = (cap > kInlineCap) ? storage.heap_ptr : storage.inline_ptrs;
        for (uint32_t i = 0; i < count; ++i) next[i] = old_arr[i];
        if (cap > kInlineCap) delete[] storage.heap_ptr;
        storage.heap_ptr = next;
        cap = new_cap;
        storage.heap_ptr[count++] = ptr;
    }

    bool Erase(RowPointer ptr) noexcept {
        RowPointer* arr = (cap > kInlineCap) ? storage.heap_ptr : storage.inline_ptrs;
        for (uint32_t i = 0; i < count; ++i) {
            if (arr[i] == ptr) {
                arr[i] = arr[--count];
                return true;
            }
        }
        return false;
    }

    template <typename Fn>
    bool ForEach(Fn&& fn) const {
        const RowPointer* arr = (cap > kInlineCap) ? storage.heap_ptr : storage.inline_ptrs;
        for (uint32_t i = 0; i < count; ++i) {
            if (!fn(arr[i])) return false;
        }
        return true;
    }
};
static_assert(sizeof(SameKeyEntry) == 24);

/**
 * @brief 2-level 4 KiB page-table direct index for dense integer primary keys
 *        (modeled on SpacetimeDB UniqueDirectIndex).
 *
 * Lookup is 2 array loads (~5 ns) with O(1) insert/delete and native ordered range scan.
 * Despecializes cleanly to FlatHashMap if keys exceed kMaxDirectKey.
 */
class UniqueDirectIndex {
public:
    static constexpr uint32_t kBucketShift = 9;
    static constexpr uint32_t kBucketSize = 1U << kBucketShift; // 512 * 8B = 4 KiB
    static constexpr uint32_t kBucketMask = kBucketSize - 1;
    static constexpr uint64_t kMaxDirectKey = 16'777'216ULL; // 16M cap

    using Bucket = std::array<RowPointer, kBucketSize>;

    bool IsDespecialized() const noexcept { return despecialized_; }

    RowPointer Find(uint64_t key) const noexcept {
        if (despecialized_) {
            const RowPointer* p = fallback_.Find(key);
            return p ? *p : RowPointer::Null();
        }
        if (key >= kMaxDirectKey) return RowPointer::Null();
        const size_t outer = static_cast<size_t>(key >> kBucketShift);
        if (outer >= buckets_.size() || !buckets_[outer]) return RowPointer::Null();
        return (*buckets_[outer])[static_cast<size_t>(key & kBucketMask)];
    }

    /// Returns false if duplicate key exists.
    bool Insert(uint64_t key, RowPointer ptr) {
        if (despecialized_) {
            const bool ok = fallback_.Emplace(key, ptr).second;
            if (ok) ++size_;
            return ok;
        }
        if (key >= kMaxDirectKey) {
            Despecialize();
            const bool ok = fallback_.Emplace(key, ptr).second;
            if (ok) ++size_;
            return ok;
        }
        const size_t outer = static_cast<size_t>(key >> kBucketShift);
        if (outer >= buckets_.size()) {
            buckets_.resize(outer + 1);
            bucket_touched_.resize(outer + 1, 0);
        }
        if (!buckets_[outer]) {
            buckets_[outer] = std::make_unique<Bucket>();
            buckets_[outer]->fill(RowPointer::Null());
        }
        RowPointer& slot = (*buckets_[outer])[static_cast<size_t>(key & kBucketMask)];
        if (!slot.IsNull()) return false;
        if (!bucket_touched_[outer]) {
            bucket_touched_[outer] = 1;
            touched_buckets_.push_back(outer);
        }
        slot = ptr;
        ++size_;
        return true;
    }

    /// Overwrites existing entry unconditionally (used for fast in-place/PK replacement).
    void Upsert(uint64_t key, RowPointer ptr) {
        if (despecialized_) {
            fallback_.GetOrEmplace(key) = ptr;
            size_ = fallback_.Size();
            return;
        }
        if (key >= kMaxDirectKey) {
            Despecialize();
            fallback_.GetOrEmplace(key) = ptr;
            size_ = fallback_.Size();
            return;
        }
        const size_t outer = static_cast<size_t>(key >> kBucketShift);
        if (outer >= buckets_.size()) {
            buckets_.resize(outer + 1);
            bucket_touched_.resize(outer + 1, 0);
        }
        if (!buckets_[outer]) {
            buckets_[outer] = std::make_unique<Bucket>();
            buckets_[outer]->fill(RowPointer::Null());
        }
        if (!bucket_touched_[outer]) {
            bucket_touched_[outer] = 1;
            touched_buckets_.push_back(outer);
        }
        RowPointer& slot = (*buckets_[outer])[static_cast<size_t>(key & kBucketMask)];
        if (slot.IsNull()) ++size_;
        slot = ptr;
    }

    bool Erase(uint64_t key) noexcept {
        if (despecialized_) {
            const bool ok = fallback_.Erase(key);
            if (ok) --size_;
            return ok;
        }
        if (key >= kMaxDirectKey) return false;
        const size_t outer = static_cast<size_t>(key >> kBucketShift);
        if (outer >= buckets_.size() || !buckets_[outer]) return false;
        RowPointer& slot = (*buckets_[outer])[static_cast<size_t>(key & kBucketMask)];
        if (slot.IsNull()) return false;
        slot = RowPointer::Null();
        --size_;
        return true;
    }

    void Clear() noexcept {
        buckets_.clear();
        bucket_touched_.clear();
        touched_buckets_.clear();
        fallback_.Clear();
        size_ = 0;
        despecialized_ = false;
    }

    /// Resets all entries WITHOUT freeing allocated 4 KiB buckets (zero-alloc tx overlay reuse!).
    void ClearRetainCapacity() noexcept {
        if (despecialized_) {
            fallback_.Clear();
            size_ = 0;
            return;
        }
        for (size_t o : touched_buckets_) {
            if (buckets_[o]) buckets_[o]->fill(RowPointer::Null());
            bucket_touched_[o] = 0;
        }
        touched_buckets_.clear();
        size_ = 0;
    }

    template <typename Fn>
    void RangeScan(uint64_t lo, uint64_t hi, Fn&& fn) const {
        if (lo > hi) return;
        if (despecialized_) {
            std::vector<std::pair<uint64_t, RowPointer>> matches;
            fallback_.ForEach([&](uint64_t k, RowPointer p) {
                if (k >= lo && k <= hi) {
                    matches.emplace_back(k, p);
                }
            });
            std::sort(matches.begin(), matches.end(),
                      [](const auto& a, const auto& b) noexcept { return a.first < b.first; });
            for (const auto& [k, p] : matches) {
                (void)k;
                if (!fn(p)) return;
            }
            return;
        }
        if (buckets_.empty()) return;
        const uint64_t max_k = std::min(hi, static_cast<uint64_t>(buckets_.size()) * kBucketSize - 1);
        if (lo > max_k) return;
        size_t outer = static_cast<size_t>(lo >> kBucketShift);
        size_t inner = static_cast<size_t>(lo & kBucketMask);
        const size_t end_outer = static_cast<size_t>(max_k >> kBucketShift);
        const size_t end_inner = static_cast<size_t>(max_k & kBucketMask);
        for (; outer <= end_outer; ++outer) {
            if (buckets_[outer]) {
                const size_t stop = (outer == end_outer) ? end_inner : (kBucketSize - 1);
                const auto& b = *buckets_[outer];
                for (size_t i = inner; i <= stop; ++i) {
                    if (!b[i].IsNull()) {
                        if (!fn(b[i])) return;
                    }
                }
            }
            inner = 0;
        }
    }

private:
    void Despecialize() {
        fallback_.Reserve(size_ + 16);
        for (size_t o = 0; o < buckets_.size(); ++o) {
            if (!buckets_[o]) continue;
            const auto& b = *buckets_[o];
            const uint64_t base = static_cast<uint64_t>(o) << kBucketShift;
            for (size_t i = 0; i < kBucketSize; ++i) {
                if (!b[i].IsNull()) {
                    fallback_.Emplace(base + i, b[i]);
                }
            }
        }
        buckets_.clear();
        bucket_touched_.clear();
        touched_buckets_.clear();
        despecialized_ = true;
    }

    std::vector<std::unique_ptr<Bucket>> buckets_;
    std::vector<uint8_t> bucket_touched_;
    std::vector<size_t> touched_buckets_;
    FlatHashMap<uint64_t, RowPointer> fallback_;
    size_t size_{0};
    bool despecialized_{false};
};

/**
 * @brief Type-specialized index container hoisting key type out of index nodes (SpacetimeDB TypedIndex).
 */
class TypedIndex {
public:
    using Variant = std::variant<
        UniqueDirectIndex,
        FlatHashMap<uint64_t, RowPointer>,
        FlatHashMap<int64_t, RowPointer>,
        FlatHashMap<double, RowPointer>,
        FlatHashMap<std::string, RowPointer>,
        FlatHashMap<uint64_t, SameKeyEntry>,
        FlatHashMap<int64_t, SameKeyEntry>,
        FlatHashMap<double, SameKeyEntry>,
        FlatHashMap<std::string, SameKeyEntry>,
        BTreeMap<uint64_t, RowPointer>,
        BTreeMap<int64_t, RowPointer>,
        BTreeMap<double, RowPointer>,
        BTreeMap<std::string, RowPointer>,
        BTreeMap<uint64_t, SameKeyEntry>,
        BTreeMap<int64_t, SameKeyEntry>,
        BTreeMap<double, SameKeyEntry>,
        BTreeMap<std::string, SameKeyEntry>
    >;

    static TypedIndex Create(IndexDef def, ColumnType col_type);

    const IndexDef& Def() const noexcept { return def_; }
    ColumnType ColType() const noexcept { return col_type_; }
    bool IsUnique() const noexcept { return IsUniqueIndexKind(def_.kind); }

    /// Ultra-fast unchecked uint64 PK lookup (avoids std::visit when UniqueDirectIndex).
    RowPointer FindDirectU64(uint64_t pk) const noexcept {
        if (auto* direct = std::get_if<UniqueDirectIndex>(&impl_)) {
            return direct->Find(pk);
        }
        return FindUnique(KeyView::FromU64(pk));
    }

    Result<void> Insert(const KeyView& key, RowPointer ptr);
    bool Erase(const KeyView& key, RowPointer ptr) noexcept;
    RowPointer FindUnique(const KeyView& key) const noexcept;

    /// Calls `fn(RowPointer) -> bool` for all rows matching `key`.
    void FindEq(const KeyView& key, const std::function<bool(RowPointer)>& fn) const;

    /// Calls `fn(RowPointer) -> bool` for all rows in `[lo, hi]` (null = unbounded).
    void SeekRange(const KeyView* lo, bool lo_inc,
                   const KeyView* hi, bool hi_inc,
                   const std::function<bool(RowPointer)>& fn) const;

    void Clear() noexcept;
    void ClearRetainCapacity() noexcept;

private:
    TypedIndex(IndexDef def, ColumnType col_type, Variant impl)
        : def_(std::move(def)), col_type_(col_type), impl_(std::move(impl)) {}

    IndexDef def_;
    ColumnType col_type_{ColumnType::U64};
    Variant impl_;
};

} // namespace database

#endif // WHISKDB_STORE_INDEX_HPP
