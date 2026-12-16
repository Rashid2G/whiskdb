#ifndef WHISKDB_STORE_FLAT_HASH_MAP_HPP
#define WHISKDB_STORE_FLAT_HASH_MAP_HPP

#include "store/types.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace database {

template <typename K>
struct FastHash {
    uint64_t operator()(const K& k) const noexcept {
        if constexpr (std::is_integral_v<K>) {
            return HashU64(static_cast<uint64_t>(k));
        } else if constexpr (std::is_floating_point_v<K>) {
            uint64_t bits = 0;
            if constexpr (sizeof(K) == 4) {
                uint32_t b32 = 0;
                if (std::isnan(k)) {
                    b32 = 0x7FC00000U;
                } else {
                    std::memcpy(&b32, &k, 4);
                    if (b32 == 0x80000000U) b32 = 0;
                }
                bits = b32;
            } else {
                if (std::isnan(k)) {
                    bits = 0x7FF8000000000000ULL;
                } else {
                    std::memcpy(&bits, &k, 8);
                    if (bits == 0x8000000000000000ULL) bits = 0;
                }
            }
            return HashU64(bits);
        } else {
            return HashBytes(k.data(), k.size());
        }
    }

    uint64_t operator()(std::string_view sv) const noexcept {
        return HashBytes(sv.data(), sv.size());
    }
};

/**
 * @brief Cache-friendly open-addressed flat hash map with backward-shift deletion.
 *
 * Uses a 1-byte control tag per slot (0 = empty, high bit 1 = occupied with 7-bit H2 fingerprint)
 * for SwissTable-like fast negative checks and zero linked-list allocations.
 */
template <typename K, typename V, typename Hash = FastHash<K>>
class FlatHashMap {
public:
    FlatHashMap() = default;

    explicit FlatHashMap(size_t initial_cap) {
        Reserve(initial_cap);
    }

    size_t Size() const noexcept { return size_; }
    bool Empty() const noexcept { return size_ == 0; }

    void Clear() noexcept {
        if (cap_ == 0) return;
        std::memset(ctrl_.data(), 0, cap_);
        for (size_t i = 0; i < cap_; ++i) {
            slots_[i] = Slot{};
        }
        size_ = 0;
    }

    void Reserve(size_t count) {
        size_t need = 16;
        while (need * 7 / 8 < count) need <<= 1;
        if (need > cap_) Rehash(need);
    }

    template <typename KeyLike>
    V* Find(const KeyLike& key) noexcept {
        if (size_ == 0) return nullptr;
        const uint64_t h = Hash{}(key);
        const uint8_t tag = MakeTag(h);
        size_t idx = static_cast<size_t>(h) & mask_;
        while (true) {
            const uint8_t c = ctrl_[idx];
            if (c == 0) return nullptr;
            if (c == tag && KeysEqual(slots_[idx].key, key)) {
                return &slots_[idx].value;
            }
            idx = (idx + 1) & mask_;
        }
    }

    template <typename KeyLike>
    const V* Find(const KeyLike& key) const noexcept {
        return const_cast<FlatHashMap*>(this)->Find(key);
    }

    /// Inserts (key, value) if key is absent. Returns {ptr, inserted}.
    std::pair<V*, bool> Emplace(K key, V value) {
        if (cap_ == 0 || (size_ + 1) * 8 >= cap_ * 7) {
            Rehash(cap_ == 0 ? 16 : cap_ * 2);
        }
        const uint64_t h = Hash{}(key);
        const uint8_t tag = MakeTag(h);
        size_t idx = static_cast<size_t>(h) & mask_;
        while (true) {
            const uint8_t c = ctrl_[idx];
            if (c == 0) {
                ctrl_[idx] = tag;
                slots_[idx].key = std::move(key);
                slots_[idx].value = std::move(value);
                ++size_;
                return {&slots_[idx].value, true};
            }
            if (c == tag && KeysEqual(slots_[idx].key, key)) {
                return {&slots_[idx].value, false};
            }
            idx = (idx + 1) & mask_;
        }
    }

    /// Finds or inserts default-constructed value for key (supports heterogeneous string_view).
    template <typename KeyLike>
    V& GetOrEmplace(const KeyLike& key) {
        if (cap_ == 0 || (size_ + 1) * 8 >= cap_ * 7) {
            Rehash(cap_ == 0 ? 16 : cap_ * 2);
        }
        const uint64_t h = Hash{}(key);
        const uint8_t tag = MakeTag(h);
        size_t idx = static_cast<size_t>(h) & mask_;
        while (true) {
            const uint8_t c = ctrl_[idx];
            if (c == 0) {
                ctrl_[idx] = tag;
                slots_[idx].key = K(key);
                slots_[idx].value = V{};
                ++size_;
                return slots_[idx].value;
            }
            if (c == tag && KeysEqual(slots_[idx].key, key)) {
                return slots_[idx].value;
            }
            idx = (idx + 1) & mask_;
        }
    }

    /// Backward-shift deletion (no tombstones -> probe lengths never degrade!).
    template <typename KeyLike>
    bool Erase(const KeyLike& key) noexcept {
        if (size_ == 0) return false;
        const uint64_t h = Hash{}(key);
        const uint8_t tag = MakeTag(h);
        size_t idx = static_cast<size_t>(h) & mask_;
        while (true) {
            const uint8_t c = ctrl_[idx];
            if (c == 0) return false;
            if (c == tag && KeysEqual(slots_[idx].key, key)) {
                // Cyclic probe-ahead backward-shift deletion so an in-place entry
                // between the deleted slot and a displaced entry never strands keys.
                size_t cur = idx;
                while (true) {
                    size_t probe = (cur + 1) & mask_;
                    bool shifted = false;
                    while (ctrl_[probe] != 0) {
                        const size_t p_home = static_cast<size_t>(Hash{}(slots_[probe].key)) & mask_;
                        // Valid to move slots_[probe] into `cur` iff `cur` lies on [p_home, probe) mod cap_
                        const size_t d_probe = (probe - p_home) & mask_;
                        const size_t d_cur = (probe - cur) & mask_;
                        if (d_probe >= d_cur) {
                            ctrl_[cur] = ctrl_[probe];
                            slots_[cur] = std::move(slots_[probe]);
                            cur = probe;
                            shifted = true;
                            break;
                        }
                        probe = (probe + 1) & mask_;
                    }
                    if (!shifted) {
                        ctrl_[cur] = 0;
                        slots_[cur] = Slot{};
                        break;
                    }
                }
                --size_;
                return true;
            }
            idx = (idx + 1) & mask_;
        }
    }

    template <typename Fn>
    void ForEach(Fn&& fn) const {
        for (size_t i = 0; i < cap_; ++i) {
            if (ctrl_[i] != 0) {
                fn(slots_[i].key, slots_[i].value);
            }
        }
    }

private:
    struct Slot {
        K key{};
        V value{};
    };

    static constexpr uint8_t MakeTag(uint64_t h) noexcept {
        return static_cast<uint8_t>(0x80U | ((h >> 57) & 0x7FU));
    }

    template <typename A, typename B>
    static bool KeysEqual(const A& a, const B& b) noexcept {
        if constexpr (std::is_same_v<A, std::string> && std::is_same_v<B, std::string_view>) {
            return std::string_view(a) == b;
        } else if constexpr (std::is_same_v<A, std::string_view> && std::is_same_v<B, std::string>) {
            return a == std::string_view(b);
        } else if constexpr (std::is_floating_point_v<A> && std::is_floating_point_v<B>) {
            if (std::isnan(a) && std::isnan(b)) return true;
            return a == b;
        } else {
            return a == b;
        }
    }

    void Rehash(size_t new_cap) {
        std::vector<uint8_t> old_ctrl = std::move(ctrl_);
        std::vector<Slot> old_slots = std::move(slots_);
        const size_t old_cap = cap_;

        cap_ = new_cap;
        mask_ = new_cap - 1;
        ctrl_.assign(cap_, 0);
        slots_.resize(cap_);
        size_ = 0;

        for (size_t i = 0; i < old_cap; ++i) {
            if (old_ctrl[i] != 0) {
                Emplace(std::move(old_slots[i].key), std::move(old_slots[i].value));
            }
        }
    }

    std::vector<uint8_t> ctrl_;
    std::vector<Slot> slots_;
    size_t cap_{0};
    size_t mask_{0};
    size_t size_{0};
};

} // namespace database

#endif // WHISKDB_STORE_FLAT_HASH_MAP_HPP
