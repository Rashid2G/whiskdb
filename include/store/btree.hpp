#ifndef WHISKDB_STORE_BTREE_HPP
#define WHISKDB_STORE_BTREE_HPP

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace database {

/**
 * @brief Cache-friendly B+Tree map (leaf-linked for ultra-fast range scans).
 *
 * Matches Rust's BTreeMap performance characteristics by packing up to kMaxKeys
 * keys contiguously per node, eliminating std::map red-black tree pointer chasing.
 */
template <typename K, typename V, size_t kLeafCap = 16, size_t kInternalCap = 16>
class BTreeMap {
public:
    BTreeMap() = default;
    ~BTreeMap() { Clear(); }

    BTreeMap(const BTreeMap&) = delete;
    BTreeMap& operator=(const BTreeMap&) = delete;

    BTreeMap(BTreeMap&& o) noexcept
        : root_(o.root_), first_leaf_(o.first_leaf_), size_(o.size_) {
        o.root_ = nullptr;
        o.first_leaf_ = nullptr;
        o.size_ = 0;
    }

    BTreeMap& operator=(BTreeMap&& o) noexcept {
        if (this != &o) {
            Clear();
            root_ = o.root_;
            first_leaf_ = o.first_leaf_;
            size_ = o.size_;
            o.root_ = nullptr;
            o.first_leaf_ = nullptr;
            o.size_ = 0;
        }
        return *this;
    }

    size_t Size() const noexcept { return size_; }
    bool Empty() const noexcept { return size_ == 0; }

    void Clear() noexcept {
        if (root_) {
            DestroyNode(root_);
            root_ = nullptr;
            first_leaf_ = nullptr;
            size_ = 0;
        }
    }

    template <typename KeyLike>
    V* Find(const KeyLike& key) noexcept {
        if (!root_) return nullptr;
        LeafNode* leaf = FindLeaf(key);
        const uint16_t idx = LowerBound(leaf->keys.data(), leaf->count, key);
        if (idx < leaf->count && EqualKey(leaf->keys[idx], key)) {
            return &leaf->vals[idx];
        }
        return nullptr;
    }

    template <typename KeyLike>
    const V* Find(const KeyLike& key) const noexcept {
        return const_cast<BTreeMap*>(this)->Find(key);
    }

    /// Inserts (key, val) if absent. Returns {ptr, inserted}.
    std::pair<V*, bool> Emplace(K key, V val) {
        if (!root_) {
            auto* leaf = new LeafNode();
            leaf->keys[0] = std::move(key);
            leaf->vals[0] = std::move(val);
            leaf->count = 1;
            root_ = leaf;
            first_leaf_ = leaf;
            size_ = 1;
            return {&leaf->vals[0], true};
        }

        SplitResult split{};
        auto [ptr, inserted] = InsertInto(root_, std::move(key), std::move(val), split);
        if (split.did_split) {
            auto* new_root = new InternalNode();
            new_root->keys[0] = std::move(split.sep_key);
            new_root->children[0] = root_;
            new_root->children[1] = split.right_node;
            new_root->count = 1;
            root_ = new_root;
        }
        if (inserted) ++size_;
        return {ptr, inserted};
    }

    template <typename KeyLike>
    V& GetOrEmplace(const KeyLike& key) {
        if constexpr (std::is_same_v<std::decay_t<KeyLike>, K>) {
            return *Emplace(key, V{}).first;
        } else {
            if (V* existing = Find(key)) {
                return *existing;
            }
            return *Emplace(K(key), V{}).first;
        }
    }

    template <typename KeyLike>
    bool Erase(const KeyLike& key) noexcept {
        if (!root_) return false;
        return EraseFrom(root_, key);
    }

    /// Scans all entries with `lo <= key <= hi` (unbounded if optional pointer is null).
    /// `fn(const K&, const V&) -> bool` (return false to stop early).
    template <typename KeyLike, typename Fn>
    void RangeScan(const KeyLike* lo, bool lo_inclusive,
                   const KeyLike* hi, bool hi_inclusive,
                   Fn&& fn) const {
        if (!root_ || size_ == 0) return;
        const LeafNode* leaf = lo ? FindLeaf(*lo) : first_leaf_;
        uint16_t idx = 0;
        if (lo) {
            idx = LowerBound(leaf->keys.data(), leaf->count, *lo);
            if (!lo_inclusive && idx < leaf->count && EqualKey(leaf->keys[idx], *lo)) {
                ++idx;
            }
        }
        while (leaf != nullptr) {
            while (idx < leaf->count) {
                if (hi) {
                    if (hi_inclusive) {
                        if (GreaterKey(leaf->keys[idx], *hi)) return;
                    } else {
                        if (!LessKey(leaf->keys[idx], *hi)) return;
                    }
                }
                if (!fn(leaf->keys[idx], leaf->vals[idx])) return;
                ++idx;
            }
            leaf = leaf->next;
            idx = 0;
        }
    }

    template <typename Fn>
    void ForEach(Fn&& fn) const {
        const LeafNode* leaf = first_leaf_;
        while (leaf != nullptr) {
            for (uint16_t i = 0; i < leaf->count; ++i) {
                if (!fn(leaf->keys[i], leaf->vals[i])) return;
            }
            leaf = leaf->next;
        }
    }

private:
    struct Node {
        bool is_leaf{true};
        uint16_t count{0};
    };

    struct LeafNode : Node {
        LeafNode() { this->is_leaf = true; }
        LeafNode* prev{nullptr};
        LeafNode* next{nullptr};
        std::array<K, kLeafCap> keys{};
        std::array<V, kLeafCap> vals{};
    };

    struct InternalNode : Node {
        InternalNode() { this->is_leaf = false; }
        std::array<K, kInternalCap> keys{};
        std::array<Node*, kInternalCap + 1> children{};
    };

    struct SplitResult {
        bool did_split{false};
        K sep_key{};
        Node* right_node{nullptr};
    };

    template <typename A, typename B>
    static bool LessKey(const A& a, const B& b) noexcept {
        if constexpr (std::is_same_v<A, std::string> && std::is_same_v<B, std::string_view>) {
            return std::string_view(a) < b;
        } else if constexpr (std::is_same_v<A, std::string_view> && std::is_same_v<B, std::string>) {
            return a < std::string_view(b);
        } else if constexpr (std::is_floating_point_v<A> && std::is_floating_point_v<B>) {
            // Total ordering: -0.0 == +0.0, NaN sorts consistently after +inf
            const bool a_nan = std::isnan(a);
            const bool b_nan = std::isnan(b);
            if (a_nan || b_nan) return !a_nan && b_nan;
            return a < b;
        } else {
            return a < b;
        }
    }

    template <typename A, typename B>
    static bool EqualKey(const A& a, const B& b) noexcept {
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

    template <typename A, typename B>
    static bool GreaterKey(const A& a, const B& b) noexcept {
        return LessKey(b, a);
    }

    template <typename KeyLike>
    static uint16_t LowerBound(const K* keys, uint16_t count, const KeyLike& target) noexcept {
        uint16_t lo = 0;
        uint16_t hi = count;
        while (lo < hi) {
            const uint16_t mid = static_cast<uint16_t>(lo + ((hi - lo) >> 1));
            if (LessKey(keys[mid], target)) {
                lo = static_cast<uint16_t>(mid + 1);
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    template <typename KeyLike>
    static uint16_t UpperBound(const K* keys, uint16_t count, const KeyLike& target) noexcept {
        uint16_t lo = 0;
        uint16_t hi = count;
        while (lo < hi) {
            const uint16_t mid = static_cast<uint16_t>(lo + ((hi - lo) >> 1));
            if (!GreaterKey(keys[mid], target)) {
                lo = static_cast<uint16_t>(mid + 1);
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    template <typename KeyLike>
    LeafNode* FindLeaf(const KeyLike& key) const noexcept {
        Node* cur = root_;
        while (!cur->is_leaf) {
            auto* internal = static_cast<InternalNode*>(cur);
            const uint16_t idx = UpperBound(internal->keys.data(), internal->count, key);
            cur = internal->children[idx];
        }
        return static_cast<LeafNode*>(cur);
    }

    std::pair<V*, bool> InsertInto(Node* node, K key, V val, SplitResult& out_split) {
        if (node->is_leaf) {
            auto* leaf = static_cast<LeafNode*>(node);
            const uint16_t idx = LowerBound(leaf->keys.data(), leaf->count, key);
            if (idx < leaf->count && EqualKey(leaf->keys[idx], key)) {
                return {&leaf->vals[idx], false};
            }
            if (leaf->count < kLeafCap) {
                for (uint16_t i = leaf->count; i > idx; --i) {
                    leaf->keys[i] = std::move(leaf->keys[i - 1]);
                    leaf->vals[i] = std::move(leaf->vals[i - 1]);
                }
                leaf->keys[idx] = std::move(key);
                leaf->vals[idx] = std::move(val);
                ++leaf->count;
                return {&leaf->vals[idx], true};
            }

            // Split leaf
            auto* right = new LeafNode();
            right->next = leaf->next;
            right->prev = leaf;
            if (leaf->next) leaf->next->prev = right;
            leaf->next = right;

            constexpr uint16_t kMid = (kLeafCap + 1) / 2;
            std::array<K, kLeafCap + 1> tmp_k{};
            std::array<V, kLeafCap + 1> tmp_v{};
            for (uint16_t i = 0; i < idx; ++i) {
                tmp_k[i] = std::move(leaf->keys[i]);
                tmp_v[i] = std::move(leaf->vals[i]);
            }
            tmp_k[idx] = std::move(key);
            tmp_v[idx] = std::move(val);
            for (uint16_t i = idx; i < kLeafCap; ++i) {
                tmp_k[i + 1] = std::move(leaf->keys[i]);
                tmp_v[i + 1] = std::move(leaf->vals[i]);
            }

            leaf->count = kMid;
            for (uint16_t i = 0; i < kMid; ++i) {
                leaf->keys[i] = std::move(tmp_k[i]);
                leaf->vals[i] = std::move(tmp_v[i]);
            }
            for (uint16_t i = kMid; i < kLeafCap; ++i) {
                leaf->keys[i] = K{};
                leaf->vals[i] = V{};
            }
            right->count = static_cast<uint16_t>((kLeafCap + 1) - kMid);
            for (uint16_t i = 0; i < right->count; ++i) {
                right->keys[i] = std::move(tmp_k[kMid + i]);
                right->vals[i] = std::move(tmp_v[kMid + i]);
            }

            out_split.did_split = true;
            out_split.sep_key = right->keys[0];
            out_split.right_node = right;

            V* ret_ptr = (idx < kMid) ? &leaf->vals[idx] : &right->vals[idx - kMid];
            return {ret_ptr, true};
        }

        // Internal node
        auto* internal = static_cast<InternalNode*>(node);
        const uint16_t child_idx = UpperBound(internal->keys.data(), internal->count, key);
        SplitResult child_split{};
        auto res = InsertInto(internal->children[child_idx], std::move(key), std::move(val), child_split);
        if (!child_split.did_split) {
            return res;
        }

        if (internal->count < kInternalCap) {
            for (uint16_t i = internal->count; i > child_idx; --i) {
                internal->keys[i] = std::move(internal->keys[i - 1]);
                internal->children[i + 1] = internal->children[i];
            }
            internal->keys[child_idx] = std::move(child_split.sep_key);
            internal->children[child_idx + 1] = child_split.right_node;
            ++internal->count;
            return res;
        }

        // Split internal node
        auto* right = new InternalNode();
        constexpr uint16_t kMid = kInternalCap / 2;
        std::array<K, kInternalCap + 1> tmp_k{};
        std::array<Node*, kInternalCap + 2> tmp_c{};

        for (uint16_t i = 0; i < child_idx; ++i) tmp_k[i] = std::move(internal->keys[i]);
        tmp_k[child_idx] = std::move(child_split.sep_key);
        for (uint16_t i = child_idx; i < kInternalCap; ++i) tmp_k[i + 1] = std::move(internal->keys[i]);

        for (uint16_t i = 0; i <= child_idx; ++i) tmp_c[i] = internal->children[i];
        tmp_c[child_idx + 1] = child_split.right_node;
        for (uint16_t i = child_idx + 1; i <= kInternalCap; ++i) tmp_c[i + 1] = internal->children[i];

        internal->count = kMid;
        for (uint16_t i = 0; i < kMid; ++i) internal->keys[i] = std::move(tmp_k[i]);
        for (uint16_t i = kMid; i < kInternalCap; ++i) internal->keys[i] = K{};
        for (uint16_t i = 0; i <= kMid; ++i) internal->children[i] = tmp_c[i];
        for (uint16_t i = kMid + 1; i <= kInternalCap; ++i) internal->children[i] = nullptr;

        out_split.did_split = true;
        out_split.sep_key = std::move(tmp_k[kMid]);
        out_split.right_node = right;

        right->count = static_cast<uint16_t>(kInternalCap - kMid);
        for (uint16_t i = 0; i < right->count; ++i) right->keys[i] = std::move(tmp_k[kMid + 1 + i]);
        for (uint16_t i = 0; i <= right->count; ++i) right->children[i] = tmp_c[kMid + 1 + i];

        return res;
    }

    template <typename KeyLike>
    bool EraseFrom(Node*& node, const KeyLike& key) noexcept {
        if (node->is_leaf) {
            auto* leaf = static_cast<LeafNode*>(node);
            const uint16_t idx = LowerBound(leaf->keys.data(), leaf->count, key);
            if (idx >= leaf->count || !EqualKey(leaf->keys[idx], key)) {
                return false;
            }
            for (uint16_t i = idx; i + 1 < leaf->count; ++i) {
                leaf->keys[i] = std::move(leaf->keys[i + 1]);
                leaf->vals[i] = std::move(leaf->vals[i + 1]);
            }
            leaf->keys[leaf->count - 1] = K{};
            leaf->vals[leaf->count - 1] = V{};
            --leaf->count;
            --size_;

            if (leaf->count == 0) {
                if (leaf->prev) {
                    leaf->prev->next = leaf->next;
                } else {
                    first_leaf_ = leaf->next;
                }
                if (leaf->next) {
                    leaf->next->prev = leaf->prev;
                }
                delete leaf;
                node = nullptr;
            }
            return true;
        }

        auto* internal = static_cast<InternalNode*>(node);
        const uint16_t child_idx = UpperBound(internal->keys.data(), internal->count, key);
        if (!EraseFrom(internal->children[child_idx], key)) {
            return false;
        }

        if (internal->children[child_idx] != nullptr) {
            return true;
        }

        if (internal->count == 0) {
            delete internal;
            node = nullptr;
            return true;
        }

        if (child_idx == 0) {
            for (uint16_t i = 0; i + 1 < internal->count; ++i) {
                internal->keys[i] = std::move(internal->keys[i + 1]);
            }
            for (uint16_t i = 0; i < internal->count; ++i) {
                internal->children[i] = internal->children[i + 1];
            }
        } else {
            for (uint16_t i = static_cast<uint16_t>(child_idx - 1); i + 1 < internal->count; ++i) {
                internal->keys[i] = std::move(internal->keys[i + 1]);
            }
            for (uint16_t i = child_idx; i < internal->count; ++i) {
                internal->children[i] = internal->children[i + 1];
            }
        }
        internal->keys[internal->count - 1] = K{};
        internal->children[internal->count] = nullptr;
        --internal->count;

        // Collapse single-child internal node directly into its surviving child
        if (internal->count == 0) {
            Node* only_child = internal->children[0];
            delete internal;
            node = only_child;
        }
        return true;
    }

    static void DestroyNode(Node* node) noexcept {
        if (node->is_leaf) {
            delete static_cast<LeafNode*>(node);
        } else {
            auto* internal = static_cast<InternalNode*>(node);
            for (uint16_t i = 0; i <= internal->count; ++i) {
                DestroyNode(internal->children[i]);
            }
            delete internal;
        }
    }

    Node* root_{nullptr};
    LeafNode* first_leaf_{nullptr};
    size_t size_{0};
};

} // namespace database

#endif // WHISKDB_STORE_BTREE_HPP
