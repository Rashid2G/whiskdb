#include "store/page.hpp"
#include "store/wbin.hpp"

#include <algorithm>
#include <cstring>

namespace database {

namespace {

inline uint16_t PackGranuleHeader(uint8_t len, uint16_t next_off) noexcept {
    const uint16_t next_idx = (next_off == Page::kPageEnd)
                                  ? Page::kGranuleNextEnd
                                  : static_cast<uint16_t>(next_off / Page::kGranuleSize);
    return static_cast<uint16_t>((len & 0x3FU) | ((next_idx & 0x3FFU) << 6));
}

inline uint8_t UnpackGranuleLen(uint16_t hdr) noexcept {
    return static_cast<uint8_t>(hdr & 0x3FU);
}

inline PageOffset UnpackGranuleNext(uint16_t hdr) noexcept {
    const uint16_t next_idx = static_cast<uint16_t>((hdr >> 6) & 0x3FFU);
    return (next_idx == Page::kGranuleNextEnd)
               ? Page::kPageEnd
               : static_cast<PageOffset>(next_idx * Page::kGranuleSize);
}

} // namespace

PageOffset Page::AllocGranule() noexcept {
    if (header.var_free_head != kPageEnd) {
        const PageOffset off = header.var_free_head;
        uint16_t next = kPageEnd;
        std::memcpy(&next, data.data() + off, sizeof(uint16_t));
        header.var_free_head = next;
        --header.var_free_count;
        header.has_hash = 0;
        return off;
    }
    if (header.var_hwm < kGranuleSize ||
        static_cast<uint16_t>(header.var_hwm - kGranuleSize) < header.fixed_hwm) {
        return kPageEnd;
    }
    header.var_hwm = static_cast<uint16_t>(header.var_hwm - kGranuleSize);
    header.has_hash = 0;
    return header.var_hwm;
}

void Page::FreeGranule(PageOffset off) noexcept {
    std::memcpy(data.data() + off, &header.var_free_head, sizeof(uint16_t));
    header.var_free_head = off;
    ++header.var_free_count;
    header.has_hash = 0;
}

std::optional<VarLenRef> Page::WriteVarLen(std::span<const uint8_t> bytes, BlobStore& blobs) noexcept {
    if (bytes.empty()) {
        return VarLenRef{0, kPageEnd};
    }

    // Large object > 992 bytes: spill to BlobStore and store 32-byte hash in 1 granule
    if (bytes.size() > kMaxInlineVarLenBytes) {
        const PageOffset g = AllocGranule();
        if (g == kPageEnd) return std::nullopt;
        const BlobHash hash = blobs.Insert(bytes);
        const uint16_t ghdr = PackGranuleHeader(static_cast<uint8_t>(hash.size()), kPageEnd);
        std::memcpy(data.data() + g, &ghdr, sizeof(uint16_t));
        std::memcpy(data.data() + g + 2, hash.data(), hash.size());
        return VarLenRef{VarLenRef::kBlobSentinel, g};
    }

    // Inline granule chain (<= 16 granules)
    const uint16_t needed = GranulesNeeded(bytes.size());
    if (needed > AvailableVarLenGranules()) {
        return std::nullopt;
    }

    PageOffset first = kPageEnd;
    PageOffset prev = kPageEnd;
    size_t pos = 0;
    for (uint16_t gi = 0; gi < needed; ++gi) {
        const PageOffset g = AllocGranule();
        if (g == kPageEnd) {
            // Rollback allocated granules on unexpected failure
            if (first != kPageEnd) {
                FreeVarLen(VarLenRef{static_cast<uint16_t>(pos), first}, blobs);
            }
            return std::nullopt;
        }
        const uint8_t chunk = static_cast<uint8_t>(
            std::min<size_t>(kGranulePayloadSize, bytes.size() - pos));
        const uint16_t ghdr = PackGranuleHeader(chunk, kPageEnd);
        std::memcpy(data.data() + g, &ghdr, sizeof(uint16_t));
        std::memcpy(data.data() + g + 2, bytes.data() + pos, chunk);
        pos += chunk;

        if (prev != kPageEnd) {
            uint16_t prev_hdr = 0;
            std::memcpy(&prev_hdr, data.data() + prev, sizeof(uint16_t));
            const uint8_t prev_len = UnpackGranuleLen(prev_hdr);
            prev_hdr = PackGranuleHeader(prev_len, g);
            std::memcpy(data.data() + prev, &prev_hdr, sizeof(uint16_t));
        } else {
            first = g;
        }
        prev = g;
    }

    return VarLenRef{static_cast<uint16_t>(bytes.size()), first};
}

void Page::FreeVarLen(VarLenRef ref, BlobStore& blobs) noexcept {
    if (ref.IsEmpty() || ref.first_granule == kPageEnd) return;

    if (ref.IsBlob()) {
        BlobHash hash{};
        std::memcpy(hash.data(), data.data() + ref.first_granule + 2, hash.size());
        blobs.Release(hash);
        FreeGranule(ref.first_granule);
        return;
    }

    PageOffset cur = ref.first_granule;
    while (cur != kPageEnd) {
        uint16_t hdr = 0;
        std::memcpy(&hdr, data.data() + cur, sizeof(uint16_t));
        const PageOffset next = UnpackGranuleNext(hdr);
        FreeGranule(cur);
        cur = next;
    }
}

size_t Page::VarLenByteSize(VarLenRef ref, const BlobStore& blobs) const noexcept {
    if (ref.IsEmpty()) return 0;
    if (ref.IsBlob()) {
        BlobHash hash{};
        std::memcpy(hash.data(), data.data() + ref.first_granule + 2, hash.size());
        return blobs.Get(hash).size();
    }
    return ref.length_in_bytes;
}

void Page::ReadVarLenAppend(VarLenRef ref, const BlobStore& blobs, std::vector<uint8_t>& out) const {
    if (ref.IsEmpty()) return;
    if (ref.IsBlob()) {
        BlobHash hash{};
        std::memcpy(hash.data(), data.data() + ref.first_granule + 2, hash.size());
        const auto sp = blobs.Get(hash);
        const size_t old = out.size();
        out.resize(old + sp.size());
        if (!sp.empty()) std::memcpy(out.data() + old, sp.data(), sp.size());
        return;
    }

    const size_t old = out.size();
    out.resize(old + ref.length_in_bytes);
    uint8_t* dst = out.data() + old;
    PageOffset cur = ref.first_granule;
    while (cur != kPageEnd) {
        uint16_t hdr = 0;
        std::memcpy(&hdr, data.data() + cur, sizeof(uint16_t));
        const uint8_t len = UnpackGranuleLen(hdr);
        std::memcpy(dst, data.data() + cur + 2, len);
        dst += len;
        cur = UnpackGranuleNext(hdr);
    }
}

size_t Page::ReadVarLenInto(VarLenRef ref, const BlobStore& blobs, uint8_t* dst, size_t cap) const noexcept {
    if (ref.IsEmpty()) return 0;
    if (ref.IsBlob()) {
        BlobHash hash{};
        std::memcpy(hash.data(), data.data() + ref.first_granule + 2, hash.size());
        const auto sp = blobs.Get(hash);
        if (sp.size() > cap) return std::numeric_limits<size_t>::max();
        if (!sp.empty()) std::memcpy(dst, sp.data(), sp.size());
        return sp.size();
    }
    if (ref.length_in_bytes > cap) return std::numeric_limits<size_t>::max();
    size_t written = 0;
    PageOffset cur = ref.first_granule;
    while (cur != kPageEnd) {
        uint16_t hdr = 0;
        std::memcpy(&hdr, data.data() + cur, sizeof(uint16_t));
        const uint8_t len = UnpackGranuleLen(hdr);
        std::memcpy(dst + written, data.data() + cur + 2, len);
        written += len;
        cur = UnpackGranuleNext(hdr);
    }
    return written;
}

std::string_view Page::ReadVarLenView(VarLenRef ref, const BlobStore& blobs, std::string& scratch) const {
    if (ref.IsEmpty()) return {};
    if (ref.IsBlob()) {
        BlobHash hash{};
        std::memcpy(hash.data(), data.data() + ref.first_granule + 2, hash.size());
        const auto sp = blobs.Get(hash);
        return std::string_view(reinterpret_cast<const char*>(sp.data()), sp.size());
    }
    // Single-granule zero-copy fast path (<= 62 bytes)
    if (ref.length_in_bytes <= kGranulePayloadSize) {
        return std::string_view(reinterpret_cast<const char*>(data.data() + ref.first_granule + 2),
                                ref.length_in_bytes);
    }
    scratch.resize(ref.length_in_bytes);
    ReadVarLenInto(ref, blobs, reinterpret_cast<uint8_t*>(scratch.data()), scratch.size());
    return scratch;
}

PageOffset Page::InsertRowWbin(const TableSchema& schema, std::span<const uint8_t> wbin, BlobStore& blobs) noexcept {
    // Ultra-fast StaticLayout path for fixed-width tables (zero AST, zero varlen)
    if (schema.static_layout.has_value()) {
        const PageOffset off = AllocFixedSlot();
        if (off == kPageEnd) return kPageEnd;
        schema.static_layout->WriteWbinToPage(wbin.data(), data.data() + off);
        return off;
    }

    // Varlen table: pre-check total granules needed before mutating page
    uint16_t total_granules = 0;
    size_t wpos = schema.null_bitmap_bytes;
    for (ColId i = 0; i < static_cast<ColId>(schema.columns.size()); ++i) {
        const ColumnType t = schema.columns[i].type;
        if (IsVarLenType(t)) {
            uint32_t len = 0;
            std::memcpy(&len, wbin.data() + wpos, sizeof(uint32_t));
            total_granules = static_cast<uint16_t>(total_granules + GranulesNeeded(len));
            wpos += sizeof(uint32_t) + len;
        } else {
            wpos += FixedTypeSize(t);
        }
    }

    if (!CanFitRow(total_granules)) return kPageEnd;

    const PageOffset off = AllocFixedSlot();
    if (off == kPageEnd) return kPageEnd;
    uint8_t* slot = data.data() + off;

    wpos = 0;
    if (schema.null_bitmap_bytes > 0) {
        std::memcpy(slot, wbin.data(), schema.null_bitmap_bytes);
        wpos = schema.null_bitmap_bytes;
    }

    for (ColId i = 0; i < static_cast<ColId>(schema.columns.size()); ++i) {
        const ColumnType t = schema.columns[i].type;
        const uint16_t poff = schema.col_page_offsets[i];
        if (IsVarLenType(t)) {
            uint32_t len = 0;
            std::memcpy(&len, wbin.data() + wpos, sizeof(uint32_t));
            wpos += sizeof(uint32_t);
            auto ref = WriteVarLen(std::span<const uint8_t>(wbin.data() + wpos, len), blobs);
            wpos += len;
            VarLenRef vref = ref.value_or(VarLenRef{0, kPageEnd});
            std::memcpy(slot + poff, &vref, sizeof(VarLenRef));
        } else {
            const uint16_t sz = FixedTypeSize(t);
            std::memcpy(slot + poff, wbin.data() + wpos, sz);
            wpos += sz;
        }
    }

    return off;
}

void Page::DeleteRow(const TableSchema& schema, PageOffset off, BlobStore& blobs) noexcept {
    if (schema.has_varlen) {
        const uint8_t* slot = data.data() + off;
        for (ColId vc : schema.varlen_cols) {
            VarLenRef ref{};
            std::memcpy(&ref, slot + schema.col_page_offsets[vc], sizeof(VarLenRef));
            FreeVarLen(ref, blobs);
        }
    }
    FreeFixedSlot(off);
}

size_t Page::RowWbinByteSize(const TableSchema& schema, PageOffset off, const BlobStore& blobs) const noexcept {
    if (schema.static_layout.has_value()) {
        return schema.static_layout->wbin_size;
    }
    const uint8_t* slot = data.data() + off;
    size_t total = schema.null_bitmap_bytes;
    for (ColId i = 0; i < static_cast<ColId>(schema.columns.size()); ++i) {
        const ColumnType t = schema.columns[i].type;
        if (IsVarLenType(t)) {
            VarLenRef ref{};
            std::memcpy(&ref, slot + schema.col_page_offsets[i], sizeof(VarLenRef));
            total += sizeof(uint32_t) + VarLenByteSize(ref, blobs);
        } else {
            total += FixedTypeSize(t);
        }
    }
    return total;
}

void Page::ReadRowWbinAppend(const TableSchema& schema, PageOffset off, const BlobStore& blobs,
                             std::vector<uint8_t>& out) const {
    if (schema.static_layout.has_value()) {
        const size_t wlen = schema.static_layout->wbin_size;
        const size_t old = out.size();
        out.resize(old + wlen);
        schema.static_layout->ReadPageToWbin(data.data() + off, out.data() + old);
        return;
    }

    const size_t wlen = RowWbinByteSize(schema, off, blobs);
    const size_t old = out.size();
    out.resize(old + wlen);
    ReadRowWbinInto(schema, off, blobs, out.data() + old, wlen);
}

size_t Page::ReadRowWbinInto(const TableSchema& schema, PageOffset off, const BlobStore& blobs,
                             uint8_t* dst, size_t cap) const noexcept {
    if (schema.static_layout.has_value()) {
        const size_t wlen = schema.static_layout->wbin_size;
        if (wlen > cap) return 0;
        schema.static_layout->ReadPageToWbin(data.data() + off, dst);
        return wlen;
    }

    const uint8_t* slot = data.data() + off;
    size_t pos = 0;
    if (schema.null_bitmap_bytes > 0) {
        if (schema.null_bitmap_bytes > cap) return 0;
        std::memcpy(dst, slot, schema.null_bitmap_bytes);
        pos = schema.null_bitmap_bytes;
    }

    for (ColId i = 0; i < static_cast<ColId>(schema.columns.size()); ++i) {
        const ColumnType t = schema.columns[i].type;
        const uint16_t poff = schema.col_page_offsets[i];
        if (IsVarLenType(t)) {
            VarLenRef ref{};
            std::memcpy(&ref, slot + poff, sizeof(VarLenRef));
            const size_t vlen = VarLenByteSize(ref, blobs);
            if (pos + sizeof(uint32_t) + vlen > cap) return 0;
            const uint32_t vlen32 = static_cast<uint32_t>(vlen);
            std::memcpy(dst + pos, &vlen32, sizeof(uint32_t));
            pos += sizeof(uint32_t);
            if (vlen > 0) {
                ReadVarLenInto(ref, blobs, dst + pos, vlen);
                pos += vlen;
            }
        } else {
            const uint16_t sz = FixedTypeSize(t);
            if (pos + sz > cap) return 0;
            std::memcpy(dst + pos, slot + poff, sz);
            pos += sz;
        }
    }
    return pos;
}

KeyView Page::ExtractKey(const TableSchema& schema, PageOffset off, ColId col,
                         const BlobStore& blobs, std::string& scratch) const {
    const ColumnType t = schema.columns[col].type;
    if (schema.has_nullable && schema.null_bitmap_bytes > 0) {
        const uint8_t* slot = data.data() + off;
        if ((slot[col >> 3] & static_cast<uint8_t>(1U << (col & 7))) != 0) {
            return KeyView::Null(t);
        }
    }
    const uint8_t* p = data.data() + off + schema.col_page_offsets[col];
    switch (t) {
        case ColumnType::Bool:   return KeyView::FromBool(*p != 0);
        case ColumnType::I32:    { int32_t v;  std::memcpy(&v, p, 4); return KeyView::FromI32(v); }
        case ColumnType::I64:    { int64_t v;  std::memcpy(&v, p, 8); return KeyView::FromI64(v); }
        case ColumnType::U32:    { uint32_t v; std::memcpy(&v, p, 4); return KeyView::FromU32(v); }
        case ColumnType::U64:    { uint64_t v; std::memcpy(&v, p, 8); return KeyView::FromU64(v); }
        case ColumnType::F32:    { float v;    std::memcpy(&v, p, 4); return KeyView::FromF32(v); }
        case ColumnType::F64:    { double v;   std::memcpy(&v, p, 8); return KeyView::FromF64(v); }
        case ColumnType::String: {
            VarLenRef ref{};
            std::memcpy(&ref, p, sizeof(VarLenRef));
            return KeyView::FromString(ReadVarLenView(ref, blobs, scratch));
        }
        case ColumnType::Bytes: {
            VarLenRef ref{};
            std::memcpy(&ref, p, sizeof(VarLenRef));
            return KeyView::FromBytes(ReadVarLenView(ref, blobs, scratch));
        }
    }
    return {};
}

Sha256Digest Page::ContentHash() noexcept {
    if (header.has_hash) {
        return header.unmodified_hash;
    }
    // Hash header metadata (first 16 bytes) + full 65472-byte data payload
    // Note: copy header fields + data into a contiguous view or hash cleanly.
    // To avoid allocating a 64 KiB buffer, temporarily zero hash fields inside header and hash the whole 64 KiB page!
    header.has_hash = 0;
    header.reserved = 0;
    header.unmodified_hash.fill(0);
    std::memset(header.pad, 0, sizeof(header.pad));

    const Sha256Digest digest = Sha256Raw(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&header), kPageSize));
    header.unmodified_hash = digest;
    header.has_hash = 1;
    return digest;
}

void Page::SerializeTo(std::vector<uint8_t>& out) const {
    // Store exact 64 KiB raw page + present_bits word count + present_bits
    const size_t bits_bytes = present_bits.size() * sizeof(uint64_t);
    const size_t total = kPageSize + sizeof(uint32_t) + bits_bytes;
    const size_t old = out.size();
    out.resize(old + total);
    uint8_t* p = out.data() + old;
    std::memcpy(p, &header, kHeaderSize);
    std::memcpy(p + kHeaderSize, data.data(), kDataSize);
    const uint32_t words = static_cast<uint32_t>(present_bits.size());
    std::memcpy(p + kPageSize, &words, sizeof(uint32_t));
    if (bits_bytes > 0) {
        std::memcpy(p + kPageSize + sizeof(uint32_t), present_bits.data(), bits_bytes);
    }
}

bool Page::DeserializeFrom(std::span<const uint8_t> bytes, Page& out_page) {
    if (bytes.size() < kPageSize + sizeof(uint32_t)) return false;
    std::memcpy(&out_page.header, bytes.data(), kHeaderSize);
    std::memcpy(out_page.data.data(), bytes.data() + kHeaderSize, kDataSize);
    uint32_t words = 0;
    std::memcpy(&words, bytes.data() + kPageSize, sizeof(uint32_t));
    const size_t bits_bytes = static_cast<size_t>(words) * sizeof(uint64_t);
    if (bytes.size() != kPageSize + sizeof(uint32_t) + bits_bytes) return false;
    out_page.present_bits.resize(words);
    if (bits_bytes > 0) {
        std::memcpy(out_page.present_bits.data(), bytes.data() + kPageSize + sizeof(uint32_t), bits_bytes);
    }
    return true;
}

} // namespace database
