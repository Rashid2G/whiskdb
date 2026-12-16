#include "store/wbin.hpp"

#include <cstring>

namespace database {

Result<size_t> ValidateWbinRow(const TableSchema& schema, std::span<const uint8_t> buf) noexcept {
    if (schema.static_layout.has_value()) {
        const size_t expected = schema.static_layout->wbin_size;
        if (buf.size() < expected) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "WBIN row truncated: got {} bytes, need {}",
                              buf.size(), expected);
        }
        return expected;
    }

    WbinReader r(buf);
    if (schema.null_bitmap_bytes > 0) {
        if (!r.Skip(schema.null_bitmap_bytes)) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "WBIN row missing null bitmap");
        }
    }

    for (ColId i = 0; i < static_cast<ColId>(schema.columns.size()); ++i) {
        const ColumnType t = schema.columns[i].type;
        if (IsVarLenType(t)) {
            uint32_t len = 0;
            if (!r.ReadU32(len) || !r.Skip(len)) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "WBIN row truncated at varlen col {}", i);
            }
        } else {
            if (!r.Skip(FixedTypeSize(t))) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "WBIN row truncated at fixed col {}", i);
            }
        }
    }
    return r.Offset();
}

Result<KeyView> DecodeWbinKey(ColumnType type, std::span<const uint8_t> key_bytes) noexcept {
    WbinReader r(key_bytes);
    switch (type) {
        case ColumnType::Bool: {
            bool v = false;
            if (!r.ReadBool(v)) return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid Bool key");
            return KeyView::FromBool(v);
        }
        case ColumnType::I32: {
            int32_t v = 0;
            if (!r.ReadI32(v)) return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid I32 key");
            return KeyView::FromI32(v);
        }
        case ColumnType::I64: {
            int64_t v = 0;
            if (!r.ReadI64(v)) return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid I64 key");
            return KeyView::FromI64(v);
        }
        case ColumnType::U32: {
            uint32_t v = 0;
            if (!r.ReadU32(v)) return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid U32 key");
            return KeyView::FromU32(v);
        }
        case ColumnType::U64: {
            uint64_t v = 0;
            if (!r.ReadU64(v)) return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid U64 key");
            return KeyView::FromU64(v);
        }
        case ColumnType::F32: {
            float v = 0;
            if (!r.ReadF32(v)) return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid F32 key");
            return KeyView::FromF32(v);
        }
        case ColumnType::F64: {
            double v = 0;
            if (!r.ReadF64(v)) return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid F64 key");
            return KeyView::FromF64(v);
        }
        case ColumnType::String: {
            std::string_view sv;
            if (!r.ReadStringView(sv)) return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid String key");
            return KeyView::FromString(sv);
        }
        case ColumnType::Bytes: {
            std::string_view sv;
            if (!r.ReadStringView(sv)) return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid Bytes key");
            return KeyView::FromBytes(sv);
        }
    }
    return MAKE_ERROR(ErrorCode::InvalidArgument, "Unknown ColumnType in key");
}

void EncodeWbinKey(const KeyView& key, std::vector<uint8_t>& out) {
    WbinWriter w(out);
    switch (key.type) {
        case ColumnType::Bool:   w.WriteBool(key.scalar.b); break;
        case ColumnType::I32:    w.WriteI32(key.scalar.i32); break;
        case ColumnType::I64:    w.WriteI64(key.scalar.i64); break;
        case ColumnType::U32:    w.WriteU32(key.scalar.u32); break;
        case ColumnType::U64:    w.WriteU64(key.scalar.u64); break;
        case ColumnType::F32:    w.WriteF32(key.scalar.f32); break;
        case ColumnType::F64:    w.WriteF64(key.scalar.f64); break;
        case ColumnType::String:
        case ColumnType::Bytes:  w.WriteString(key.bytes); break;
    }
}

KeyView ExtractKeyFromWbin(const TableSchema& schema, ColId col, std::span<const uint8_t> row_bytes) noexcept {
    const ColumnType t = schema.columns[col].type;
    if (schema.has_nullable && schema.null_bitmap_bytes > 0 &&
        static_cast<size_t>(col >> 3) < row_bytes.size()) {
        if ((row_bytes[col >> 3] & static_cast<uint8_t>(1U << (col & 7))) != 0) {
            return KeyView::Null(t);
        }
    }
    size_t off = 0;

    if (!schema.has_varlen) {
        off = schema.col_wbin_offsets[col];
    } else {
        off = schema.null_bitmap_bytes;
        for (ColId i = 0; i < col; ++i) {
            if (IsVarLenType(schema.columns[i].type)) {
                uint32_t len = 0;
                std::memcpy(&len, row_bytes.data() + off, sizeof(uint32_t));
                off += sizeof(uint32_t) + len;
            } else {
                off += FixedTypeSize(schema.columns[i].type);
            }
        }
    }

    const uint8_t* p = row_bytes.data() + off;
    switch (t) {
        case ColumnType::Bool:   return KeyView::FromBool(*p != 0);
        case ColumnType::I32:    { int32_t v;  std::memcpy(&v, p, 4); return KeyView::FromI32(v); }
        case ColumnType::I64:    { int64_t v;  std::memcpy(&v, p, 8); return KeyView::FromI64(v); }
        case ColumnType::U32:    { uint32_t v; std::memcpy(&v, p, 4); return KeyView::FromU32(v); }
        case ColumnType::U64:    { uint64_t v; std::memcpy(&v, p, 8); return KeyView::FromU64(v); }
        case ColumnType::F32:    { float v;    std::memcpy(&v, p, 4); return KeyView::FromF32(v); }
        case ColumnType::F64:    { double v;   std::memcpy(&v, p, 8); return KeyView::FromF64(v); }
        case ColumnType::String: {
            uint32_t len = 0;
            std::memcpy(&len, p, 4);
            return KeyView::FromString(std::string_view(reinterpret_cast<const char*>(p + 4), len));
        }
        case ColumnType::Bytes: {
            uint32_t len = 0;
            std::memcpy(&len, p, 4);
            return KeyView::FromBytes(std::string_view(reinterpret_cast<const char*>(p + 4), len));
        }
    }
    return {};
}

Result<std::vector<uint8_t>> EncodeRowValuesToWbin(const TableSchema& schema, std::span<const Value> values) {
    if (values.size() != schema.columns.size()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Column count mismatch: got {}, expected {}",
                          values.size(), schema.columns.size());
    }

    std::vector<uint8_t> out;
    if (schema.static_layout) out.reserve(schema.static_layout->wbin_size);

    if (schema.null_bitmap_bytes > 0) {
        out.resize(schema.null_bitmap_bytes, 0);
        for (ColId i = 0; i < static_cast<ColId>(values.size()); ++i) {
            if (std::holds_alternative<std::monostate>(values[i])) {
                if (!schema.columns[i].nullable) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument, "Column '{}' is not nullable",
                                      schema.columns[i].name);
                }
                out[i >> 3] |= static_cast<uint8_t>(1U << (i & 7));
            }
        }
    }

    WbinWriter w(out);
    for (ColId i = 0; i < static_cast<ColId>(values.size()); ++i) {
        const auto& val = values[i];
        const ColumnType t = schema.columns[i].type;
        if (std::holds_alternative<std::monostate>(val)) {
            if (!schema.columns[i].nullable) {
                return MAKE_ERROR(ErrorCode::InvalidArgument, "Column '{}' is not nullable",
                                  schema.columns[i].name);
            }
            if (IsVarLenType(t)) {
                w.WriteU32(0);
            } else {
                const uint16_t sz = FixedTypeSize(t);
                const size_t old = out.size();
                out.resize(old + sz, 0);
            }
            continue;
        }

        switch (t) {
            case ColumnType::Bool:
                if (auto* b = std::get_if<bool>(&val)) w.WriteBool(*b);
                else if (auto* iv = std::get_if<int64_t>(&val)) w.WriteBool(*iv != 0);
                else return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for Bool column '{}'", schema.columns[i].name);
                break;
            case ColumnType::I32:
                if (auto* v = std::get_if<int32_t>(&val)) w.WriteI32(*v);
                else if (auto* iv = std::get_if<int64_t>(&val)) w.WriteI32(static_cast<int32_t>(*iv));
                else return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for I32 column '{}'", schema.columns[i].name);
                break;
            case ColumnType::I64:
                if (auto* v = std::get_if<int64_t>(&val)) w.WriteI64(*v);
                else if (auto* v32 = std::get_if<int32_t>(&val)) w.WriteI64(*v32);
                else return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for I64 column '{}'", schema.columns[i].name);
                break;
            case ColumnType::U32:
                if (auto* v = std::get_if<uint32_t>(&val)) w.WriteU32(*v);
                else if (auto* uv = std::get_if<uint64_t>(&val)) w.WriteU32(static_cast<uint32_t>(*uv));
                else if (auto* iv = std::get_if<int64_t>(&val)) w.WriteU32(static_cast<uint32_t>(*iv));
                else return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for U32 column '{}'", schema.columns[i].name);
                break;
            case ColumnType::U64:
                if (auto* v = std::get_if<uint64_t>(&val)) w.WriteU64(*v);
                else if (auto* v32 = std::get_if<uint32_t>(&val)) w.WriteU64(*v32);
                else if (auto* iv = std::get_if<int64_t>(&val)) w.WriteU64(static_cast<uint64_t>(*iv));
                else return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for U64 column '{}'", schema.columns[i].name);
                break;
            case ColumnType::F32:
                if (auto* v = std::get_if<float>(&val)) w.WriteF32(*v);
                else if (auto* d = std::get_if<double>(&val)) w.WriteF32(static_cast<float>(*d));
                else return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for F32 column '{}'", schema.columns[i].name);
                break;
            case ColumnType::F64:
                if (auto* v = std::get_if<double>(&val)) w.WriteF64(*v);
                else if (auto* f = std::get_if<float>(&val)) w.WriteF64(static_cast<double>(*f));
                else return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for F64 column '{}'", schema.columns[i].name);
                break;
            case ColumnType::String:
                if (auto* s = std::get_if<std::string>(&val)) w.WriteString(*s);
                else return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for String column '{}'", schema.columns[i].name);
                break;
            case ColumnType::Bytes:
                if (auto* b = std::get_if<Blob>(&val)) w.WriteBytes(*b);
                else return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for Bytes column '{}'", schema.columns[i].name);
                break;
        }
    }

    return out;
}

Result<std::vector<Value>> DecodeWbinRowToValues(const TableSchema& schema, std::span<const uint8_t> row_bytes) {
    WbinReader r(row_bytes);
    const uint8_t* null_bitmap = nullptr;
    if (schema.null_bitmap_bytes > 0) {
        if (row_bytes.size() < schema.null_bitmap_bytes) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated null bitmap");
        }
        null_bitmap = row_bytes.data();
        r.Skip(schema.null_bitmap_bytes);
    }

    std::vector<Value> out;
    out.reserve(schema.columns.size());

    for (ColId i = 0; i < static_cast<ColId>(schema.columns.size()); ++i) {
        const bool is_null = (null_bitmap != nullptr) && ((null_bitmap[i >> 3] & (1U << (i & 7))) != 0);
        const ColumnType t = schema.columns[i].type;
        if (is_null) {
            if (IsVarLenType(t)) {
                uint32_t len = 0;
                if (!r.ReadU32(len) || !r.Skip(len)) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated null varlen");
            } else {
                if (!r.Skip(FixedTypeSize(t))) return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated null fixed");
            }
            out.emplace_back(std::monostate{});
            continue;
        }

        switch (t) {
            case ColumnType::Bool: { bool v; if (!r.ReadBool(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad Bool"); out.emplace_back(v); break; }
            case ColumnType::I32:  { int32_t v; if (!r.ReadI32(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad I32"); out.emplace_back(v); break; }
            case ColumnType::I64:  { int64_t v; if (!r.ReadI64(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad I64"); out.emplace_back(v); break; }
            case ColumnType::U32:  { uint32_t v; if (!r.ReadU32(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad U32"); out.emplace_back(v); break; }
            case ColumnType::U64:  { uint64_t v; if (!r.ReadU64(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad U64"); out.emplace_back(v); break; }
            case ColumnType::F32:  { float v; if (!r.ReadF32(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad F32"); out.emplace_back(v); break; }
            case ColumnType::F64:  { double v; if (!r.ReadF64(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad F64"); out.emplace_back(v); break; }
            case ColumnType::String: {
                std::string_view sv;
                if (!r.ReadStringView(sv)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad String");
                out.emplace_back(std::string(sv));
                break;
            }
            case ColumnType::Bytes: {
                std::span<const uint8_t> sp;
                if (!r.ReadBytesSpan(sp)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad Bytes");
                out.emplace_back(Blob(sp.begin(), sp.end()));
                break;
            }
        }
    }

    return out;
}

} // namespace database
