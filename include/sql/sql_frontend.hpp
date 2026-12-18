#ifndef WHISKDB_SQL_SQL_FRONTEND_HPP
#define WHISKDB_SQL_SQL_FRONTEND_HPP

#include "errors.hpp"
#include "store/datastore.hpp"
#include "store/types.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace database {

enum class SqlResultKind : uint8_t {
    Rows = 0,
    Affected = 1,
    Message = 2,
};

struct SqlColumn {
    std::string name;
    ColumnType type{ColumnType::String};
};

struct SqlResult {
    SqlResultKind kind{SqlResultKind::Message};
    uint64_t affected_rows{0};
    std::string message;
    std::vector<SqlColumn> columns;
    std::vector<std::vector<Value>> rows; // std::monostate = SQL NULL
    bool mutated{false};

    void Encode(std::vector<uint8_t>& out) const;
    static Result<SqlResult> Decode(std::span<const uint8_t> bytes);
};

struct SqlExecuteOptions {
    bool allow_drop_table{true};
    bool allow_admin_ddl{true};
};

class SqlFrontend {
public:
    static Result<SqlResult> Execute(Datastore& db,
                                     std::string_view sql,
                                     SqlExecuteOptions opts = {});
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_SQL_SQL_FRONTEND_HPP
