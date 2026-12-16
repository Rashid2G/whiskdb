#ifndef WHISKDB_STORE_PAGE_HPP
#define WHISKDB_STORE_PAGE_HPP

#include "common/sha256.hpp"
#include "store/blob_store.hpp"
#include "store/schema.hpp"
#include "store/types.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace database {

/// 4-byte in-page reference to a variable-length granule chain (or spilled blob).
struct VarLenRef {
    uint16_t length_in_bytes{0};  // 0 = empty; 0xFFFF = spilled blob (32-byte hash in 1 granule)
    uint16_t first_granule{0xFFFF}; // PageOffset (multiple of 64) or kPageEnd (0xFFFF)

    static constexpr uint16_t kBlobSentinel = 0xFFFF;
    static constexpr uint16_t kPageEnd = 0xFFFF;

    bool IsEmpty() const noexcept { return length_in_bytes == 0; }
    bool IsBlob() const noexcept { return length_in_bytes == kBlobSentinel; }
};
static_assert(sizeof(VarLenRef) == 4);

/**
 * @brief Exact 64 KiB dual-growing memory page (modeled on SpacetimeDB crates/table/src/page.rs).
 *
 * Layout inside `data[65472]`:
 *  - Fixed-size row slots grow UPWARD from offset 0 (`header.fixed_hwm`).
 *  - 64-byte aligned VarLenGranules grow DOWNWARD from offset 65472 (`header.var_hwm`).
 *  - Each VarLenGranule has a 2-byte header:
 *      bits 0..5  : payload length (0..62)
 *      bits 6..15 : next granule index (`offset / 64`, 0..1022; 1023 = end of chain)
 *    followed by 62 bytes of payload.
 */
struct alignas(64) Page {
    static constexpr uint32_t kPageSize = 65536;
    static constexpr uint32_t kHeaderSize = 64;
    static constexpr uint32_t kDataSize = kPageSize - kHeaderSize; // 65472 = 1023 * 64
    static constexpr uint16_t kPageEnd = 0xFFFF;
    static constexpr uint16_t kGranuleSize = 64;
    static constexpr uint16_t kGranulePayloadSize = 62;
    static constexpr uint16_t kGranuleNextEnd = 0x3FF; // 1023
    static constexpr uint16_t kMaxGranulesPerObject = 16; // 16 * 62 = 992 bytes before blob spill
    static constexpr size_t   kMaxInlineVarLenBytes = kMaxGranulesPerObject * kGranulePayloadSize;

    struct alignas(64) Header {
        uint16_t fixed_hwm{0};          // high-water mark for fixed slots (bytes from 0)
        uint16_t fixed_free_head{kPageEnd};
        uint16_t fixed_row_size{0};
        uint16_t row_count{0};
        uint16_t var_hwm{kDataSize};    // low-water mark for varlen granules (bytes from 0)
        uint16_t var_free_head{kPageEnd};
        uint16_t var_free_count{0};     // memoized granule freelist count
        uint8_t  has_hash{0};           // 1 if unmodified_hash matches current page bytes
        uint8_t  reserved{0};
        Sha256Digest unmodified_hash{}; // 32 bytes
        uint8_t  pad[16]{};
    };
    static_assert(sizeof(Header) == kHeaderSize);

    Header header{};
    std::array<uint8_t, kDataSize> data{};

    // Out-of-band bitset for fast presence checks & std::countr_zero scanning
    std::vector<uint64_t> present_bits;

    Page() noexcept = default;

    void Reset(uint16_t fixed_row_size) {
        header = Header{};
        header.fixed_row_size = fixed_row_size;
        header.var_hwm = kDataSize;
        header.fixed_free_head = kPageEnd;
        header.var_free_head = kPageEnd;
        const size_t max_slots = (fixed_row_size > 0) ? (kDataSize / fixed_row_size) : 0;
        const size_t words = (max_slots + 63) / 64;
        present_bits.assign(words, 0ULL);
    }

    /// Free byte gap between fixed region and varlen region.
    uint16_t FreeGapBytes() const noexcept {
        return static_cast<uint16_t>(header.var_hwm - header.fixed_hwm);
    }

    /// Number of 64-byte varlen granules available (freelist + gap minus 1 row slot margin).
    uint16_t AvailableVarLenGranules() const noexcept {
        const uint16_t gap = FreeGapBytes();
        const uint16_t from_gap = gap / kGranuleSize;
        return static_cast<uint16_t>(header.var_free_count + from_gap);
    }

    bool CanFitRow(uint16_t needed_granules) const noexcept {
        const bool has_free_slot = (header.fixed_free_head != kPageEnd);
        const uint16_t slot_bytes = has_free_slot ? 0 : header.fixed_row_size;
        const uint16_t fresh_granules =
            (needed_granules > header.var_free_count)
                ? static_cast<uint16_t>(needed_granules - header.var_free_count)
                : 0;
        const uint32_t needed_gap = static_cast<uint32_t>(slot_bytes) +
                                    static_cast<uint32_t>(fresh_granules) * kGranuleSize;
        return needed_gap <= FreeGapBytes();
    }

    bool IsEmpty() const noexcept { return header.row_count == 0; }
    uint16_t RowCount() const noexcept { return header.row_count; }

    bool IsSlotPresent(PageOffset off) const noexcept {
        if (header.fixed_row_size == 0 || off >= header.fixed_hwm) return false;
        const size_t slot = off / header.fixed_row_size;
        return (present_bits[slot >> 6] & (uint64_t{1} << (slot & 63))) != 0;
    }

    const uint8_t* RowSlotPtr(PageOffset off) const noexcept { return data.data() + off; }
    uint8_t* RowSlotPtr(PageOffset off) noexcept { return data.data() + off; }

    /// Allocates a fixed row slot; returns kPageEnd if page has insufficient space.
    PageOffset AllocFixedSlot() noexcept {
        PageOffset off = kPageEnd;
        if (header.fixed_free_head != kPageEnd) {
            off = header.fixed_free_head;
            uint16_t next = kPageEnd;
            std::memcpy(&next, data.data() + off, sizeof(uint16_t));
            header.fixed_free_head = next;
        } else {
            if (static_cast<uint32_t>(header.fixed_hwm) + header.fixed_row_size > header.var_hwm) {
                return kPageEnd;
            }
            off = header.fixed_hwm;
            header.fixed_hwm = static_cast<uint16_t>(header.fixed_hwm + header.fixed_row_size);
        }
        const size_t slot = off / header.fixed_row_size;
        present_bits[slot >> 6] |= (uint64_t{1} << (slot & 63));
        ++header.row_count;
        header.has_hash = 0;
        return off;
    }

    /// Frees a fixed row slot (caller must free any VarLenRefs first).
    void FreeFixedSlot(PageOffset off) noexcept {
        const size_t slot = off / header.fixed_row_size;
        present_bits[slot >> 6] &= ~(uint64_t{1} << (slot & 63));
        std::memcpy(data.data() + off, &header.fixed_free_head, sizeof(uint16_t));
        header.fixed_free_head = off;
        --header.row_count;
        header.has_hash = 0;
    }

    /// Writes a variable-length object into granules (or spills to BlobStore if > 992 B).
    std::optional<VarLenRef> WriteVarLen(std::span<const uint8_t> bytes, BlobStore& blobs) noexcept;

    /// Frees a VarLenRef chain (and releases BlobStore ref if spilled).
    void FreeVarLen(VarLenRef ref, BlobStore& blobs) noexcept;

    /// Reads a VarLenRef into `out` (appends bytes).
    void ReadVarLenAppend(VarLenRef ref, const BlobStore& blobs, std::vector<uint8_t>& out) const;

    /// Reads a VarLenRef directly into `dst` (returns bytes written, or SIZE_MAX if cap too small).
    size_t ReadVarLenInto(VarLenRef ref, const BlobStore& blobs, uint8_t* dst, size_t cap) const noexcept;

    /// Returns exact byte length of a VarLenRef (handles both inline granules and spilled blobs).
    size_t VarLenByteSize(VarLenRef ref, const BlobStore& blobs) const noexcept;

    /// Zero-copy string_view fast path when data fits in a single granule (<= 62 B) or is a BlobStore entry.
    /// Falls back to `scratch` only for multi-granule (63..992 B) objects.
    std::string_view ReadVarLenView(VarLenRef ref, const BlobStore& blobs, std::string& scratch) const;

    /// Writes a validated WBIN row into this page. Returns PageOffset or kPageEnd if page is full.
    PageOffset InsertRowWbin(const TableSchema& schema, std::span<const uint8_t> wbin, BlobStore& blobs) noexcept;

    /// Deletes a row (freeing varlen objects + fixed slot).
    void DeleteRow(const TableSchema& schema, PageOffset off, BlobStore& blobs) noexcept;

    /// Appends WBIN encoding of a row to `out`.
    void ReadRowWbinAppend(const TableSchema& schema, PageOffset off, const BlobStore& blobs,
                           std::vector<uint8_t>& out) const;

    /// Writes WBIN encoding of a row directly into `dst` (returns bytes written, or 0 if cap too small).
    size_t ReadRowWbinInto(const TableSchema& schema, PageOffset off, const BlobStore& blobs,
                           uint8_t* dst, size_t cap) const noexcept;

    /// Computes exact WBIN byte size of a row stored at `off`.
    size_t RowWbinByteSize(const TableSchema& schema, PageOffset off, const BlobStore& blobs) const noexcept;

    /// Extracts a typed KeyView for `col` from a row slot (`scratch` used only for multi-granule varlen).
    KeyView ExtractKey(const TableSchema& schema, PageOffset off, ColId col,
                       const BlobStore& blobs, std::string& scratch) const;

    /// Computes (and caches) SHA-256 hash over header (excluding hash fields) + active page bytes.
    Sha256Digest ContentHash() noexcept;

    /// Serializes full 64 KiB page (header + data + present_bits reconstructed on load) for snapshots.
    void SerializeTo(std::vector<uint8_t>& out) const;
    static bool DeserializeFrom(std::span<const uint8_t> bytes, Page& out_page);

    /// Fast iteration over all present slots using std::countr_zero.
    template <typename Fn>
    void ForEachSlot(Fn&& fn) const {
        const uint16_t stride = header.fixed_row_size;
        if (stride == 0 || header.row_count == 0) return;
        for (size_t wi = 0; wi < present_bits.size(); ++wi) {
            uint64_t word = present_bits[wi];
            while (word != 0) {
                const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
                const PageOffset off = static_cast<PageOffset>((wi * 64 + bit) * stride);
                fn(off);
                word &= (word - 1);
            }
        }
    }

    static uint16_t GranulesNeeded(size_t byte_len) noexcept {
        if (byte_len == 0) return 0;
        if (byte_len > kMaxInlineVarLenBytes) return 1; // 32-byte BlobHash fits in 1 granule
        return static_cast<uint16_t>((byte_len + kGranulePayloadSize - 1) / kGranulePayloadSize);
    }

private:
    PageOffset AllocGranule() noexcept;
    void FreeGranule(PageOffset off) noexcept;
};

/**
 * @brief Recycling pool for 64 KiB Page allocations (avoids OS mmap/malloc churn).
 */
class PagePool {
public:
    explicit PagePool(size_t max_cached = 256) noexcept : max_cached_(max_cached) {}

    std::unique_ptr<Page> Acquire(uint16_t fixed_row_size) {
        std::unique_ptr<Page> p;
        if (!free_pages_.empty()) {
            p = std::move(free_pages_.back());
            free_pages_.pop_back();
        } else {
            p = std::make_unique<Page>();
        }
        p->Reset(fixed_row_size);
        return p;
    }

    void Release(std::unique_ptr<Page> p) noexcept {
        if (!p) return;
        if (free_pages_.size() < max_cached_) {
            free_pages_.push_back(std::move(p));
        }
    }

    size_t CachedCount() const noexcept { return free_pages_.size(); }
    void Clear() noexcept { free_pages_.clear(); }

private:
    size_t max_cached_{256};
    std::vector<std::unique_ptr<Page>> free_pages_;
};

} // namespace database

#endif // WHISKDB_STORE_PAGE_HPP
