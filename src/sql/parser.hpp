#ifndef WHISKDB_SQL_PARSER_HPP
#define WHISKDB_SQL_PARSER_HPP

#include "ast.hpp"
#include "errors.hpp"
#include "lexer.hpp"

#include <string_view>
#include <vector>

namespace database::sql {

/// Parses one or more semicolon-separated SQL statements.
Result<std::vector<Statement>> ParseSql(std::string_view sql);

} // namespace database::sql

#endif // WHISKDB_SQL_PARSER_HPP
