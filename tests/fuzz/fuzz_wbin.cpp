#include "store/schema.hpp"
#include "store/types.hpp"
#include "store/wbin.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr size_t kMaxWbinInputBytes = 65536;

const std::vector<database::TableSchema>& BuiltinSchemas() {
    static const std::vector<database::TableSchema> schemas = []() {
        std::vector<database::TableSchema> out;

        auto fixed = database::TableSchema::Build(
            0,
            "fixed_table",
            {
                database::ColumnDef{"id", database::ColumnType::U64, false, true, false},
                database::ColumnDef{"flag", database::ColumnType::Bool, false, false, false},
                database::ColumnDef{"i32_v", database::ColumnType::I32, false, false, false},
                database::ColumnDef{"i64_v", database::ColumnType::I64, false, false, false},
                database::ColumnDef{"u32_v", database::ColumnType::U32, false, false, false},
                database::ColumnDef{"f32_v", database::ColumnType::F32, false, false, false},
                database::ColumnDef{"f64_v", database::ColumnType::F64, false, false, false},
            });
        if (fixed) {
            out.push_back(std::move(*fixed));
        }

        auto mixed = database::TableSchema::Build(
            1,
            "mixed_table",
            {
                database::ColumnDef{"id", database::ColumnType::U64, false, true, false},
                database::ColumnDef{"name", database::ColumnType::String, true, false, false},
                database::ColumnDef{"payload", database::ColumnType::Bytes, true, false, false},
                database::ColumnDef{"score", database::ColumnType::I64, true, false, false},
                database::ColumnDef{"active", database::ColumnType::Bool, true, false, false},
            });
        if (mixed) {
            out.push_back(std::move(*mixed));
        }

        return out;
    }();
    return schemas;
}

void FuzzRowWithSchema(const database::TableSchema& schema, std::span<const uint8_t> buf) {
    auto len_res = database::ValidateWbinRow(schema, buf);
    if (!len_res) {
        return;
    }
    if (*len_res > buf.size()) {
        return;
    }

    const std::span<const uint8_t> row_span = buf.subspan(0, *len_res);
    auto vals_res = database::DecodeWbinRowToValues(schema, row_span);
    if (vals_res) {
        auto reencoded = database::EncodeRowValuesToWbin(schema, *vals_res);
        if (reencoded) {
            auto reval = database::ValidateWbinRow(schema, *reencoded);
            (void)reval;
        }
    }

    std::vector<uint8_t> key_buf;
    for (database::ColId c = 0; c < static_cast<database::ColId>(schema.columns.size()); ++c) {
        const database::KeyView kv = database::ExtractKeyFromWbin(schema, c, row_span);
        if (!kv.is_null) {
            key_buf.clear();
            database::EncodeWbinKey(kv, key_buf);
            auto dec_kv = database::DecodeWbinKey(schema.columns[c].type, key_buf);
            (void)dec_kv;
        }
    }
}

void FuzzWbinReaderPrimitives(std::span<const uint8_t> buf) {
    database::WbinReader reader(buf);
    uint8_t u8 = 0;
    bool b = false;
    uint16_t u16 = 0;
    int32_t i32 = 0;
    uint32_t u32 = 0;
    int64_t i64 = 0;
    uint64_t u64 = 0;
    float f32 = 0.0f;
    double f64 = 0.0;
    std::string_view sv;
    std::span<const uint8_t> bytes;

    (void)reader.ReadU8(u8);
    (void)reader.ReadBool(b);
    (void)reader.ReadU16(u16);
    (void)reader.ReadI32(i32);
    (void)reader.ReadU32(u32);
    (void)reader.ReadI64(i64);
    (void)reader.ReadU64(u64);
    (void)reader.ReadF32(f32);
    (void)reader.ReadF64(f64);
    (void)reader.ReadStringView(sv);
    (void)reader.ReadBytesSpan(bytes);
}

void FuzzKeys(std::span<const uint8_t> buf) {
    static constexpr std::array<database::ColumnType, 9> kAllTypes = {
        database::ColumnType::Bool,
        database::ColumnType::I32,
        database::ColumnType::I64,
        database::ColumnType::U32,
        database::ColumnType::U64,
        database::ColumnType::F32,
        database::ColumnType::F64,
        database::ColumnType::String,
        database::ColumnType::Bytes,
    };

    std::vector<uint8_t> encoded;
    for (const database::ColumnType col_type : kAllTypes) {
        auto key_res = database::DecodeWbinKey(col_type, buf);
        if (key_res) {
            encoded.clear();
            database::EncodeWbinKey(*key_res, encoded);
            auto roundtrip = database::DecodeWbinKey(col_type, encoded);
            (void)roundtrip;
        }
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0 || size > kMaxWbinInputBytes) {
        return 0;
    }

    const std::span<const uint8_t> buf(data, size);

    FuzzWbinReaderPrimitives(buf);
    FuzzKeys(buf);

    for (const database::TableSchema& schema : BuiltinSchemas()) {
        FuzzRowWithSchema(schema, buf);
    }

    // Also fuzz TableSchema::Decode and validate any trailing bytes as a row for that schema
    size_t offset = 0;
    auto schema_res = database::TableSchema::Decode(buf, offset);
    if (schema_res) {
        std::vector<uint8_t> enc_schema;
        schema_res->Encode(enc_schema);
        size_t enc_off = 0;
        auto re_schema = database::TableSchema::Decode(enc_schema, enc_off);
        (void)re_schema;

        if (offset < buf.size()) {
            FuzzRowWithSchema(*schema_res, buf.subspan(offset));
        }
    }

    return 0;
}
