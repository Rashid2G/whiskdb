#include "sql/sql_frontend.hpp"

#include "ast.hpp"
#include "eval.hpp"
#include "lexer.hpp"
#include "parser.hpp"
#include "planner.hpp"
#include "store/wbin.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <numeric>
#include <type_traits>
#include <utility>

namespace database {

// =============================================================================
// SqlResult Binary Wire Codec (WbinWriter / WbinReader)
// =============================================================================
namespace {

void WriteCoercedCell(WbinWriter& w, ColumnType col_type, const Value& val) {
    auto to_i64 = [](const Value& v) -> int64_t {
        return std::visit(
            [](const auto& x) -> int64_t {
                using T = std::decay_t<decltype(x)>;
                if constexpr (std::is_same_v<T, bool>) {
                    return x ? 1 : 0;
                } else if constexpr (std::is_same_v<T, int32_t> || std::is_same_v<T, int64_t> ||
                                     std::is_same_v<T, uint32_t> || std::is_same_v<T, uint64_t>) {
                    return static_cast<int64_t>(x);
                } else if constexpr (std::is_same_v<T, float> || std::is_same_v<T, double>) {
                    const double d = static_cast<double>(x);
                    if (!std::isfinite(d)) return 0;
                    if (d < -9223372036854775808.0) return std::numeric_limits<int64_t>::min();
                    if (d >= 9223372036854775808.0) return std::numeric_limits<int64_t>::max();
                    return static_cast<int64_t>(d);
                } else {
                    return 0;
                }
            },
            v);
    };

    auto to_u64 = [](const Value& v) -> uint64_t {
        return std::visit(
            [](const auto& x) -> uint64_t {
                using T = std::decay_t<decltype(x)>;
                if constexpr (std::is_same_v<T, bool>) {
                    return x ? 1ULL : 0ULL;
                } else if constexpr (std::is_same_v<T, int32_t> || std::is_same_v<T, int64_t> ||
                                     std::is_same_v<T, uint32_t> || std::is_same_v<T, uint64_t>) {
                    return static_cast<uint64_t>(x);
                } else if constexpr (std::is_same_v<T, float> || std::is_same_v<T, double>) {
                    const double d = static_cast<double>(x);
                    if (!std::isfinite(d) || d <= 0.0) return 0ULL;
                    if (d >= 18446744073709551616.0) return std::numeric_limits<uint64_t>::max();
                    return static_cast<uint64_t>(d);
                } else {
                    return 0ULL;
                }
            },
            v);
    };

    auto to_f64 = [](const Value& v) -> double {
        return std::visit(
            [](const auto& x) -> double {
                using T = std::decay_t<decltype(x)>;
                if constexpr (std::is_same_v<T, bool>) return x ? 1.0 : 0.0;
                else if constexpr (std::is_same_v<T, int32_t> || std::is_same_v<T, int64_t> ||
                                   std::is_same_v<T, uint32_t> || std::is_same_v<T, uint64_t> ||
                                   std::is_same_v<T, float> || std::is_same_v<T, double>) {
                    return static_cast<double>(x);
                } else {
                    return 0.0;
                }
            },
            v);
    };

    switch (col_type) {
        case ColumnType::Bool:
            if (const auto* b = std::get_if<bool>(&val)) w.WriteBool(*b);
            else w.WriteBool(to_i64(val) != 0);
            break;
        case ColumnType::I32:
            if (const auto* v = std::get_if<int32_t>(&val)) w.WriteI32(*v);
            else w.WriteI32(static_cast<int32_t>(to_i64(val)));
            break;
        case ColumnType::I64:
            if (const auto* v = std::get_if<int64_t>(&val)) w.WriteI64(*v);
            else w.WriteI64(to_i64(val));
            break;
        case ColumnType::U32:
            if (const auto* v = std::get_if<uint32_t>(&val)) w.WriteU32(*v);
            else w.WriteU32(static_cast<uint32_t>(to_u64(val)));
            break;
        case ColumnType::U64:
            if (const auto* v = std::get_if<uint64_t>(&val)) w.WriteU64(*v);
            else w.WriteU64(to_u64(val));
            break;
        case ColumnType::F32:
            if (const auto* v = std::get_if<float>(&val)) w.WriteF32(*v);
            else w.WriteF32(static_cast<float>(to_f64(val)));
            break;
        case ColumnType::F64:
            if (const auto* v = std::get_if<double>(&val)) w.WriteF64(*v);
            else w.WriteF64(to_f64(val));
            break;
        case ColumnType::String:
            if (const auto* s = std::get_if<std::string>(&val)) {
                w.WriteString(*s);
            } else if (const auto* b = std::get_if<Blob>(&val)) {
                w.WriteString(std::string_view(reinterpret_cast<const char*>(b->data()), b->size()));
            } else {
                w.WriteString(sql::FormatValueForSql(val));
            }
            break;
        case ColumnType::Bytes:
            if (const auto* b = std::get_if<Blob>(&val)) {
                w.WriteBytes(*b);
            } else if (const auto* s = std::get_if<std::string>(&val)) {
                w.WriteBytes(std::span<const uint8_t>(
                    reinterpret_cast<const uint8_t*>(s->data()), s->size()));
            } else {
                w.WriteBytes({});
            }
            break;
    }
}

} // namespace

void SqlResult::Encode(std::vector<uint8_t>& out) const {
    WbinWriter w(out);
    w.WriteU8(static_cast<uint8_t>(kind));
    w.WriteU64(affected_rows);
    w.WriteString(message);
    w.WriteU16(static_cast<uint16_t>(columns.size()));
    for (const auto& col : columns) {
        w.WriteString(col.name);
        w.WriteU8(static_cast<uint8_t>(col.type));
    }
    w.WriteU32(static_cast<uint32_t>(rows.size()));
    for (const auto& row : rows) {
        for (size_t c = 0; c < columns.size(); ++c) {
            if (c >= row.size() || std::holds_alternative<std::monostate>(row[c])) {
                w.WriteU8(1);
            } else {
                w.WriteU8(0);
                WriteCoercedCell(w, columns[c].type, row[c]);
            }
        }
    }
}

Result<SqlResult> SqlResult::Decode(std::span<const uint8_t> bytes) {
    WbinReader r(bytes);
    SqlResult res;

    uint8_t kind_u8 = 0;
    std::string_view msg_sv;
    uint16_t col_count = 0;
    if (!r.ReadU8(kind_u8) || !r.ReadU64(res.affected_rows) ||
        !r.ReadStringView(msg_sv) || !r.ReadU16(col_count)) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated SqlResult header");
    }
    if (kind_u8 > static_cast<uint8_t>(SqlResultKind::Message)) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Invalid SqlResultKind {}", kind_u8);
    }
    res.kind = static_cast<SqlResultKind>(kind_u8);
    res.message.assign(msg_sv);

    // Minimum 5 bytes per column (u32 len + u8 type)
    if (static_cast<size_t>(col_count) * 5 > r.Remaining()) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated SqlResult columns");
    }
    res.columns.reserve(col_count);
    for (uint16_t c = 0; c < col_count; ++c) {
        std::string_view cname;
        uint8_t type_u8 = 0;
        if (!r.ReadStringView(cname) || !r.ReadU8(type_u8)) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated SqlColumn {}", c);
        }
        if (type_u8 < static_cast<uint8_t>(ColumnType::Bool) ||
            type_u8 > static_cast<uint8_t>(ColumnType::Bytes)) {
            return MAKE_ERROR(ErrorCode::CorruptedData, "Invalid ColumnType {} in SqlResult", type_u8);
        }
        res.columns.push_back(SqlColumn{std::string(cname), static_cast<ColumnType>(type_u8)});
    }

    uint32_t row_count = 0;
    if (!r.ReadU32(row_count)) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated SqlResult row count");
    }
    if (col_count > 0 && static_cast<uint64_t>(row_count) * col_count > r.Remaining()) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Truncated SqlResult rows");
    }
    if (col_count == 0 && row_count > 1'000'000U) {
        return MAKE_ERROR(ErrorCode::CorruptedData, "Unreasonable empty-column SqlResult row count");
    }

    res.rows.reserve(row_count);
    for (uint32_t ri = 0; ri < row_count; ++ri) {
        std::vector<Value> row;
        row.reserve(col_count);
        for (uint16_t c = 0; c < col_count; ++c) {
            uint8_t is_null = 0;
            if (!r.ReadU8(is_null) || is_null > 1) {
                return MAKE_ERROR(ErrorCode::CorruptedData, "Invalid null flag in SqlResult");
            }
            if (is_null == 1) {
                row.emplace_back(std::monostate{});
                continue;
            }
            switch (res.columns[c].type) {
                case ColumnType::Bool: {
                    bool v = false;
                    if (!r.ReadBool(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad Bool in SqlResult");
                    row.emplace_back(v);
                    break;
                }
                case ColumnType::I32: {
                    int32_t v = 0;
                    if (!r.ReadI32(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad I32 in SqlResult");
                    row.emplace_back(v);
                    break;
                }
                case ColumnType::I64: {
                    int64_t v = 0;
                    if (!r.ReadI64(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad I64 in SqlResult");
                    row.emplace_back(v);
                    break;
                }
                case ColumnType::U32: {
                    uint32_t v = 0;
                    if (!r.ReadU32(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad U32 in SqlResult");
                    row.emplace_back(v);
                    break;
                }
                case ColumnType::U64: {
                    uint64_t v = 0;
                    if (!r.ReadU64(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad U64 in SqlResult");
                    row.emplace_back(v);
                    break;
                }
                case ColumnType::F32: {
                    float v = 0.0f;
                    if (!r.ReadF32(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad F32 in SqlResult");
                    row.emplace_back(v);
                    break;
                }
                case ColumnType::F64: {
                    double v = 0.0;
                    if (!r.ReadF64(v)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad F64 in SqlResult");
                    row.emplace_back(v);
                    break;
                }
                case ColumnType::String: {
                    std::string_view sv;
                    if (!r.ReadStringView(sv)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad String in SqlResult");
                    row.emplace_back(std::string(sv));
                    break;
                }
                case ColumnType::Bytes: {
                    std::span<const uint8_t> sp;
                    if (!r.ReadBytesSpan(sp)) return MAKE_ERROR(ErrorCode::CorruptedData, "Bad Bytes in SqlResult");
                    row.emplace_back(Blob(sp.begin(), sp.end()));
                    break;
                }
            }
        }
        res.rows.push_back(std::move(row));
    }

    return res;
}

// =============================================================================
// SQL Execution Engine
// =============================================================================
namespace {

using namespace sql;

Value ZeroValueForType(ColumnType t) noexcept {
    switch (t) {
        case ColumnType::Bool:   return Value{false};
        case ColumnType::I32:    return Value{int32_t{0}};
        case ColumnType::I64:    return Value{int64_t{0}};
        case ColumnType::U32:    return Value{uint32_t{0}};
        case ColumnType::U64:    return Value{uint64_t{0}};
        case ColumnType::F32:    return Value{0.0f};
        case ColumnType::F64:    return Value{0.0};
        case ColumnType::String: return Value{std::string{}};
        case ColumnType::Bytes:  return Value{Blob{}};
    }
    return Value{std::monostate{}};
}

std::string UpperTypeSqlName(ColumnType t) {
    switch (t) {
        case ColumnType::Bool:   return "BOOL";
        case ColumnType::I32:    return "I32";
        case ColumnType::I64:    return "I64";
        case ColumnType::U32:    return "U32";
        case ColumnType::U64:    return "U64";
        case ColumnType::F32:    return "F32";
        case ColumnType::F64:    return "F64";
        case ColumnType::String: return "STRING";
        case ColumnType::Bytes:  return "BYTES";
    }
    return "STRING";
}

SqlResult MakeMessageResult(std::string msg, bool mutated) {
    SqlResult r;
    r.kind = SqlResultKind::Message;
    r.message = std::move(msg);
    r.mutated = mutated;
    return r;
}

SqlResult MakeAffectedResult(uint64_t count, std::string msg, bool mutated) {
    SqlResult r;
    r.kind = SqlResultKind::Affected;
    r.affected_rows = count;
    r.message = std::move(msg);
    r.mutated = mutated;
    return r;
}

Result<void> ValidateExpr(const Expr& expr,
                          const TableSchema* schema,
                          std::string_view table_alias,
                          bool allow_aggregates,
                          bool forbid_bare_columns,
                          const std::vector<std::string>* select_aliases = nullptr) {
    return std::visit(
        [&](const auto& node) -> Result<void> {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, LiteralExpr>) {
                return {};
            } else if constexpr (std::is_same_v<T, ColumnRefExpr>) {
                if (!node.table.has_value() && select_aliases != nullptr) {
                    for (const auto& a : *select_aliases) {
                        if (AsciiIEquals(a, node.column)) return {};
                    }
                }
                if (forbid_bare_columns) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Column '{}' cannot be referenced outside an aggregate function",
                                      node.column);
                }
                if (!schema) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Column '{}' requires a FROM table", node.column);
                }
                if (node.table.has_value()) {
                    const bool ok_a = !table_alias.empty() && AsciiIEquals(*node.table, table_alias);
                    const bool ok_t = AsciiIEquals(*node.table, schema->name);
                    if (!ok_a && !ok_t) {
                        return MAKE_ERROR(ErrorCode::InvalidArgument,
                                          "Unknown table qualifier '{}' for column '{}'",
                                          *node.table, node.column);
                    }
                }
                if (!FindColumnIdInsensitive(*schema, node.column).has_value()) {
                    return MAKE_ERROR(ErrorCode::NotFound,
                                      "Column '{}' not found in table '{}'",
                                      node.column, schema->name);
                }
                return {};
            } else if constexpr (std::is_same_v<T, UnaryExpr>) {
                return ValidateExpr(*node.operand, schema, table_alias, allow_aggregates,
                                    forbid_bare_columns, select_aliases);
            } else if constexpr (std::is_same_v<T, BinaryExpr>) {
                if (auto r = ValidateExpr(*node.lhs, schema, table_alias, allow_aggregates,
                                          forbid_bare_columns, select_aliases); !r) return r;
                return ValidateExpr(*node.rhs, schema, table_alias, allow_aggregates,
                                    forbid_bare_columns, select_aliases);
            } else if constexpr (std::is_same_v<T, IsNullExpr>) {
                return ValidateExpr(*node.operand, schema, table_alias, allow_aggregates,
                                    forbid_bare_columns, select_aliases);
            } else if constexpr (std::is_same_v<T, LikeExpr>) {
                if (auto r = ValidateExpr(*node.operand, schema, table_alias, allow_aggregates,
                                          forbid_bare_columns, select_aliases); !r) return r;
                return ValidateExpr(*node.pattern, schema, table_alias, allow_aggregates,
                                    forbid_bare_columns, select_aliases);
            } else if constexpr (std::is_same_v<T, InListExpr>) {
                if (auto r = ValidateExpr(*node.operand, schema, table_alias, allow_aggregates,
                                          forbid_bare_columns, select_aliases); !r) return r;
                for (const auto& it : node.items) {
                    if (auto r = ValidateExpr(*it, schema, table_alias, allow_aggregates,
                                              forbid_bare_columns, select_aliases); !r) return r;
                }
                return {};
            } else if constexpr (std::is_same_v<T, BetweenExpr>) {
                if (auto r = ValidateExpr(*node.operand, schema, table_alias, allow_aggregates,
                                          forbid_bare_columns, select_aliases); !r) return r;
                if (auto r = ValidateExpr(*node.lo, schema, table_alias, allow_aggregates,
                                          forbid_bare_columns, select_aliases); !r) return r;
                return ValidateExpr(*node.hi, schema, table_alias, allow_aggregates,
                                    forbid_bare_columns, select_aliases);
            } else if constexpr (std::is_same_v<T, AggregateExpr>) {
                if (!allow_aggregates) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Aggregate functions are not allowed in this clause");
                }
                if (node.star) return {};
                // Inside aggregate argument: columns ARE allowed, nested aggregates are NOT allowed
                return ValidateExpr(*node.arg, schema, table_alias, /*allow_aggregates=*/false,
                                    /*forbid_bare_columns=*/false, nullptr);
            }
        },
        expr.node);
}

// -----------------------------------------------------------------------------
// DDL Executors
// -----------------------------------------------------------------------------
Result<SqlResult> ExecuteCreateTable(Datastore& db, const CreateTableStmt& stmt) {
    if (stmt.if_not_exists && FindTableIdInsensitive(db, stmt.table_name).has_value()) {
        return MakeMessageResult(std::format("Table '{}' already exists", stmt.table_name), false);
    }

    std::vector<ColumnDef> cols;
    cols.reserve(stmt.columns.size());
    std::vector<bool> want_unique(stmt.columns.size(), false);
    std::optional<ColId> pk_col;

    for (size_t i = 0; i < stmt.columns.size(); ++i) {
        const auto& spec = stmt.columns[i];
        if (spec.primary_key) {
            if (pk_col.has_value()) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Multiple primary key columns in table '{}'", stmt.table_name);
            }
            if (spec.explicit_nullable.has_value() && *spec.explicit_nullable) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Primary key column '{}' cannot be nullable", spec.name);
            }
            pk_col = static_cast<ColId>(i);
        }

        const bool nullable = spec.primary_key
                                  ? false
                                  : spec.explicit_nullable.value_or(!spec.auto_inc);

        cols.push_back(ColumnDef{
            .name = spec.name,
            .type = spec.type,
            .nullable = nullable,
            .primary_key = spec.primary_key,
            .auto_inc = spec.auto_inc,
        });
        want_unique[i] = spec.unique;
    }

    if (stmt.table_pk_col.has_value()) {
        if (pk_col.has_value()) {
            return MAKE_ERROR(ErrorCode::InvalidArgument,
                              "Multiple primary key constraints in table '{}'", stmt.table_name);
        }
        bool found = false;
        for (size_t i = 0; i < cols.size(); ++i) {
            if (AsciiIEquals(cols[i].name, *stmt.table_pk_col)) {
                if (stmt.columns[i].explicit_nullable.has_value() && *stmt.columns[i].explicit_nullable) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Primary key column '{}' cannot be nullable", cols[i].name);
                }
                cols[i].primary_key = true;
                cols[i].nullable = false;
                pk_col = static_cast<ColId>(i);
                found = true;
                break;
            }
        }
        if (!found) {
            return MAKE_ERROR(ErrorCode::NotFound,
                              "PRIMARY KEY column '{}' not found in table '{}'",
                              *stmt.table_pk_col, stmt.table_name);
        }
    }

    for (const auto& uq_col : stmt.table_unique_cols) {
        bool found = false;
        for (size_t i = 0; i < cols.size(); ++i) {
            if (AsciiIEquals(cols[i].name, uq_col)) {
                want_unique[i] = true;
                found = true;
                break;
            }
        }
        if (!found) {
            return MAKE_ERROR(ErrorCode::NotFound,
                              "UNIQUE column '{}' not found in table '{}'",
                              uq_col, stmt.table_name);
        }
    }

    std::vector<IndexDef> extra_indexes;
    for (size_t i = 0; i < cols.size(); ++i) {
        if (!want_unique[i] || cols[i].primary_key) continue;
        extra_indexes.push_back(IndexDef{
            .id = kInvalidIndexId,
            .name = "uq_" + cols[i].name,
            .col_id = static_cast<ColId>(i),
            .kind = IndexKind::UniqueBTree,
        });
    }

    auto res = db.CreateTable(stmt.table_name, std::move(cols), std::move(extra_indexes));
    if (!res) return std::unexpected(res.error());
    return MakeMessageResult(std::format("Table '{}' created", stmt.table_name), true);
}

Result<SqlResult> ExecuteDropTable(Datastore& db, const DropTableStmt& stmt) {
    auto tid = FindTableIdInsensitive(db, stmt.table_name);
    if (!tid) {
        if (stmt.if_exists) {
            return MakeMessageResult(std::format("Table '{}' does not exist", stmt.table_name), false);
        }
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    if (auto r = db.DropTable(*tid); !r) return std::unexpected(r.error());
    return MakeMessageResult(std::format("Table '{}' dropped", stmt.table_name), true);
}

Result<SqlResult> ExecuteAlterTable(Datastore& db, const AlterTableStmt& stmt) {
    auto tid = FindTableIdInsensitive(db, stmt.table_name);
    if (!tid) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    const Table* tbl = db.GetTable(*tid);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }

    switch (stmt.action) {
        case AlterTableStmt::Action::AddColumn: {
            const std::string tname = tbl->Name();
            ColumnDef col{
                .name = stmt.col_name,
                .type = stmt.col_type,
                .nullable = stmt.col_nullable,
                .primary_key = false,
                .auto_inc = false,
            };
            Value default_val{std::monostate{}};
            if (stmt.default_expr) {
                EvalContext empty_ctx;
                auto ev = EvalExpr(*stmt.default_expr, empty_ctx);
                if (!ev) return std::unexpected(ev.error());
                auto coerced = CoerceValueForColumn(*ev, col);
                if (!coerced) return std::unexpected(coerced.error());
                default_val = std::move(*coerced);
            }
            if (auto r = db.AlterTableAddColumn(*tid, std::move(col), std::move(default_val)); !r) {
                return std::unexpected(r.error());
            }
            return MakeMessageResult(
                std::format("Column '{}' added to table '{}'", stmt.col_name, tname), true);
        }

        case AlterTableStmt::Action::DropColumn: {
            auto cid = FindColumnIdInsensitive(tbl->Schema(), stmt.col_name);
            if (!cid) {
                return MAKE_ERROR(ErrorCode::NotFound, "Column '{}' not found in table '{}'",
                                  stmt.col_name, tbl->Name());
            }
            const std::string tname = tbl->Name();
            if (auto r = db.AlterTableDropColumn(*tid, *cid); !r) {
                return std::unexpected(r.error());
            }
            return MakeMessageResult(
                std::format("Column '{}' dropped from table '{}'", stmt.col_name, tname), true);
        }

        case AlterTableStmt::Action::RenameTable: {
            const std::string old_name = tbl->Name();
            if (auto r = db.AlterTableRenameTable(*tid, stmt.new_name); !r) {
                return std::unexpected(r.error());
            }
            return MakeMessageResult(
                std::format("Table '{}' renamed to '{}'", old_name, stmt.new_name), true);
        }

        case AlterTableStmt::Action::RenameColumn: {
            auto cid = FindColumnIdInsensitive(tbl->Schema(), stmt.col_name);
            if (!cid) {
                return MAKE_ERROR(ErrorCode::NotFound, "Column '{}' not found in table '{}'",
                                  stmt.col_name, tbl->Name());
            }
            const std::string tname = tbl->Name();
            if (auto r = db.AlterTableRenameColumn(*tid, *cid, stmt.new_name); !r) {
                return std::unexpected(r.error());
            }
            return MakeMessageResult(
                std::format("Column '{}' renamed to '{}' on table '{}'",
                            stmt.col_name, stmt.new_name, tname),
                true);
        }
    }
    return MAKE_ERROR(ErrorCode::Internal, "Unhandled ALTER TABLE action");
}

Result<SqlResult> ExecuteCreateIndex(Datastore& db, const CreateIndexStmt& stmt) {
    auto tid = FindTableIdInsensitive(db, stmt.table_name);
    if (!tid) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    const Table* tbl = db.GetTable(*tid);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    const TableSchema& schema = tbl->Schema();

    if (stmt.if_not_exists && FindIndexSlotInsensitive(schema, stmt.index_name).has_value()) {
        return MakeMessageResult(std::format("Index '{}' already exists", stmt.index_name), false);
    }

    auto cid = FindColumnIdInsensitive(schema, stmt.col_name);
    if (!cid) {
        return MAKE_ERROR(ErrorCode::NotFound, "Column '{}' not found in table '{}'",
                          stmt.col_name, schema.name);
    }

    IndexKind kind = IndexKind::BTree;
    switch (stmt.method) {
        case CreateIndexStmt::Method::Default:
        case CreateIndexStmt::Method::BTree:
            kind = stmt.unique ? IndexKind::UniqueBTree : IndexKind::BTree;
            break;
        case CreateIndexStmt::Method::Hash:
            kind = stmt.unique ? IndexKind::UniqueHash : IndexKind::Hash;
            break;
        case CreateIndexStmt::Method::Direct: {
            if (!stmt.unique) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "USING DIRECT requires UNIQUE index");
            }
            const ColumnType ct = schema.columns[*cid].type;
            if (ct != ColumnType::U32 && ct != ColumnType::U64) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "USING DIRECT index is only supported on U32/U64 columns (got {})",
                                  ColumnTypeName(ct));
            }
            kind = IndexKind::UniqueDirect;
            break;
        }
    }

    auto res = db.CreateIndex(*tid, stmt.index_name, *cid, kind);
    if (!res) return std::unexpected(res.error());
    return MakeMessageResult(std::format("Index '{}' created", stmt.index_name), true);
}

Result<SqlResult> ExecuteDropIndex(Datastore& db, const DropIndexStmt& stmt) {
    TableId target_tid = kInvalidTableId;
    IndexId target_iid = kInvalidIndexId;

    if (stmt.table_name.has_value()) {
        auto tid = FindTableIdInsensitive(db, *stmt.table_name);
        if (!tid) {
            if (stmt.if_exists) {
                return MakeMessageResult(std::format("Table '{}' does not exist", *stmt.table_name), false);
            }
            return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", *stmt.table_name);
        }
        const Table* tbl = db.GetTable(*tid);
        auto slot = tbl ? FindIndexSlotInsensitive(tbl->Schema(), stmt.index_name) : std::nullopt;
        if (!slot) {
            if (stmt.if_exists) {
                return MakeMessageResult(std::format("Index '{}' does not exist", stmt.index_name), false);
            }
            return MAKE_ERROR(ErrorCode::NotFound, "Index '{}' not found on table '{}'",
                              stmt.index_name, *stmt.table_name);
        }
        target_tid = *tid;
        target_iid = tbl->Schema().indexes[*slot].id;
    } else {
        size_t matches = 0;
        for (const TableSchema* s : db.ListSchemas()) {
            if (!s) continue;
            if (auto slot = FindIndexSlotInsensitive(*s, stmt.index_name)) {
                target_tid = s->id;
                target_iid = s->indexes[*slot].id;
                ++matches;
            }
        }
        if (matches == 0) {
            if (stmt.if_exists) {
                return MakeMessageResult(std::format("Index '{}' does not exist", stmt.index_name), false);
            }
            return MAKE_ERROR(ErrorCode::NotFound, "Index '{}' not found", stmt.index_name);
        }
        if (matches > 1) {
            return MAKE_ERROR(ErrorCode::InvalidArgument,
                              "Index '{}' exists on multiple tables; specify ON table_name",
                              stmt.index_name);
        }
    }

    if (auto r = db.DropIndex(target_tid, target_iid); !r) return std::unexpected(r.error());
    return MakeMessageResult(std::format("Index '{}' dropped", stmt.index_name), true);
}

Result<SqlResult> ExecuteTruncate(Datastore& db, const TruncateStmt& stmt) {
    auto tid = FindTableIdInsensitive(db, stmt.table_name);
    if (!tid) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    if (auto r = db.ClearTable(*tid); !r) return std::unexpected(r.error());
    return MakeMessageResult(std::format("Table '{}' truncated", stmt.table_name), true);
}

// -----------------------------------------------------------------------------
// DML Executors
// -----------------------------------------------------------------------------
Result<SqlResult> ExecuteInsert(Datastore& db, const InsertStmt& stmt, const SqlExecuteOptions& opts) {
    auto tid = FindTableIdInsensitive(db, stmt.table_name);
    if (!tid) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    const Table* tbl = db.GetTable(*tid);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    const TableSchema& schema = tbl->Schema();
    const size_t ncols = schema.columns.size();

    std::vector<ColId> target_cols;
    if (stmt.columns.empty()) {
        target_cols.resize(ncols);
        for (size_t i = 0; i < ncols; ++i) target_cols[i] = static_cast<ColId>(i);
    } else {
        target_cols.reserve(stmt.columns.size());
        std::vector<bool> seen(ncols, false);
        for (const auto& cname : stmt.columns) {
            auto cid = FindColumnIdInsensitive(schema, cname);
            if (!cid) {
                return MAKE_ERROR(ErrorCode::NotFound, "Column '{}' not found in table '{}'",
                                  cname, schema.name);
            }
            if (seen[*cid]) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Duplicate column '{}' in INSERT column list", cname);
            }
            seen[*cid] = true;
            target_cols.push_back(*cid);
        }
    }

    if (*tid == kSystemModulesTableId) {
        if (!opts.module_hooks || !opts.module_hooks->write_module) {
            return MAKE_ERROR(ErrorCode::AccessDenied,
                              "Direct SQL writes to system table '{}' require an engine context",
                              kSystemModulesTableName);
        }
        const auto name_col = schema.FindColumn("name");
        const auto wasm_col = schema.FindColumn("wasm_bytes");
        if (!name_col || !wasm_col) {
            return MAKE_ERROR(ErrorCode::Internal, "Malformed _whisk_modules schema");
        }

        EvalContext const_ctx;
        uint64_t inserted = 0;
        for (size_t ri = 0; ri < stmt.rows.size(); ++ri) {
            const auto& expr_row = stmt.rows[ri];
            if (expr_row.size() != target_cols.size()) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "INSERT row {} has {} values, expected {}",
                                  ri + 1, expr_row.size(), target_cols.size());
            }
            std::optional<std::string> mod_name;
            std::optional<Blob> wasm_bytes;
            for (size_t i = 0; i < target_cols.size(); ++i) {
                const ColId cid = target_cols[i];
                const ColumnDef& col = schema.columns[cid];
                auto val_res = EvalExpr(*expr_row[i], const_ctx);
                if (!val_res) return std::unexpected(val_res.error());
                auto coerced = CoerceValueForColumn(*val_res, col);
                if (!coerced) return std::unexpected(coerced.error());
                if (cid == *name_col) {
                    if (const auto* s = std::get_if<std::string>(&*coerced)) mod_name = *s;
                } else if (cid == *wasm_col) {
                    if (const auto* b = std::get_if<Blob>(&*coerced)) wasm_bytes = *b;
                }
            }
            if (!mod_name || mod_name->empty()) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "INSERT into '{}' requires non-empty 'name'", kSystemModulesTableName);
            }
            if (!wasm_bytes || wasm_bytes->empty()) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "INSERT into '{}' requires non-empty 'wasm_bytes'", kSystemModulesTableName);
            }
            if (auto wr = opts.module_hooks->write_module(*mod_name, *wasm_bytes, false); !wr) {
                return std::unexpected(wr.error());
            }
            ++inserted;
        }
        return MakeAffectedResult(inserted, std::format("Inserted {} row(s)", inserted), inserted > 0);
    }

    EvalContext const_ctx;
    uint64_t inserted = 0;
    std::vector<Value> row_vals(ncols);
    std::vector<bool> provided(ncols);

    for (size_t ri = 0; ri < stmt.rows.size(); ++ri) {
        const auto& expr_row = stmt.rows[ri];
        if (expr_row.size() != target_cols.size()) {
            return MAKE_ERROR(ErrorCode::InvalidArgument,
                              "INSERT row {} has {} values, expected {}",
                              ri + 1, expr_row.size(), target_cols.size());
        }

        std::fill(row_vals.begin(), row_vals.end(), Value{std::monostate{}});
        std::fill(provided.begin(), provided.end(), false);

        for (size_t i = 0; i < target_cols.size(); ++i) {
            const ColId cid = target_cols[i];
            const ColumnDef& col = schema.columns[cid];
            auto val_res = EvalExpr(*expr_row[i], const_ctx);
            if (!val_res) return std::unexpected(val_res.error());

            if (std::holds_alternative<std::monostate>(*val_res) && col.auto_inc && !col.nullable) {
                row_vals[cid] = ZeroValueForType(col.type);
            } else {
                auto coerced = CoerceValueForColumn(*val_res, col);
                if (!coerced) return std::unexpected(coerced.error());
                row_vals[cid] = std::move(*coerced);
            }
            provided[cid] = true;
        }

        for (size_t c = 0; c < ncols; ++c) {
            if (provided[c]) continue;
            const ColumnDef& col = schema.columns[c];
            if (col.auto_inc) {
                row_vals[c] = ZeroValueForType(col.type);
            } else if (col.nullable) {
                row_vals[c] = Value{std::monostate{}};
            } else {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Missing value for non-nullable column '{}' in table '{}'",
                                  col.name, schema.name);
            }
        }

        auto wbin = EncodeRowValuesToWbin(schema, row_vals);
        if (!wbin) return std::unexpected(wbin.error());

        auto ins = db.InsertRowMut(*tid, std::span<uint8_t>(*wbin));
        if (!ins) return std::unexpected(ins.error());
        ++inserted;
    }

    return MakeAffectedResult(inserted, std::format("Inserted {} row(s)", inserted), inserted > 0);
}

Result<SqlResult> ExecuteUpdate(Datastore& db, const UpdateStmt& stmt, const SqlExecuteOptions& opts) {
    auto tid = FindTableIdInsensitive(db, stmt.table_name);
    if (!tid) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    const Table* tbl = db.GetTable(*tid);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    const TableSchema& schema = tbl->Schema();
    const std::string_view alias = stmt.alias ? std::string_view(*stmt.alias) : std::string_view{};

    if (*tid == kSystemModulesTableId) {
        if (!opts.module_hooks || !opts.module_hooks->write_module) {
            return MAKE_ERROR(ErrorCode::AccessDenied,
                              "Direct SQL writes to system table '{}' require an engine context",
                              kSystemModulesTableName);
        }
        const auto name_col = schema.FindColumn("name");
        const auto wasm_col = schema.FindColumn("wasm_bytes");
        if (!name_col || !wasm_col) {
            return MAKE_ERROR(ErrorCode::Internal, "Malformed _whisk_modules schema");
        }
        const Expr* wasm_expr = nullptr;
        for (const auto& a : stmt.assignments) {
            auto cid = FindColumnIdInsensitive(schema, a.column);
            if (!cid) {
                return MAKE_ERROR(ErrorCode::NotFound, "Column '{}' not found in table '{}'",
                                  a.column, schema.name);
            }
            if (*cid != *wasm_col) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Column '{}' on system table '{}' is read-only; only 'wasm_bytes' can be updated",
                                  schema.columns[*cid].name, schema.name);
            }
            if (auto r = ValidateExpr(*a.value, &schema, alias, false, false); !r) {
                return std::unexpected(r.error());
            }
            wasm_expr = a.value.get();
        }
        if (!wasm_expr) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "UPDATE requires SET wasm_bytes = ...");
        }
        if (stmt.where) {
            if (auto r = ValidateExpr(*stmt.where, &schema, alias, false, false); !r) {
                return std::unexpected(r.error());
            }
        }

        const QueryPlan plan = PlanQuery(*tbl, alias, stmt.where.get());
        std::vector<std::pair<std::string, Blob>> pending;
        std::vector<uint8_t> row_buf;
        Result<void> scan_err{};

        auto scan_res = ExecutePlannedScan(db, *tid, plan, [&](const Table& t, RowPointer ptr) {
            const BlobStore& bs = db.BlobsForTable(t);
            row_buf.clear();
            t.ReadRowWbinAppend(ptr, bs, row_buf);
            auto vals = DecodeWbinRowToValues(schema, row_buf);
            if (!vals) {
                scan_err = std::unexpected(vals.error());
                return false;
            }
            EvalContext ctx{&schema, alias, *vals, nullptr, nullptr, false};
            if (plan.HasResidualFilter()) {
                auto match = EvalResidualFilter(plan, ctx);
                if (!match) {
                    scan_err = std::unexpected(match.error());
                    return false;
                }
                if (!*match) return true;
            }
            auto v = EvalExpr(*wasm_expr, ctx);
            if (!v) {
                scan_err = std::unexpected(v.error());
                return false;
            }
            auto coerced = CoerceValueForColumn(*v, schema.columns[*wasm_col]);
            if (!coerced) {
                scan_err = std::unexpected(coerced.error());
                return false;
            }
            const auto* mod_name = std::get_if<std::string>(&(*vals)[*name_col]);
            const auto* new_wasm = std::get_if<Blob>(&*coerced);
            if (!mod_name || mod_name->empty() || !new_wasm || new_wasm->empty()) {
                scan_err = MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid module name or empty wasm_bytes");
                return false;
            }
            pending.emplace_back(*mod_name, *new_wasm);
            return true;
        });
        if (!scan_res) return std::unexpected(scan_res.error());
        if (!scan_err) return std::unexpected(scan_err.error());

        uint64_t updated = 0;
        for (const auto& [mname, wbytes] : pending) {
            if (auto wr = opts.module_hooks->write_module(mname, wbytes, true); !wr) {
                return std::unexpected(wr.error());
            }
            ++updated;
        }
        return MakeAffectedResult(updated, std::format("Updated {} row(s)", updated), updated > 0);
    }

    std::vector<std::pair<ColId, const Expr*>> assigns;
    assigns.reserve(stmt.assignments.size());
    bool modifies_pk = false;
    bool modifies_secondary_unique = false;

    for (const auto& a : stmt.assignments) {
        auto cid = FindColumnIdInsensitive(schema, a.column);
        if (!cid) {
            return MAKE_ERROR(ErrorCode::NotFound, "Column '{}' not found in table '{}'",
                              a.column, schema.name);
        }
        if (auto r = ValidateExpr(*a.value, &schema, alias, false, false); !r) {
            return std::unexpected(r.error());
        }
        if (schema.primary_key_col && *schema.primary_key_col == *cid) {
            modifies_pk = true;
        }
        for (const auto& idx : schema.indexes) {
            if (idx.col_id == *cid && IsUniqueIndexKind(idx.kind) &&
                (!schema.primary_key_index || idx.id != *schema.primary_key_index)) {
                modifies_secondary_unique = true;
            }
        }
        assigns.emplace_back(*cid, a.value.get());
    }

    if (stmt.where) {
        if (auto r = ValidateExpr(*stmt.where, &schema, alias, false, false); !r) {
            return std::unexpected(r.error());
        }
    }

    auto compute_updated_row = [&](const std::vector<Value>& orig_vals) -> Result<std::vector<Value>> {
        EvalContext ctx;
        ctx.schema = &schema;
        ctx.table_alias = alias;
        ctx.row = orig_vals;

        std::vector<Value> updated = orig_vals;
        for (const auto& [cid, rhs_expr] : assigns) {
            auto v = EvalExpr(*rhs_expr, ctx);
            if (!v) return std::unexpected(v.error());
            auto coerced = CoerceValueForColumn(*v, schema.columns[cid]);
            if (!coerced) return std::unexpected(coerced.error());
            updated[cid] = std::move(*coerced);
        }
        return updated;
    };

    // Path 1: Table has primary key index (fast indexed update)
    if (schema.primary_key_index.has_value() && schema.primary_key_col.has_value()) {
        const IndexId pk_idx_id = *schema.primary_key_index;
        const ColId pk_col = *schema.primary_key_col;
        const ColumnType pk_type = schema.columns[pk_col].type;

        const QueryPlan plan = PlanQuery(*tbl, alias, stmt.where.get());

        struct PendingUpdate {
            OwnedKey old_pk;
            std::vector<uint8_t> old_wbin;
            std::vector<uint8_t> new_wbin;
        };
        std::vector<PendingUpdate> pending;
        std::vector<uint8_t> row_buf;
        Result<void> scan_err{};

        auto scan_res = ExecutePlannedScan(db, *tid, plan, [&](const Table& t, RowPointer ptr) {
            const BlobStore& bs = db.BlobsForTable(t);
            row_buf.clear();
            t.ReadRowWbinAppend(ptr, bs, row_buf);

            auto vals = DecodeWbinRowToValues(schema, row_buf);
            if (!vals) {
                scan_err = std::unexpected(vals.error());
                return false;
            }
            if (plan.HasResidualFilter()) {
                EvalContext ctx{&schema, alias, *vals, nullptr, nullptr, false};
                auto match = EvalResidualFilter(plan, ctx);
                if (!match) {
                    scan_err = std::unexpected(match.error());
                    return false;
                }
                if (!*match) return true;
            }

            auto updated_vals = compute_updated_row(*vals);
            if (!updated_vals) {
                scan_err = std::unexpected(updated_vals.error());
                return false;
            }
            auto new_wbin = EncodeRowValuesToWbin(schema, *updated_vals);
            if (!new_wbin) {
                scan_err = std::unexpected(new_wbin.error());
                return false;
            }

            auto old_pk = TryValueToExactKey((*vals)[pk_col], pk_type);
            if (!old_pk) {
                scan_err = MAKE_ERROR(ErrorCode::Internal, "Failed to extract primary key during UPDATE");
                return false;
            }

            PendingUpdate pu;
            pu.old_pk = std::move(*old_pk);
            if (modifies_pk || modifies_secondary_unique) {
                pu.old_wbin = row_buf;
            }
            pu.new_wbin = std::move(*new_wbin);
            pending.push_back(std::move(pu));
            return true;
        });

        if (!scan_res) return std::unexpected(scan_res.error());
        if (!scan_err) return std::unexpected(scan_err.error());

        if (pending.empty()) {
            return MakeAffectedResult(0, "Updated 0 row(s)", false);
        }

        if (!modifies_pk && (pending.size() == 1 || !modifies_secondary_unique)) {
            uint64_t updated = 0;
            for (const auto& pu : pending) {
                auto ur = db.UpdateByUniqueIndex(*tid, pk_idx_id, pu.new_wbin);
                if (!ur) return std::unexpected(ur.error());
                if (*ur) ++updated;
            }
            return MakeAffectedResult(updated, std::format("Updated {} row(s)", updated), updated > 0);
        }

        // PK changed or multi-row unique column change: delete all matched first, then re-insert
        for (const auto& pu : pending) {
            auto dr = db.DeleteByIndexPoint(*tid, pk_idx_id, pu.old_pk.View());
            if (!dr) return std::unexpected(dr.error());
        }

        size_t reinserted = 0;
        for (const auto& pu : pending) {
            auto ir = db.InsertRow(*tid, pu.new_wbin);
            if (!ir) {
                if (!db.InTransaction()) {
                    // Best-effort rollback for non-transactional caller
                    for (size_t k = 0; k < reinserted; ++k) {
                        const KeyView new_pk = ExtractKeyFromWbin(schema, pk_col, pending[k].new_wbin);
                        (void)db.DeleteByIndexPoint(*tid, pk_idx_id, new_pk);
                    }
                    for (const auto& old_pu : pending) {
                        (void)db.InsertRow(*tid, old_pu.old_wbin);
                    }
                }
                return std::unexpected(ir.error());
            }
            ++reinserted;
        }

        return MakeAffectedResult(reinserted, std::format("Updated {} row(s)", reinserted), reinserted > 0);
    }

    // Path 2: Table without primary key -> rewrite visible rows cleanly via Datastore API
    std::vector<std::vector<uint8_t>> old_rows;
    std::vector<std::vector<uint8_t>> new_rows;
    uint64_t affected = 0;
    std::vector<uint8_t> row_buf;
    Result<void> scan_err{};

    auto scan_res = db.ScanTable(*tid, [&](const Table& t, RowPointer ptr) {
        const BlobStore& bs = db.BlobsForTable(t);
        row_buf.clear();
        t.ReadRowWbinAppend(ptr, bs, row_buf);

        auto vals = DecodeWbinRowToValues(schema, row_buf);
        if (!vals) {
            scan_err = std::unexpected(vals.error());
            return false;
        }
        bool matched = true;
        if (stmt.where) {
            EvalContext ctx{&schema, alias, *vals, nullptr, nullptr, false};
            auto m = EvalPredicate(*stmt.where, ctx);
            if (!m) {
                scan_err = std::unexpected(m.error());
                return false;
            }
            matched = *m;
        }
        if (!db.InTransaction()) {
            old_rows.push_back(row_buf);
        }
        if (matched) {
            auto updated_vals = compute_updated_row(*vals);
            if (!updated_vals) {
                scan_err = std::unexpected(updated_vals.error());
                return false;
            }
            auto enc = EncodeRowValuesToWbin(schema, *updated_vals);
            if (!enc) {
                scan_err = std::unexpected(enc.error());
                return false;
            }
            new_rows.push_back(std::move(*enc));
            ++affected;
        } else {
            new_rows.push_back(row_buf);
        }
        return true;
    });

    if (!scan_res) return std::unexpected(scan_res.error());
    if (!scan_err) return std::unexpected(scan_err.error());
    if (affected == 0) {
        return MakeAffectedResult(0, "Updated 0 row(s)", false);
    }

    if (auto cr = db.ClearTable(*tid); !cr) return std::unexpected(cr.error());
    for (const auto& r : new_rows) {
        auto ir = db.InsertRow(*tid, r);
        if (!ir) {
            if (!db.InTransaction()) {
                (void)db.ClearTable(*tid);
                for (const auto& orig : old_rows) {
                    (void)db.InsertRow(*tid, orig);
                }
            }
            return std::unexpected(ir.error());
        }
    }

    return MakeAffectedResult(affected, std::format("Updated {} row(s)", affected), true);
}

Result<SqlResult> ExecuteDelete(Datastore& db, const DeleteStmt& stmt, const SqlExecuteOptions& opts) {
    auto tid = FindTableIdInsensitive(db, stmt.table_name);
    if (!tid) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    const Table* tbl = db.GetTable(*tid);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    const TableSchema& schema = tbl->Schema();
    const std::string_view alias = stmt.alias ? std::string_view(*stmt.alias) : std::string_view{};

    if (*tid == kSystemModulesTableId) {
        if (!opts.module_hooks || !opts.module_hooks->delete_module) {
            return MAKE_ERROR(ErrorCode::AccessDenied,
                              "Direct SQL deletes on system table '{}' require an engine context",
                              kSystemModulesTableName);
        }
        const auto name_col = schema.FindColumn("name");
        if (!name_col) {
            return MAKE_ERROR(ErrorCode::Internal, "Malformed _whisk_modules schema");
        }
        if (stmt.where) {
            if (auto r = ValidateExpr(*stmt.where, &schema, alias, false, false); !r) {
                return std::unexpected(r.error());
            }
        }
        const QueryPlan plan = PlanQuery(*tbl, alias, stmt.where.get());
        std::vector<std::string> names_to_delete;
        std::vector<uint8_t> row_buf;
        Result<void> scan_err{};

        auto scan_res = ExecutePlannedScan(db, *tid, plan, [&](const Table& t, RowPointer ptr) {
            const BlobStore& bs = db.BlobsForTable(t);
            row_buf.clear();
            t.ReadRowWbinAppend(ptr, bs, row_buf);
            auto vals = DecodeWbinRowToValues(schema, row_buf);
            if (!vals) {
                scan_err = std::unexpected(vals.error());
                return false;
            }
            if (plan.HasResidualFilter()) {
                EvalContext ctx{&schema, alias, *vals, nullptr, nullptr, false};
                auto match = EvalResidualFilter(plan, ctx);
                if (!match) {
                    scan_err = std::unexpected(match.error());
                    return false;
                }
                if (!*match) return true;
            }
            if (const auto* mod_name = std::get_if<std::string>(&(*vals)[*name_col])) {
                names_to_delete.push_back(*mod_name);
            }
            return true;
        });
        if (!scan_res) return std::unexpected(scan_res.error());
        if (!scan_err) return std::unexpected(scan_err.error());

        uint64_t deleted = 0;
        for (const auto& mname : names_to_delete) {
            auto dr = opts.module_hooks->delete_module(mname);
            if (!dr) return std::unexpected(dr.error());
            if (*dr) ++deleted;
        }
        return MakeAffectedResult(deleted, std::format("Deleted {} row(s)", deleted), deleted > 0);
    }

    if (!stmt.where) {
        const uint64_t count = db.TableRowCount(*tid);
        if (count > 0) {
            if (auto r = db.ClearTable(*tid); !r) return std::unexpected(r.error());
        }
        return MakeAffectedResult(count, std::format("Deleted {} row(s)", count), count > 0);
    }

    if (auto r = ValidateExpr(*stmt.where, &schema, alias, false, false); !r) {
        return std::unexpected(r.error());
    }

    const QueryPlan plan = PlanQuery(*tbl, alias, stmt.where.get());

    // Direct zero-copy index delete when WHERE is a pure single-column indexable predicate
    if (plan.kind == AccessKind::IndexPoint && !plan.HasResidualFilter()) {
        auto del = db.DeleteByIndexPoint(*tid, plan.index_id, plan.point_key.View());
        if (!del) return std::unexpected(del.error());
        return MakeAffectedResult(*del, std::format("Deleted {} row(s)", *del), *del > 0);
    }

    if (plan.kind == AccessKind::IndexRange && !plan.HasResidualFilter()) {
        if (plan.IsEmptyRange()) {
            return MakeAffectedResult(0, "Deleted 0 row(s)", false);
        }
        KeyView lo_view{};
        KeyView hi_view{};
        const KeyView* lo_ptr = nullptr;
        const KeyView* hi_ptr = nullptr;
        if (plan.lo_key.has_value()) {
            lo_view = plan.lo_key->View();
            lo_ptr = &lo_view;
        }
        if (plan.hi_key.has_value()) {
            hi_view = plan.hi_key->View();
            hi_ptr = &hi_view;
        }
        auto del = db.DeleteByIndexRange(*tid, plan.index_id, lo_ptr, plan.lo_inc, hi_ptr, plan.hi_inc);
        if (!del) return std::unexpected(del.error());
        return MakeAffectedResult(*del, std::format("Deleted {} row(s)", *del), *del > 0);
    }

    // General delete on tables with a primary key index: collect PKs then DeleteByIndexPoint
    if (schema.primary_key_index.has_value() && schema.primary_key_col.has_value()) {
        const IndexId pk_idx_id = *schema.primary_key_index;
        const ColId pk_col = *schema.primary_key_col;
        const ColumnType pk_type = schema.columns[pk_col].type;

        std::vector<OwnedKey> keys_to_delete;
        std::vector<uint8_t> row_buf;
        Result<void> scan_err{};

        auto scan_res = ExecutePlannedScan(db, *tid, plan, [&](const Table& t, RowPointer ptr) {
            const BlobStore& bs = db.BlobsForTable(t);
            row_buf.clear();
            t.ReadRowWbinAppend(ptr, bs, row_buf);

            auto vals = DecodeWbinRowToValues(schema, row_buf);
            if (!vals) {
                scan_err = std::unexpected(vals.error());
                return false;
            }
            if (plan.HasResidualFilter()) {
                EvalContext ctx{&schema, alias, *vals, nullptr, nullptr, false};
                auto match = EvalResidualFilter(plan, ctx);
                if (!match) {
                    scan_err = std::unexpected(match.error());
                    return false;
                }
                if (!*match) return true;
            }
            auto pk = TryValueToExactKey((*vals)[pk_col], pk_type);
            if (!pk) {
                scan_err = MAKE_ERROR(ErrorCode::Internal, "Failed to extract primary key during DELETE");
                return false;
            }
            keys_to_delete.push_back(std::move(*pk));
            return true;
        });

        if (!scan_res) return std::unexpected(scan_res.error());
        if (!scan_err) return std::unexpected(scan_err.error());

        uint64_t deleted = 0;
        for (const auto& pk : keys_to_delete) {
            auto dr = db.DeleteByIndexPoint(*tid, pk_idx_id, pk.View());
            if (!dr) return std::unexpected(dr.error());
            deleted += *dr;
        }
        return MakeAffectedResult(deleted, std::format("Deleted {} row(s)", deleted), deleted > 0);
    }

    // General delete on tables without a primary key: keep non-matching rows and rewrite via Datastore
    std::vector<std::vector<uint8_t>> kept_rows;
    uint64_t deleted = 0;
    std::vector<uint8_t> row_buf;
    Result<void> scan_err{};

    auto scan_res = db.ScanTable(*tid, [&](const Table& t, RowPointer ptr) {
        const BlobStore& bs = db.BlobsForTable(t);
        row_buf.clear();
        t.ReadRowWbinAppend(ptr, bs, row_buf);

        auto vals = DecodeWbinRowToValues(schema, row_buf);
        if (!vals) {
            scan_err = std::unexpected(vals.error());
            return false;
        }
        EvalContext ctx{&schema, alias, *vals, nullptr, nullptr, false};
        auto match = EvalPredicate(*stmt.where, ctx);
        if (!match) {
            scan_err = std::unexpected(match.error());
            return false;
        }
        if (*match) {
            ++deleted;
        } else {
            kept_rows.push_back(row_buf);
        }
        return true;
    });

    if (!scan_res) return std::unexpected(scan_res.error());
    if (!scan_err) return std::unexpected(scan_err.error());

    if (deleted > 0) {
        if (auto cr = db.ClearTable(*tid); !cr) return std::unexpected(cr.error());
        for (const auto& r : kept_rows) {
            if (auto ir = db.InsertRow(*tid, r); !ir) return std::unexpected(ir.error());
        }
    }
    return MakeAffectedResult(deleted, std::format("Deleted {} row(s)", deleted), deleted > 0);
}

// -----------------------------------------------------------------------------
// DQL Executor (SELECT)
// -----------------------------------------------------------------------------
std::optional<size_t> TryOrderByOrdinal(const Expr& expr, size_t num_cols) noexcept {
    const auto* lit = std::get_if<LiteralExpr>(&expr.node);
    if (!lit) return std::nullopt;
    if (const auto* iv = std::get_if<int64_t>(&lit->value)) {
        if (*iv >= 1 && static_cast<uint64_t>(*iv) <= num_cols) {
            return static_cast<size_t>(*iv - 1);
        }
    } else if (const auto* uv = std::get_if<uint64_t>(&lit->value)) {
        if (*uv >= 1 && *uv <= num_cols) {
            return static_cast<size_t>(*uv - 1);
        }
    }
    return std::nullopt;
}

Result<SqlResult> ExecuteSelectNoTable(const SelectStmt& stmt) {
    SqlResult res;
    res.kind = SqlResultKind::Rows;
    res.mutated = false;

    for (const auto& item : stmt.items) {
        if (item.star) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "SELECT * requires a FROM table");
        }
        if (auto r = ValidateExpr(*item.expr, nullptr, {}, false, false); !r) {
            return std::unexpected(r.error());
        }
        auto ct = InferExprType(*item.expr, nullptr, {});
        if (!ct) return std::unexpected(ct.error());
        std::string col_name = item.alias.value_or(FormatExpr(*item.expr));
        res.columns.push_back(SqlColumn{std::move(col_name), *ct});
    }

    EvalContext empty_ctx;
    bool keep = true;
    if (stmt.where) {
        if (auto r = ValidateExpr(*stmt.where, nullptr, {}, false, false); !r) {
            return std::unexpected(r.error());
        }
        auto m = EvalPredicate(*stmt.where, empty_ctx);
        if (!m) return std::unexpected(m.error());
        keep = *m;
    }

    if (keep) {
        std::vector<Value> row;
        row.reserve(stmt.items.size());
        for (size_t i = 0; i < stmt.items.size(); ++i) {
            auto v = EvalExpr(*stmt.items[i].expr, empty_ctx);
            if (!v) return std::unexpected(v.error());
            if (auto c = CoerceValueToType(*v, res.columns[i].type, res.columns[i].name)) {
                row.push_back(std::move(*c));
            } else {
                row.push_back(std::move(*v));
            }
        }
        const uint64_t off = stmt.offset.value_or(0);
        const bool within_limit = !stmt.limit.has_value() || *stmt.limit > 0;
        if (off == 0 && within_limit) {
            res.rows.push_back(std::move(row));
        }
    }
    return res;
}

Result<SqlResult> ExecuteSelect(const Datastore& db, const SelectStmt& stmt) {
    if (!stmt.table_name.has_value()) {
        return ExecuteSelectNoTable(stmt);
    }

    auto tid = FindTableIdInsensitive(db, *stmt.table_name);
    if (!tid) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", *stmt.table_name);
    }
    const Table* tbl = db.GetTable(*tid);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", *stmt.table_name);
    }
    const TableSchema& schema = tbl->Schema();
    const std::string_view alias = stmt.alias ? std::string_view(*stmt.alias) : std::string_view{};

    if (stmt.where) {
        if (auto r = ValidateExpr(*stmt.where, &schema, alias, /*allow_aggregates=*/false, false); !r) {
            return std::unexpected(r.error());
        }
    }

    bool has_agg = false;
    for (const auto& item : stmt.items) {
        if (!item.star && ExprContainsAggregate(*item.expr)) {
            has_agg = true;
            break;
        }
    }
    if (!has_agg) {
        for (const auto& ob : stmt.order_by) {
            if (ExprContainsAggregate(*ob.expr)) {
                has_agg = true;
                break;
            }
        }
    }

    // -------------------------------------------------------------------------
    // Aggregate Query Execution (whole-table / filtered -> 1 result row)
    // -------------------------------------------------------------------------
    if (has_agg) {
        SqlResult res;
        res.kind = SqlResultKind::Rows;
        res.mutated = false;

        std::vector<const Expr*> agg_exprs;
        std::vector<std::string> agg_aliases;
        for (const auto& item : stmt.items) {
            if (item.star) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Cannot select '*' alongside aggregate functions");
            }
            if (auto r = ValidateExpr(*item.expr, &schema, alias,
                                      /*allow_aggregates=*/true,
                                      /*forbid_bare_columns=*/true); !r) {
                return std::unexpected(r.error());
            }
            auto ct = InferExprType(*item.expr, &schema, alias);
            if (!ct) return std::unexpected(ct.error());
            std::string cname = item.alias.value_or(FormatExpr(*item.expr));
            res.columns.push_back(SqlColumn{cname, *ct});
            agg_aliases.push_back(std::move(cname));
            CollectAggregates(*item.expr, agg_exprs);
        }

        for (const auto& ob : stmt.order_by) {
            if (!TryOrderByOrdinal(*ob.expr, res.columns.size()).has_value()) {
                if (auto r = ValidateExpr(*ob.expr, &schema, alias,
                                          /*allow_aggregates=*/true,
                                          /*forbid_bare_columns=*/true,
                                          &agg_aliases); !r) {
                    return std::unexpected(r.error());
                }
            }
        }

        std::vector<AggAccumulator> accs;
        accs.reserve(agg_exprs.size());
        for (const Expr* ae : agg_exprs) {
            const auto& agg = std::get<AggregateExpr>(ae->node);
            auto rt = InferExprType(*ae, &schema, alias);
            if (!rt) return std::unexpected(rt.error());
            accs.emplace_back(agg.func, agg.distinct, *rt);
        }

        // O(1) fast path for COUNT(*) without WHERE
        bool used_fast_count = false;
        if (!stmt.where && !agg_exprs.empty()) {
            bool all_count_star = true;
            for (const Expr* ae : agg_exprs) {
                const auto& agg = std::get<AggregateExpr>(ae->node);
                if (!agg.star) {
                    all_count_star = false;
                    break;
                }
            }
            if (all_count_star) {
                const uint64_t cnt = db.TableRowCount(*tid);
                std::vector<std::pair<const Expr*, Value>> agg_vals;
                agg_vals.reserve(agg_exprs.size());
                for (const Expr* ae : agg_exprs) {
                    agg_vals.emplace_back(ae, Value{static_cast<int64_t>(cnt)});
                }
                EvalContext post_ctx{&schema, alias, {}, &agg_vals, nullptr, true};
                std::vector<Value> out_row;
                out_row.reserve(stmt.items.size());
                for (size_t i = 0; i < stmt.items.size(); ++i) {
                    auto v = EvalExpr(*stmt.items[i].expr, post_ctx);
                    if (!v) return std::unexpected(v.error());
                    if (auto c = CoerceValueToType(*v, res.columns[i].type, res.columns[i].name)) {
                        out_row.push_back(std::move(*c));
                    } else {
                        out_row.push_back(std::move(*v));
                    }
                }
                const uint64_t off = stmt.offset.value_or(0);
                if (off == 0 && (!stmt.limit.has_value() || *stmt.limit > 0)) {
                    res.rows.push_back(std::move(out_row));
                }
                used_fast_count = true;
            }
        }

        if (!used_fast_count) {
            const QueryPlan plan = PlanQuery(*tbl, alias, stmt.where.get());
            std::vector<uint8_t> row_buf;
            Result<void> scan_err{};

            auto scan_res = ExecutePlannedScan(db, *tid, plan, [&](const Table& t, RowPointer ptr) {
                const BlobStore& bs = db.BlobsForTable(t);
                row_buf.clear();
                t.ReadRowWbinAppend(ptr, bs, row_buf);

                auto vals = DecodeWbinRowToValues(schema, row_buf);
                if (!vals) {
                    scan_err = std::unexpected(vals.error());
                    return false;
                }
                EvalContext ctx{&schema, alias, *vals, nullptr, nullptr, false};
                if (plan.HasResidualFilter()) {
                    auto match = EvalResidualFilter(plan, ctx);
                    if (!match) {
                        scan_err = std::unexpected(match.error());
                        return false;
                    }
                    if (!*match) return true;
                }

                for (size_t ai = 0; ai < agg_exprs.size(); ++ai) {
                    const auto& agg = std::get<AggregateExpr>(agg_exprs[ai]->node);
                    if (agg.star) {
                        accs[ai].UpdateStar();
                    } else {
                        auto av = EvalExpr(*agg.arg, ctx);
                        if (!av) {
                            scan_err = std::unexpected(av.error());
                            return false;
                        }
                        if (auto ur = accs[ai].Update(*av); !ur) {
                            scan_err = std::unexpected(ur.error());
                            return false;
                        }
                    }
                }
                return true;
            });

            if (!scan_res) return std::unexpected(scan_res.error());
            if (!scan_err) return std::unexpected(scan_err.error());

            std::vector<std::pair<const Expr*, Value>> agg_vals;
            agg_vals.reserve(agg_exprs.size());
            for (size_t ai = 0; ai < agg_exprs.size(); ++ai) {
                auto fv = accs[ai].Finalize();
                if (!fv) return std::unexpected(fv.error());
                agg_vals.emplace_back(agg_exprs[ai], std::move(*fv));
            }

            EvalContext post_ctx{&schema, alias, {}, &agg_vals, nullptr, true};
            std::vector<Value> out_row;
            out_row.reserve(stmt.items.size());
            for (size_t i = 0; i < stmt.items.size(); ++i) {
                auto v = EvalExpr(*stmt.items[i].expr, post_ctx);
                if (!v) return std::unexpected(v.error());
                if (auto c = CoerceValueToType(*v, res.columns[i].type, res.columns[i].name)) {
                    out_row.push_back(std::move(*c));
                } else {
                    out_row.push_back(std::move(*v));
                }
            }

            const uint64_t off = stmt.offset.value_or(0);
            if (off == 0 && (!stmt.limit.has_value() || *stmt.limit > 0)) {
                res.rows.push_back(std::move(out_row));
            }
        }
        return res;
    }

    // -------------------------------------------------------------------------
    // Standard Row Query Execution
    // -------------------------------------------------------------------------
    struct ProjectedCol {
        bool direct_col{false};
        ColId col_id{kInvalidColId};
        const Expr* expr{nullptr};
        ColumnType type{ColumnType::String};
        std::string alias_name;
    };

    SqlResult res;
    res.kind = SqlResultKind::Rows;
    res.mutated = false;

    std::vector<ProjectedCol> projections;
    std::vector<std::string> select_alias_names;

    for (const auto& item : stmt.items) {
        if (item.star) {
            for (ColId c = 0; c < static_cast<ColId>(schema.columns.size()); ++c) {
                const auto& col = schema.columns[c];
                res.columns.push_back(SqlColumn{col.name, col.type});
                projections.push_back(ProjectedCol{true, c, nullptr, col.type, col.name});
                select_alias_names.push_back(col.name);
            }
        } else {
            if (auto r = ValidateExpr(*item.expr, &schema, alias, false, false); !r) {
                return std::unexpected(r.error());
            }
            auto ct = InferExprType(*item.expr, &schema, alias);
            if (!ct) return std::unexpected(ct.error());

            std::string col_name;
            bool is_direct = false;
            ColId direct_cid = kInvalidColId;
            if (const auto* cref = std::get_if<ColumnRefExpr>(&item.expr->node)) {
                auto cid = FindColumnIdInsensitive(schema, cref->column);
                if (cid) {
                    is_direct = true;
                    direct_cid = *cid;
                    col_name = item.alias.value_or(schema.columns[*cid].name);
                }
            }
            if (col_name.empty()) {
                col_name = item.alias.value_or(FormatExpr(*item.expr));
            }

            res.columns.push_back(SqlColumn{col_name, *ct});
            projections.push_back(ProjectedCol{is_direct, direct_cid, item.expr.get(), *ct, col_name});
            select_alias_names.push_back(col_name);
        }
    }

    // Validate ORDER BY expressions (supporting ordinals, aliases, and table columns)
    std::vector<std::optional<size_t>> order_ordinals;
    order_ordinals.reserve(stmt.order_by.size());
    for (const auto& ob : stmt.order_by) {
        auto ord = TryOrderByOrdinal(*ob.expr, res.columns.size());
        if (!ord.has_value()) {
            if (auto r = ValidateExpr(*ob.expr, &schema, alias, false, false, &select_alias_names); !r) {
                return std::unexpected(r.error());
            }
        }
        order_ordinals.push_back(ord);
    }

    // Early zero-limit short-circuit (after validation!)
    if (stmt.limit.has_value() && *stmt.limit == 0) {
        return res;
    }

    const bool has_order = !stmt.order_by.empty();
    const bool can_early_stop = !has_order && !stmt.distinct && stmt.limit.has_value();
    uint64_t early_stop_count = std::numeric_limits<uint64_t>::max();
    if (can_early_stop) {
        const uint64_t off = stmt.offset.value_or(0);
        if (*stmt.limit <= std::numeric_limits<uint64_t>::max() - off) {
            early_stop_count = off + *stmt.limit;
        }
    }

    const QueryPlan plan = PlanQuery(*tbl, alias, stmt.where.get());
    std::vector<std::vector<Value>> sort_keys;
    std::vector<uint8_t> row_buf;
    std::vector<std::pair<std::string_view, Value>> alias_bindings;
    Result<void> scan_err{};

    auto scan_res = ExecutePlannedScan(db, *tid, plan, [&](const Table& t, RowPointer ptr) {
        const BlobStore& bs = db.BlobsForTable(t);
        row_buf.clear();
        t.ReadRowWbinAppend(ptr, bs, row_buf);

        auto vals = DecodeWbinRowToValues(schema, row_buf);
        if (!vals) {
            scan_err = std::unexpected(vals.error());
            return false;
        }

        EvalContext ctx{&schema, alias, *vals, nullptr, nullptr, false};
        if (plan.HasResidualFilter()) {
            auto match = EvalResidualFilter(plan, ctx);
            if (!match) {
                scan_err = std::unexpected(match.error());
                return false;
            }
            if (!*match) return true;
        }

        std::vector<Value> proj_row;
        proj_row.reserve(projections.size());
        for (size_t i = 0; i < projections.size(); ++i) {
            const auto& p = projections[i];
            if (p.direct_col) {
                proj_row.push_back((*vals)[p.col_id]);
            } else {
                auto ev = EvalExpr(*p.expr, ctx);
                if (!ev) {
                    scan_err = std::unexpected(ev.error());
                    return false;
                }
                if (auto coerced = CoerceValueToType(*ev, p.type, p.alias_name)) {
                    proj_row.push_back(std::move(*coerced));
                } else {
                    proj_row.push_back(std::move(*ev));
                }
            }
        }

        if (has_order) {
            alias_bindings.clear();
            alias_bindings.reserve(projections.size());
            for (size_t i = 0; i < projections.size(); ++i) {
                alias_bindings.emplace_back(projections[i].alias_name, proj_row[i]);
            }
            EvalContext ob_ctx{&schema, alias, *vals, nullptr, &alias_bindings, false};

            std::vector<Value> sk;
            sk.reserve(stmt.order_by.size());
            for (size_t k = 0; k < stmt.order_by.size(); ++k) {
                if (order_ordinals[k].has_value()) {
                    sk.push_back(proj_row[*order_ordinals[k]]);
                } else {
                    auto kv = EvalExpr(*stmt.order_by[k].expr, ob_ctx);
                    if (!kv) {
                        scan_err = std::unexpected(kv.error());
                        return false;
                    }
                    sk.push_back(std::move(*kv));
                }
            }
            sort_keys.push_back(std::move(sk));
        }

        res.rows.push_back(std::move(proj_row));
        if (can_early_stop && res.rows.size() >= early_stop_count) {
            return false;
        }
        return true;
    });

    if (!scan_res) return std::unexpected(scan_res.error());
    if (!scan_err) return std::unexpected(scan_err.error());

    // Apply ORDER BY
    if (has_order && res.rows.size() > 1) {
        std::vector<size_t> indices(res.rows.size());
        std::iota(indices.begin(), indices.end(), size_t{0});
        std::stable_sort(indices.begin(), indices.end(), [&](size_t a, size_t b) {
            for (size_t k = 0; k < stmt.order_by.size(); ++k) {
                const int cmp = CompareValuesForSort(
                    sort_keys[a][k], sort_keys[b][k],
                    stmt.order_by[k].desc, stmt.order_by[k].nulls_first);
                if (cmp != 0) return cmp < 0;
            }
            return false;
        });

        std::vector<std::vector<Value>> sorted;
        sorted.reserve(res.rows.size());
        for (size_t idx : indices) {
            sorted.push_back(std::move(res.rows[idx]));
        }
        res.rows = std::move(sorted);
    }

    // Apply DISTINCT
    if (stmt.distinct && res.rows.size() > 1) {
        std::vector<std::vector<Value>> unique_rows;
        unique_rows.reserve(res.rows.size());
        for (auto& row : res.rows) {
            bool dup = false;
            for (const auto& existing : unique_rows) {
                if (existing.size() != row.size()) continue;
                bool eq = true;
                for (size_t c = 0; c < row.size(); ++c) {
                    if (!ValuesEqualForDistinct(existing[c], row[c])) {
                        eq = false;
                        break;
                    }
                }
                if (eq) {
                    dup = true;
                    break;
                }
            }
            if (!dup) unique_rows.push_back(std::move(row));
        }
        res.rows = std::move(unique_rows);
    }

    // Apply OFFSET and LIMIT
    const uint64_t off = stmt.offset.value_or(0);
    if (off >= res.rows.size()) {
        res.rows.clear();
    } else if (off > 0) {
        res.rows.erase(res.rows.begin(), res.rows.begin() + static_cast<std::ptrdiff_t>(off));
    }
    if (stmt.limit.has_value() && *stmt.limit < res.rows.size()) {
        res.rows.resize(static_cast<size_t>(*stmt.limit));
    }

    return res;
}

// -----------------------------------------------------------------------------
// Introspection & EXPLAIN Executors
// -----------------------------------------------------------------------------
SqlResult ExecuteShowTables(const Datastore& db, const ShowTablesStmt& stmt) {
    SqlResult res;
    res.kind = SqlResultKind::Rows;
    res.mutated = false;
    res.columns = {
        {"id",      ColumnType::U32},
        {"name",    ColumnType::String},
        {"rows",    ColumnType::U64},
        {"columns", ColumnType::U32},
        {"indexes", ColumnType::U32},
    };
    const auto schemas = stmt.system_only ? db.ListSystemSchemas() : db.ListSchemas(false);
    for (const TableSchema* s : schemas) {
        if (!s) continue;
        res.rows.push_back({
            Value{static_cast<uint32_t>(s->id)},
            Value{s->name},
            Value{db.TableRowCount(s->id)},
            Value{static_cast<uint32_t>(s->columns.size())},
            Value{static_cast<uint32_t>(s->indexes.size())},
        });
    }
    return res;
}

Result<SqlResult> ExecuteDescribe(const Datastore& db, const DescribeStmt& stmt) {
    auto tid = FindTableIdInsensitive(db, stmt.table_name);
    if (!tid) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    const Table* tbl = db.GetTable(*tid);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }

    SqlResult res;
    res.kind = SqlResultKind::Rows;
    res.mutated = false;
    res.columns = {
        {"column",      ColumnType::String},
        {"type",        ColumnType::String},
        {"nullable",    ColumnType::Bool},
        {"primary_key", ColumnType::Bool},
        {"auto_inc",    ColumnType::Bool},
    };
    for (const auto& c : tbl->Schema().columns) {
        res.rows.push_back({
            Value{c.name},
            Value{std::string(ColumnTypeName(c.type))},
            Value{c.nullable},
            Value{c.primary_key},
            Value{c.auto_inc},
        });
    }
    return res;
}

Result<SqlResult> ExecuteShowIndexes(const Datastore& db, const ShowIndexesStmt& stmt) {
    auto tid = FindTableIdInsensitive(db, stmt.table_name);
    if (!tid) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    const Table* tbl = db.GetTable(*tid);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    const TableSchema& schema = tbl->Schema();

    SqlResult res;
    res.kind = SqlResultKind::Rows;
    res.mutated = false;
    res.columns = {
        {"id",     ColumnType::U32},
        {"name",   ColumnType::String},
        {"column", ColumnType::String},
        {"kind",   ColumnType::String},
    };
    for (const auto& idx : schema.indexes) {
        const TypedIndex* live = tbl->GetIndexById(idx.id);
        const IndexKind eff_kind = live ? live->Def().kind : idx.kind;
        res.rows.push_back({
            Value{static_cast<uint32_t>(idx.id)},
            Value{idx.name},
            Value{schema.columns[idx.col_id].name},
            Value{std::string(IndexKindName(eff_kind))},
        });
    }
    return res;
}

Result<SqlResult> ExecuteShowCreateTable(const Datastore& db, const ShowCreateTableStmt& stmt) {
    auto tid = FindTableIdInsensitive(db, stmt.table_name);
    if (!tid) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    const Table* tbl = db.GetTable(*tid);
    if (!tbl) {
        return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", stmt.table_name);
    }
    const TableSchema& schema = tbl->Schema();

    std::string ddl = "CREATE TABLE " + schema.name + " (";
    for (size_t i = 0; i < schema.columns.size(); ++i) {
        if (i > 0) ddl += ", ";
        const auto& c = schema.columns[i];
        ddl += c.name + " " + UpperTypeSqlName(c.type);
        if (c.primary_key) ddl += " PRIMARY KEY";
        if (c.auto_inc) ddl += " AUTO_INCREMENT";
        if (c.auto_inc && c.nullable) ddl += " NULL";
        if (!c.nullable && !c.primary_key) ddl += " NOT NULL";
    }
    ddl += ")";

    for (const auto& idx : schema.indexes) {
        if (schema.primary_key_index && idx.id == *schema.primary_key_index) continue;
        const TypedIndex* live = tbl->GetIndexById(idx.id);
        const IndexKind eff_kind = live ? live->Def().kind : idx.kind;
        ddl += "; CREATE ";
        if (IsUniqueIndexKind(eff_kind)) ddl += "UNIQUE ";
        ddl += "INDEX " + idx.name + " ON " + schema.name + " (" +
               schema.columns[idx.col_id].name + ") USING ";
        switch (eff_kind) {
            case IndexKind::UniqueDirect: ddl += "DIRECT"; break;
            case IndexKind::UniqueHash:
            case IndexKind::Hash:         ddl += "HASH"; break;
            case IndexKind::UniqueBTree:
            case IndexKind::BTree:        ddl += "BTREE"; break;
        }
    }

    SqlResult res;
    res.kind = SqlResultKind::Rows;
    res.mutated = false;
    res.columns = {
        {"table",      ColumnType::String},
        {"create_sql", ColumnType::String},
    };
    res.rows.push_back({Value{schema.name}, Value{std::move(ddl)}});
    return res;
}

Result<SqlResult> ExecuteExplain(const Datastore& db, const ExplainStmt& stmt) {
    SqlResult res;
    res.kind = SqlResultKind::Rows;
    res.mutated = false;
    res.columns = {
        {"step",   ColumnType::String},
        {"detail", ColumnType::String},
    };

    auto add_step = [&](std::string step, std::string detail) {
        res.rows.push_back({Value{std::move(step)}, Value{std::move(detail)}});
    };

    auto append_scan_steps = [&](const Table& tbl, std::string_view alias, const Expr* where) {
        const QueryPlan plan = PlanQuery(tbl, alias, where);
        add_step("Access", std::format("{} on table '{}'", plan.AccessPathName(), tbl.Name()));
        if (plan.kind != AccessKind::FullTableScan) {
            add_step("Index", plan.IndexPredicateDetail());
        }
        if (plan.HasResidualFilter()) {
            add_step("Filter", plan.ResidualFilterDetail());
        }
    };

    if (const auto* sel = std::get_if<SelectStmt>(&stmt.target)) {
        if (!sel->table_name.has_value()) {
            add_step("Access", "Constant Row (no table)");
            if (sel->where) add_step("Filter", FormatExpr(*sel->where));
        } else {
            auto tid = FindTableIdInsensitive(db, *sel->table_name);
            if (!tid) {
                return MAKE_ERROR(ErrorCode::TableDoesNotExist,
                                  "Table '{}' does not exist", *sel->table_name);
            }
            const Table* tbl = db.GetTable(*tid);
            if (!tbl) {
                return MAKE_ERROR(ErrorCode::TableDoesNotExist,
                                  "Table '{}' does not exist", *sel->table_name);
            }
            const TableSchema& schema = tbl->Schema();
            const std::string_view alias = sel->alias ? std::string_view(*sel->alias) : std::string_view{};
            if (sel->where) {
                if (auto r = ValidateExpr(*sel->where, &schema, alias, false, false); !r) {
                    return std::unexpected(r.error());
                }
            }
            append_scan_steps(*tbl, alias, sel->where.get());
        }

        // Projection / Aggregate summary
        std::string proj;
        bool has_agg = false;
        for (size_t i = 0; i < sel->items.size(); ++i) {
            if (i > 0) proj += ", ";
            if (sel->items[i].star) {
                proj += "*";
            } else {
                if (ExprContainsAggregate(*sel->items[i].expr)) has_agg = true;
                proj += FormatExpr(*sel->items[i].expr);
                if (sel->items[i].alias) proj += " AS " + *sel->items[i].alias;
            }
        }
        if (has_agg) {
            add_step("Aggregate", proj);
        } else {
            add_step("Project", proj);
        }

        if (!sel->order_by.empty()) {
            std::string sort_str;
            for (size_t i = 0; i < sel->order_by.size(); ++i) {
                if (i > 0) sort_str += ", ";
                sort_str += FormatExpr(*sel->order_by[i].expr);
                sort_str += sel->order_by[i].desc ? " DESC" : " ASC";
            }
            add_step("Sort", std::move(sort_str));
        }

        if (sel->limit.has_value() || sel->offset.has_value()) {
            std::string lim;
            if (sel->limit.has_value()) lim += std::format("limit={}", *sel->limit);
            if (sel->offset.has_value()) {
                if (!lim.empty()) lim += ", ";
                lim += std::format("offset={}", *sel->offset);
            }
            add_step("Limit", std::move(lim));
        }
        return res;
    }

    if (const auto* upd = std::get_if<UpdateStmt>(&stmt.target)) {
        auto tid = FindTableIdInsensitive(db, upd->table_name);
        if (!tid) {
            return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", upd->table_name);
        }
        const Table* tbl = db.GetTable(*tid);
        if (!tbl) {
            return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", upd->table_name);
        }
        const std::string_view alias = upd->alias ? std::string_view(*upd->alias) : std::string_view{};
        if (upd->where) {
            if (auto r = ValidateExpr(*upd->where, &tbl->Schema(), alias, false, false); !r) {
                return std::unexpected(r.error());
            }
        }
        append_scan_steps(*tbl, alias, upd->where.get());
        std::string sets;
        for (size_t i = 0; i < upd->assignments.size(); ++i) {
            if (i > 0) sets += ", ";
            sets += upd->assignments[i].column + " = " + FormatExpr(*upd->assignments[i].value);
        }
        add_step("Update", std::move(sets));
        return res;
    }

    if (const auto* del = std::get_if<DeleteStmt>(&stmt.target)) {
        auto tid = FindTableIdInsensitive(db, del->table_name);
        if (!tid) {
            return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", del->table_name);
        }
        const Table* tbl = db.GetTable(*tid);
        if (!tbl) {
            return MAKE_ERROR(ErrorCode::TableDoesNotExist, "Table '{}' does not exist", del->table_name);
        }
        const std::string_view alias = del->alias ? std::string_view(*del->alias) : std::string_view{};
        if (del->where) {
            if (auto r = ValidateExpr(*del->where, &tbl->Schema(), alias, false, false); !r) {
                return std::unexpected(r.error());
            }
        }
        append_scan_steps(*tbl, alias, del->where.get());
        add_step("Delete", std::format("table '{}'", tbl->Name()));
        return res;
    }

    return MAKE_ERROR(ErrorCode::Internal, "Unhandled EXPLAIN target");
}

Result<SqlResult> ExecuteStatement(Datastore& db, const Statement& stmt, const SqlExecuteOptions& opts) {
    return std::visit(
        [&](const auto& node) -> Result<SqlResult> {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, CreateTableStmt>)     return ExecuteCreateTable(db, node);
            else if constexpr (std::is_same_v<T, DropTableStmt>)  return ExecuteDropTable(db, node);
            else if constexpr (std::is_same_v<T, AlterTableStmt>) return ExecuteAlterTable(db, node);
            else if constexpr (std::is_same_v<T, CreateIndexStmt>) return ExecuteCreateIndex(db, node);
            else if constexpr (std::is_same_v<T, DropIndexStmt>)  return ExecuteDropIndex(db, node);
            else if constexpr (std::is_same_v<T, TruncateStmt>)   return ExecuteTruncate(db, node);
            else if constexpr (std::is_same_v<T, InsertStmt>)     return ExecuteInsert(db, node, opts);
            else if constexpr (std::is_same_v<T, UpdateStmt>)     return ExecuteUpdate(db, node, opts);
            else if constexpr (std::is_same_v<T, DeleteStmt>)     return ExecuteDelete(db, node, opts);
            else if constexpr (std::is_same_v<T, SelectStmt>)     return ExecuteSelect(db, node);
            else if constexpr (std::is_same_v<T, ShowTablesStmt>) return ExecuteShowTables(db, node);
            else if constexpr (std::is_same_v<T, DescribeStmt>)   return ExecuteDescribe(db, node);
            else if constexpr (std::is_same_v<T, ShowIndexesStmt>) return ExecuteShowIndexes(db, node);
            else if constexpr (std::is_same_v<T, ShowCreateTableStmt>) return ExecuteShowCreateTable(db, node);
            else if constexpr (std::is_same_v<T, ExplainStmt>)    return ExecuteExplain(db, node);
        },
        stmt.node);
}

} // namespace

// =============================================================================
// Public Entry Point
// =============================================================================
Result<SqlResult> SqlFrontend::Execute(Datastore& db, std::string_view sql, SqlExecuteOptions opts) {
    auto stmts = sql::ParseSql(sql);
    if (!stmts) return std::unexpected(stmts.error());

    if (!opts.allow_drop_table || !opts.allow_admin_ddl) {
        for (const auto& stmt : *stmts) {
            if (std::holds_alternative<sql::DropTableStmt>(stmt.node)) {
                return MAKE_ERROR(ErrorCode::AccessDenied, "Admin authentication required for DROP TABLE");
            }
            if (!opts.allow_admin_ddl &&
                (std::holds_alternative<sql::TruncateStmt>(stmt.node) ||
                 std::holds_alternative<sql::AlterTableStmt>(stmt.node) ||
                 std::holds_alternative<sql::DropIndexStmt>(stmt.node))) {
                return MAKE_ERROR(ErrorCode::AccessDenied,
                                  "Admin authentication required for destructive DDL/TRUNCATE");
            }
            if (!opts.allow_admin_ddl) {
                if (const auto* ins = std::get_if<sql::InsertStmt>(&stmt.node);
                    ins && IsReservedSystemTableName(ins->table_name)) {
                    return MAKE_ERROR(ErrorCode::AccessDenied,
                                      "Admin authentication required to write system table '{}'",
                                      kSystemModulesTableName);
                }
                if (const auto* upd = std::get_if<sql::UpdateStmt>(&stmt.node);
                    upd && IsReservedSystemTableName(upd->table_name)) {
                    return MAKE_ERROR(ErrorCode::AccessDenied,
                                      "Admin authentication required to update system table '{}'",
                                      kSystemModulesTableName);
                }
                if (const auto* del = std::get_if<sql::DeleteStmt>(&stmt.node);
                    del && IsReservedSystemTableName(del->table_name)) {
                    return MAKE_ERROR(ErrorCode::AccessDenied,
                                      "Admin authentication required to delete from system table '{}'",
                                      kSystemModulesTableName);
                }
            }
        }
    }

    if (stmts->empty()) {
        return MakeMessageResult("OK", false);
    }

    bool any_mutated = false;
    SqlResult last;
    for (const auto& stmt : *stmts) {
        auto res = ExecuteStatement(db, stmt, opts);
        if (!res) return std::unexpected(res.error());
        if (res->mutated) any_mutated = true;
        last = std::move(*res);
    }
    last.mutated = any_mutated;
    return last;
}

} // namespace database
