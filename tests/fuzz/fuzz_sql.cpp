#include <cstddef>
#include <cstdint>

#ifndef WHISKDB_DISABLE_SQL

#include "sql/sql_frontend.hpp"
#include "store/datastore.hpp"
#include "store/types.hpp"
#include "store/wbin.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr size_t kMaxSqlInputBytes = 16384;

void SeedDatastore(database::Datastore& db) {
    auto users_res = db.CreateTable(
        "users",
        {
            database::ColumnDef{"id", database::ColumnType::U64, false, true, false},
            database::ColumnDef{"name", database::ColumnType::String, false, false, false},
            database::ColumnDef{"score", database::ColumnType::I64, true, false, false},
            database::ColumnDef{"active", database::ColumnType::Bool, false, false, false},
        });
    if (users_res) {
        const database::Table* tbl = db.GetTable(*users_res);
        if (tbl != nullptr) {
            const std::vector<database::Value> row1 = {
                uint64_t{1}, std::string{"alice"}, int64_t{100}, true};
            const std::vector<database::Value> row2 = {
                uint64_t{2}, std::string{"bob"}, std::monostate{}, false};
            if (auto w1 = database::EncodeRowValuesToWbin(tbl->Schema(), row1)) {
                (void)db.InsertRow(*users_res, *w1);
            }
            if (auto w2 = database::EncodeRowValuesToWbin(tbl->Schema(), row2)) {
                (void)db.InsertRow(*users_res, *w2);
            }
        }
    }

    auto items_res = db.CreateTable(
        "items",
        {
            database::ColumnDef{"id", database::ColumnType::U64, false, true, false},
            database::ColumnDef{"user_id", database::ColumnType::U64, false, false, false},
            database::ColumnDef{"price", database::ColumnType::F64, false, false, false},
            database::ColumnDef{"tag", database::ColumnType::String, true, false, false},
        });
    if (items_res) {
        const database::Table* tbl = db.GetTable(*items_res);
        if (tbl != nullptr) {
            const std::vector<database::Value> row = {
                uint64_t{10}, uint64_t{1}, 19.99, std::string{"widget"}};
            if (auto w = database::EncodeRowValuesToWbin(tbl->Schema(), row)) {
                (void)db.InsertRow(*items_res, *w);
            }
        }
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0 || size > kMaxSqlInputBytes) {
        return 0;
    }

    database::Datastore db;
    SeedDatastore(db);

    const std::string_view sql(reinterpret_cast<const char*>(data), size);
    const database::SqlExecuteOptions opts{
        .allow_drop_table = true,
        .allow_admin_ddl = true,
        .module_hooks = nullptr,
    };

    auto res = database::SqlFrontend::Execute(db, sql, opts);
    if (res) {
        std::vector<uint8_t> encoded;
        res->Encode(encoded);
        auto decoded = database::SqlResult::Decode(encoded);
        (void)decoded;
    }

    return 0;
}

#else

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* /*data*/, size_t /*size*/) {
    return 0;
}

#endif // WHISKDB_DISABLE_SQL
