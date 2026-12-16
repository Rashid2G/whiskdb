#ifndef WHISKDB_STORE_BLOB_STORE_HPP
#define WHISKDB_STORE_BLOB_STORE_HPP

#include "common/sha256.hpp"
#include "store/types.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <unordered_map>
#include <vector>

namespace database {

using BlobHash = Sha256Digest;

struct BlobHashHasher {
    size_t operator()(const BlobHash& h) const noexcept {
        uint64_t v = 0;
        std::memcpy(&v, h.data(), sizeof(v));
        return static_cast<size_t>(v);
    }
};

/**
 * @brief Content-addressed ref-counted blob store for large variable-length objects (> 992 bytes).
 */
class BlobStore {
public:
    struct Entry {
        std::vector<uint8_t> data;
        uint32_t refcount{0};
    };

    BlobHash Insert(std::span<const uint8_t> bytes) {
        BlobHash h = Sha256Raw(bytes);
        auto it = entries_.find(h);
        if (it != entries_.end()) {
            ++it->second.refcount;
            return h;
        }
        Entry e;
        e.data.assign(bytes.begin(), bytes.end());
        e.refcount = 1;
        total_bytes_ += e.data.size();
        entries_.emplace(h, std::move(e));
        return h;
    }

    void InsertWithHash(const BlobHash& hash, std::vector<uint8_t> bytes, uint32_t refcount = 1) {
        auto it = entries_.find(hash);
        if (it != entries_.end()) {
            it->second.refcount += refcount;
            return;
        }
        total_bytes_ += bytes.size();
        entries_.emplace(hash, Entry{std::move(bytes), refcount});
    }

    void AddRef(const BlobHash& hash, uint32_t delta = 1) noexcept {
        auto it = entries_.find(hash);
        if (it != entries_.end()) {
            it->second.refcount += delta;
        }
    }

    void Release(const BlobHash& hash) noexcept {
        auto it = entries_.find(hash);
        if (it == entries_.end()) return;
        if (it->second.refcount <= 1) {
            total_bytes_ -= it->second.data.size();
            entries_.erase(it);
        } else {
            --it->second.refcount;
        }
    }

    std::span<const uint8_t> Get(const BlobHash& hash) const noexcept {
        auto it = entries_.find(hash);
        if (it == entries_.end()) return {};
        return it->second.data;
    }

    void MergeFrom(BlobStore& other) {
        for (auto& [h, e] : other.entries_) {
            auto it = entries_.find(h);
            if (it != entries_.end()) {
                it->second.refcount += e.refcount;
            } else {
                total_bytes_ += e.data.size();
                entries_.emplace(h, std::move(e));
            }
        }
        other.entries_.clear();
        other.total_bytes_ = 0;
    }

    void Clear() noexcept {
        entries_.clear();
        total_bytes_ = 0;
    }
    size_t Size() const noexcept { return entries_.size(); }
    uint64_t TotalBytes() const noexcept { return total_bytes_; }

    const std::unordered_map<BlobHash, Entry, BlobHashHasher>& Entries() const noexcept {
        return entries_;
    }

private:
    std::unordered_map<BlobHash, Entry, BlobHashHasher> entries_;
    uint64_t total_bytes_{0};
};

} // namespace database

#endif // WHISKDB_STORE_BLOB_STORE_HPP
