#ifndef WHISKDB_STORE_SCHEMA_HPP
#define WHISKDB_STORE_SCHEMA_HPP

#include "errors.hpp"
#include "store/types.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace database {

/**
 * @brief Precomputed zero-AST memcpy schedule for fixed-size tables (SpacetimeDB StaticLayout).
 *
 * Copies directly between packed WBIN bytes and aligned 64 KiB page slots without per-column branching.
 */
struct StaticLayout {
    struct Span {
        uint16_t wbin_off{0};
        uint16_t page_off{0};
        uint16_t len{0};
    };

    static constexpr size_t kInlineSpans = 4;

    uint16_t wbin_size{0};
    uint16_t page_row_size{0};
    bool is_identity{false}; // true => single memcpy of wbin_size bytes at offset 0
    uint16_t span_count{0};
    std::array<Span, kInlineSpans> inline_spans{};
    std::vector<Span> overflow_spans{};

    void WriteWbinToPage(const uint8_t* wbin, uint8_t* page_slot) const noexcept {
        if (is_identity) {
            std::memcpy(page_slot, wbin, wbin_size);
            return;
        }
        const Span* spans = (span_count <= kInlineSpans) ? inline_spans.data() : overflow_spans.data();
        for (uint16_t i = 0; i < span_count; ++i) {
            std::memcpy(page_slot + spans[i].page_off, wbin + spans[i].wbin_off, spans[i].len);
        }
    }

    void ReadPageToWbin(const uint8_t* page_slot, uint8_t* wbin) const noexcept {
        if (is_identity) {
            std::memcpy(wbin, page_slot, wbin_size);
            return;
        }
        const Span* spans = (span_count <= kInlineSpans) ? inline_spans.data() : overflow_spans.data();
        for (uint16_t i = 0; i < span_count; ++i) {
            std::memcpy(wbin + spans[i].wbin_off, page_slot + spans[i].page_off, spans[i].len);
        }
    }
};

/**
 * @brief Immutable compiled layout and metadata for a WhiskDB table.
 */
struct TableSchema {
    TableId id{kInvalidTableId};
    std::string name;
    std::vector<ColumnDef> columns;
    std::vector<IndexDef> indexes;

    // Precomputed layout metadata
    std::vector<uint16_t> col_page_offsets; // offset of each column's fixed part inside a page row slot
    std::vector<uint16_t> col_wbin_offsets; // valid when !has_varlen
    std::vector<ColId> varlen_cols;
    uint16_t null_bitmap_bytes{0};
    uint16_t fixed_row_size{0};             // >= 2 bytes (for intrusive freelist), aligned to row_align
    uint16_t row_align{1};
    bool has_varlen{false};
    bool has_nullable{false};

    std::optional<ColId> primary_key_col;
    std::optional<IndexId> primary_key_index;
    std::optional<ColId> auto_inc_col;

    std::optional<StaticLayout> static_layout;

    /// Builds and validates a TableSchema from column and index definitions.
    static Result<TableSchema> Build(TableId id,
                                     std::string name,
                                     std::vector<ColumnDef> columns,
                                     std::vector<IndexDef> indexes = {});

    std::optional<ColId> FindColumn(std::string_view col_name) const noexcept;
    std::optional<size_t> FindIndexSlot(IndexId index_id) const noexcept;
    std::optional<size_t> FindIndexSlotByName(std::string_view idx_name) const noexcept;

    /// Binary encoding/decoding for WAL DDL records, snapshots, and ListSchema RPC.
    void Encode(std::vector<uint8_t>& out) const;
    static Result<TableSchema> Decode(std::span<const uint8_t> bytes, size_t& offset);
};

} // namespace database

#endif // WHISKDB_STORE_SCHEMA_HPP
