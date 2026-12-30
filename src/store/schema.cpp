#include "store/schema.hpp"
#include "store/wbin.hpp"

#include <algorithm>
#include <unordered_set>

namespace database {

namespace {

uint16_t AlignUp(uint16_t v, uint16_t align) noexcept {
    if (align <= 1) return v;
    return static_cast<uint16_t>((v + align - 1) & ~(align - 1));
}

} // namespace

Result<TableSchema> TableSchema::Build(TableId id,
                                       std::string name,
                                       std::vector<ColumnDef> columns,
                                       std::vector<IndexDef> indexes) {
    if (name.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Table name cannot be empty");
    }
    if (columns.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Table '{}' must have at least one column", name);
    }

    TableSchema s;
    s.id = id;
    s.name = std::move(name);
    s.columns = std::move(columns);
    s.indexes = std::move(indexes);

    std::unordered_set<std::string_view> seen_cols;
    for (ColId i = 0; i < static_cast<ColId>(s.columns.size()); ++i) {
        const auto& c = s.columns[i];
        if (c.name.empty()) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Column {} name cannot be empty", i);
        }
        if (!seen_cols.insert(c.name).second) {
            return MAKE_ERROR(ErrorCode::AlreadyExists, "Duplicate column '{}' in table '{}'", c.name, s.name);
        }
        if (c.nullable) s.has_nullable = true;
        if (IsVarLenType(c.type)) {
            s.has_varlen = true;
            s.varlen_cols.push_back(i);
        }
        if (c.primary_key) {
            if (s.primary_key_col.has_value()) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Multiple primary key columns in table '{}'", s.name);
            }
            if (c.nullable) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Primary key column '{}' cannot be nullable", c.name);
            }
            s.primary_key_col = i;
        }
        if (c.auto_inc) {
            if (s.auto_inc_col.has_value()) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Multiple auto_inc columns in table '{}'", s.name);
            }
            if (c.type != ColumnType::U64 && c.type != ColumnType::I64 &&
                c.type != ColumnType::U32 && c.type != ColumnType::I32) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "auto_inc column '{}' must be an integer type", c.name);
            }
            s.auto_inc_col = i;
        }
    }

    // Compute null bitmap & column offsets in page slot.
    // For fixed-width tables (!has_varlen), pack columns tightly at exact WBIN offsets
    // (all reads/writes use alignment-safe memcpy) so every fixed-width table gets is_identity=true
    // and contiguous 1-memcpy bulk scans!
    s.null_bitmap_bytes = s.has_nullable ? static_cast<uint16_t>((s.columns.size() + 7) / 8) : 0;
    s.col_page_offsets.resize(s.columns.size());
    s.col_wbin_offsets.resize(s.columns.size(), 0);

    uint16_t page_off = s.null_bitmap_bytes;
    uint16_t wbin_off = s.null_bitmap_bytes;
    uint16_t max_align = 2;

    for (ColId i = 0; i < static_cast<ColId>(s.columns.size()); ++i) {
        const ColumnType t = s.columns[i].type;
        const uint16_t sz = FixedTypeSize(t);
        if (!s.has_varlen) {
            s.col_page_offsets[i] = wbin_off;
            s.col_wbin_offsets[i] = wbin_off;
            wbin_off = static_cast<uint16_t>(wbin_off + sz);
            page_off = wbin_off;
        } else {
            const uint16_t align = FixedTypeAlign(t);
            max_align = std::max(max_align, align);
            page_off = AlignUp(page_off, align);
            s.col_page_offsets[i] = page_off;
            page_off = static_cast<uint16_t>(page_off + sz);
        }
    }

    if (!s.has_varlen) {
        s.row_align = 1;
        s.fixed_row_size = std::max<uint16_t>(page_off, sizeof(uint16_t));
    } else {
        s.row_align = max_align;
        s.fixed_row_size = AlignUp(std::max<uint16_t>(page_off, sizeof(uint16_t)), max_align);
    }

    // Build StaticLayout fast-path when table has no varlen columns
    if (!s.has_varlen) {
        StaticLayout layout{};
        layout.wbin_size = wbin_off;
        layout.page_row_size = s.fixed_row_size;

        std::vector<StaticLayout::Span> spans;
        if (s.null_bitmap_bytes > 0) {
            spans.push_back(StaticLayout::Span{0, 0, s.null_bitmap_bytes});
        }
        for (ColId i = 0; i < static_cast<ColId>(s.columns.size()); ++i) {
            const uint16_t wo = s.col_wbin_offsets[i];
            const uint16_t po = s.col_page_offsets[i];
            const uint16_t len = FixedTypeSize(s.columns[i].type);
            if (!spans.empty() &&
                spans.back().wbin_off + spans.back().len == wo &&
                spans.back().page_off + spans.back().len == po) {
                spans.back().len = static_cast<uint16_t>(spans.back().len + len);
            } else {
                spans.push_back(StaticLayout::Span{wo, po, len});
            }
        }

        layout.span_count = static_cast<uint16_t>(spans.size());
        layout.is_identity = (spans.size() == 1 && spans[0].wbin_off == 0 &&
                              spans[0].page_off == 0 && spans[0].len == layout.wbin_size);
        if (spans.size() <= StaticLayout::kInlineSpans) {
            for (size_t i = 0; i < spans.size(); ++i) {
                layout.inline_spans[i] = spans[i];
            }
        } else {
            layout.overflow_spans = std::move(spans);
        }
        s.static_layout = std::move(layout);
    }

    // Validate indexes & identify primary_key_index if present
    for (const auto& idx : s.indexes) {
        if (idx.col_id >= s.columns.size()) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Index '{}' references out-of-range column {}",
                              idx.name, idx.col_id);
        }
        if (s.primary_key_col && idx.col_id == *s.primary_key_col && IsUniqueIndexKind(idx.kind)) {
            if (!s.primary_key_index.has_value()) {
                s.primary_key_index = idx.id;
            }
        }
    }

    return s;
}

std::optional<ColId> TableSchema::FindColumn(std::string_view col_name) const noexcept {
    for (ColId i = 0; i < static_cast<ColId>(columns.size()); ++i) {
        if (columns[i].name == col_name) return i;
    }
    return std::nullopt;
}

std::optional<size_t> TableSchema::FindIndexSlot(IndexId index_id) const noexcept {
    for (size_t i = 0; i < indexes.size(); ++i) {
        if (indexes[i].id == index_id) return i;
    }
    return std::nullopt;
}

std::optional<size_t> TableSchema::FindIndexSlotByName(std::string_view idx_name) const noexcept {
    for (size_t i = 0; i < indexes.size(); ++i) {
        if (indexes[i].name == idx_name) return i;
    }
    return std::nullopt;
}

void TableSchema::Encode(std::vector<uint8_t>& out) const {
    WbinWriter w(out);
    w.WriteU32(id);
    w.WriteString(name);
    w.WriteU16(static_cast<uint16_t>(columns.size()));
    for (const auto& c : columns) {
        w.WriteString(c.name);
        w.WriteU8(static_cast<uint8_t>(c.type));
        uint8_t flags = 0;
        if (c.nullable)    flags |= 0x01;
        if (c.primary_key) flags |= 0x02;
        if (c.auto_inc)    flags |= 0x04;
        w.WriteU8(flags);
    }
    w.WriteU16(static_cast<uint16_t>(indexes.size()));
    for (const auto& idx : indexes) {
        w.WriteU32(idx.id);
        w.WriteString(idx.name);
        w.WriteU16(idx.col_id);
        w.WriteU8(static_cast<uint8_t>(idx.kind));
    }
}

Result<TableSchema> TableSchema::Decode(std::span<const uint8_t> bytes, size_t& offset) {
    WbinReader r(bytes);
    r.SetOffset(offset);

    TableId tid = 0;
    std::string_view tname;
    uint16_t col_count = 0;
    if (!r.ReadU32(tid) || !r.ReadStringView(tname) || !r.ReadU16(col_count)) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated TableSchema header");
    }

    constexpr size_t kMinColDefBytes = 6; // u32 name_len + u8 type + u8 flags
    if (static_cast<size_t>(col_count) > r.Remaining() / kMinColDefBytes) {
        return MAKE_ERROR(ErrorCode::CorruptedData,
                          "Column count {} exceeds remaining bytes {} in TableSchema",
                          col_count, r.Remaining());
    }
    std::vector<ColumnDef> cols;
    cols.reserve(col_count);
    for (uint16_t i = 0; i < col_count; ++i) {
        std::string_view cname;
        uint8_t type_u8 = 0;
        uint8_t flags = 0;
        if (!r.ReadStringView(cname) || !r.ReadU8(type_u8) || !r.ReadU8(flags)) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated ColumnDef in TableSchema");
        }
        if (type_u8 < static_cast<uint8_t>(ColumnType::Bool) ||
            type_u8 > static_cast<uint8_t>(ColumnType::Bytes)) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "Invalid ColumnType {}", type_u8);
        }
        cols.push_back(ColumnDef{
            .name = std::string(cname),
            .type = static_cast<ColumnType>(type_u8),
            .nullable = (flags & 0x01) != 0,
            .primary_key = (flags & 0x02) != 0,
            .auto_inc = (flags & 0x04) != 0,
        });
    }

    uint16_t idx_count = 0;
    if (!r.ReadU16(idx_count)) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated index count in TableSchema");
    }
    constexpr size_t kMinIndexDefBytes = 11; // u32 id + u32 name_len + u16 col_id + u8 kind
    if (static_cast<size_t>(idx_count) > r.Remaining() / kMinIndexDefBytes) {
        return MAKE_ERROR(ErrorCode::CorruptedData,
                          "Index count {} exceeds remaining bytes {} in TableSchema",
                          idx_count, r.Remaining());
    }
    std::vector<IndexDef> idxs;
    idxs.reserve(idx_count);
    for (uint16_t i = 0; i < idx_count; ++i) {
        IndexId iid = 0;
        std::string_view iname;
        ColId cid = 0;
        uint8_t kind_u8 = 0;
        if (!r.ReadU32(iid) || !r.ReadStringView(iname) || !r.ReadU16(cid) || !r.ReadU8(kind_u8)) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated IndexDef in TableSchema");
        }
        idxs.push_back(IndexDef{
            .id = iid,
            .name = std::string(iname),
            .col_id = cid,
            .kind = static_cast<IndexKind>(kind_u8),
        });
    }

    offset = r.Offset();
    return TableSchema::Build(tid, std::string(tname), std::move(cols), std::move(idxs));
}

} // namespace database
