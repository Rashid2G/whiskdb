#ifndef WHISKDB_CLIENT_TABLE_FORMAT_HPP
#define WHISKDB_CLIENT_TABLE_FORMAT_HPP

#include "store/schema.hpp"
#include "store/types.hpp"

#ifndef WHISKDB_DISABLE_SQL
#include "sql/sql_frontend.hpp"
#endif

#include <string>
#include <vector>

namespace database {

/// Formats decoded table rows as a clean ASCII table.
std::string FormatTableRows(const TableSchema& schema, const std::vector<std::vector<Value>>& rows);

/// Formats a single Value as text.
std::string FormatValue(const Value& v);

#ifndef WHISKDB_DISABLE_SQL
/// Formats a SqlResult as an aligned ASCII box table, affected-row summary, or message.
std::string FormatSqlResult(const SqlResult& result);

/// Formats a SqlResult as properly escaped RFC 8259 JSON.
std::string FormatSqlResultJson(const SqlResult& result);
#endif

} // namespace database

#endif // WHISKDB_CLIENT_TABLE_FORMAT_HPP
