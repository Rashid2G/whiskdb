#ifndef WHISKDB_SQL_PLANNER_HPP
#define WHISKDB_SQL_PLANNER_HPP

#include "ast.hpp"
#include "eval.hpp"
#include "store/datastore.hpp"
#include "store/table.hpp"
#include "store/types.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace database::sql {

enum class AccessKind : uint8_t {
    FullTableScan = 0,
    IndexPoint    = 1,
    IndexRange    = 2,
};

struct QueryPlan {
    AccessKind kind{AccessKind::FullTableScan};
    IndexId index_id{kInvalidIndexId};
    IndexKind index_kind{IndexKind::BTree};
    std::string index_name;
    ColId index_col{kInvalidColId};
    std::string index_col_name;

    // IndexPoint key
    OwnedKey point_key;

    // IndexRange bounds
    std::optional<OwnedKey> lo_key;
    bool lo_inc{false};
    std::optional<OwnedKey> hi_key;
    bool hi_inc{false};

    // Remaining WHERE conjuncts to check per scanned row
    std::vector<const Expr*> residual_conjuncts;

    bool HasResidualFilter() const noexcept { return !residual_conjuncts.empty(); }
    bool IsEmptyRange() const noexcept;
    std::string AccessPathName() const;
    std::string IndexPredicateDetail() const;
    std::string ResidualFilterDetail() const;
};

/// Inspects WHERE clause conjunctions against table's indexes and builds an optimal access plan.
QueryPlan PlanQuery(const Table& table, std::string_view table_alias, const Expr* where);

/// Executes the scan phase of `plan`, invoking `fn(table_ref, row_ptr) -> bool` for each candidate row.
Result<void> ExecutePlannedScan(const Datastore& db,
                                TableId tid,
                                const QueryPlan& plan,
                                const std::function<bool(const Table&, RowPointer)>& fn);

/// Evaluates all residual conjuncts in `plan` against `ctx`.
Result<bool> EvalResidualFilter(const QueryPlan& plan, const EvalContext& ctx);

/// Human-readable name for IndexKind.
std::string_view IndexKindName(IndexKind kind) noexcept;

} // namespace database::sql

#endif // WHISKDB_SQL_PLANNER_HPP
