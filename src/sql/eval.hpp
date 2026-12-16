#ifndef WHISKDB_SQL_EVAL_HPP
#define WHISKDB_SQL_EVAL_HPP

#include "ast.hpp"
#include "errors.hpp"
#include "store/datastore.hpp"
#include "store/schema.hpp"
#include "store/types.hpp"

#include <compare>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace database::sql {

/// Case-insensitive fallback catalog lookup helpers (exact match first).
std::optional<TableId> FindTableIdInsensitive(const Datastore& db, std::string_view name) noexcept;
std::optional<ColId> FindColumnIdInsensitive(const TableSchema& schema, std::string_view name) noexcept;
std::optional<size_t> FindIndexSlotInsensitive(const TableSchema& schema, std::string_view name) noexcept;

/// Owned typed key backing a KeyView safely (string/bytes buffer stays alive).
struct OwnedKey {
    ColumnType type{ColumnType::U64};
    bool is_null{false};
    union {
        bool b;
        int32_t i32;
        int64_t i64;
        uint32_t u32;
        uint64_t u64;
        float f32;
        double f64;
    } scalar{.u64 = 0};
    std::string str_buf;

    KeyView View() const noexcept;
    std::string Format() const;
};

/// Converts a non-null Value to OwnedKey only if exact & lossless for target_type.
std::optional<OwnedKey> TryValueToExactKey(const Value& val, ColumnType target_type);

/// Compares two non-null OwnedKeys of the same ColumnType (<0, 0, >0).
int CompareOwnedKeys(const OwnedKey& a, const OwnedKey& b) noexcept;

/// Context for evaluating SQL expressions.
struct EvalContext {
    const TableSchema* schema{nullptr};
    std::string_view table_alias;
    std::span<const Value> row;
    const std::vector<std::pair<const Expr*, Value>>* agg_values{nullptr};
    const std::vector<std::pair<std::string_view, Value>>* select_aliases{nullptr};
    bool forbid_bare_columns{false};
};

/// Evaluates an expression against the given row/context.
Result<Value> EvalExpr(const Expr& expr, const EvalContext& ctx);

/// Evaluates a predicate expression (SQL 3-valued logic: only TRUE returns true; FALSE/NULL return false).
Result<bool> EvalPredicate(const Expr& expr, const EvalContext& ctx);

/// Evaluates an expression if it is purely constant (no column refs or aggregates).
std::optional<Value> TryEvalConstExpr(const Expr& expr);

/// Coerces a Value into the exact C++ variant alternative matching col.type (validating NOT NULL & ranges).
Result<Value> CoerceValueForColumn(const Value& val, const ColumnDef& col);

/// Coerces a Value into the exact variant alternative matching target_type (NULL stays NULL).
Result<Value> CoerceValueToType(const Value& val, ColumnType target_type, std::string_view label);

/// Exact SQL comparison of two non-null Values.
Result<std::partial_ordering> CompareValues(const Value& a, const Value& b);

/// Total ordering comparator for ORDER BY (handles NULLs and NaN consistently).
int CompareValuesForSort(const Value& a, const Value& b, bool desc, std::optional<bool> nulls_first) noexcept;

/// Equality check for DISTINCT (treats NULL == NULL).
bool ValuesEqualForDistinct(const Value& a, const Value& b) noexcept;

/// SQL LIKE matching (% = 0..N chars, _ = 1 char).
bool MatchLike(std::string_view text, std::string_view pattern) noexcept;

/// AST helpers.
bool ExprContainsAggregate(const Expr& expr) noexcept;
void CollectAggregates(const Expr& expr, std::vector<const Expr*>& out);
Result<ColumnType> InferExprType(const Expr& expr, const TableSchema* schema, std::string_view table_alias);
std::string FormatExpr(const Expr& expr);
std::string FormatValueForSql(const Value& val);

/// Streaming accumulator for COUNT / SUM / MIN / MAX / AVG.
class AggAccumulator {
public:
    AggAccumulator(AggFunc func, bool distinct, ColumnType result_type) noexcept
        : func_(func), distinct_(distinct), result_type_(result_type) {}

    void UpdateStar() noexcept { ++count_; }
    Result<void> Update(const Value& val);
    Result<Value> Finalize() const;

private:
    AggFunc func_{AggFunc::Count};
    bool distinct_{false};
    ColumnType result_type_{ColumnType::I64};

    int64_t count_{0};
    bool has_value_{false};
    int64_t sum_i64_{0};
    uint64_t sum_u64_{0};
    double sum_f64_{0.0};
    bool use_f64_sum_{false};
    bool use_u64_sum_{false};
    Value extrema_{std::monostate{}};
    std::vector<Value> distinct_seen_;
};

} // namespace database::sql

#endif // WHISKDB_SQL_EVAL_HPP
