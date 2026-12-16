#include "planner.hpp"
#include "lexer.hpp"

#include <utility>

namespace database::sql {

namespace {

void FlattenAnd(const Expr* expr, std::vector<const Expr*>& out) {
    if (!expr) return;
    if (const auto* bin = std::get_if<BinaryExpr>(&expr->node)) {
        if (bin->op == BinaryOp::And) {
            FlattenAnd(bin->lhs.get(), out);
            FlattenAnd(bin->rhs.get(), out);
            return;
        }
    }
    out.push_back(expr);
}

std::optional<ColId> MatchColumnRef(const Expr& expr,
                                    const TableSchema& schema,
                                    std::string_view table_alias) noexcept {
    const auto* ref = std::get_if<ColumnRefExpr>(&expr.node);
    if (!ref) return std::nullopt;
    if (ref->table.has_value()) {
        const bool ok_alias = !table_alias.empty() && AsciiIEquals(*ref->table, table_alias);
        const bool ok_table = AsciiIEquals(*ref->table, schema.name);
        if (!ok_alias && !ok_table) return std::nullopt;
    }
    return FindColumnIdInsensitive(schema, ref->column);
}

BinaryOp FlipCompOp(BinaryOp op) noexcept {
    switch (op) {
        case BinaryOp::Lt: return BinaryOp::Gt;
        case BinaryOp::Le: return BinaryOp::Ge;
        case BinaryOp::Gt: return BinaryOp::Lt;
        case BinaryOp::Ge: return BinaryOp::Le;
        default:           return op;
    }
}

int PointIndexRank(IndexKind kind) noexcept {
    switch (kind) {
        case IndexKind::UniqueDirect: return 0;
        case IndexKind::UniqueHash:   return 1;
        case IndexKind::UniqueBTree:  return 2;
        case IndexKind::Hash:         return 3;
        case IndexKind::BTree:        return 4;
    }
    return 5;
}

int RangeIndexRank(IndexKind kind) noexcept {
    switch (kind) {
        case IndexKind::UniqueDirect: return 0;
        case IndexKind::UniqueBTree:  return 1;
        case IndexKind::BTree:        return 2;
        default:                      return 3;
    }
}

IndexKind EffectiveIndexKind(const Table& table, const IndexDef& def) noexcept {
    if (const TypedIndex* tidx = table.GetIndexById(def.id)) {
        return tidx->Def().kind;
    }
    return def.kind;
}

struct EqCandidate {
    size_t conjunct_idx{0};
    ColId col_id{kInvalidColId};
    OwnedKey key;
};

struct BoundCandidate {
    size_t conjunct_idx{0};
    ColId col_id{kInvalidColId};
    bool has_lo{false};
    OwnedKey lo;
    bool lo_inc{false};
    bool has_hi{false};
    OwnedKey hi;
    bool hi_inc{false};
};

} // namespace

std::string_view IndexKindName(IndexKind kind) noexcept {
    switch (kind) {
        case IndexKind::UniqueDirect: return "UniqueDirect";
        case IndexKind::UniqueHash:   return "UniqueHash";
        case IndexKind::Hash:         return "Hash";
        case IndexKind::UniqueBTree:  return "UniqueBTree";
        case IndexKind::BTree:        return "BTree";
    }
    return "Unknown";
}

bool QueryPlan::IsEmptyRange() const noexcept {
    if (kind != AccessKind::IndexRange) return false;
    if (!lo_key.has_value() || !hi_key.has_value()) return false;
    const int cmp = CompareOwnedKeys(*lo_key, *hi_key);
    return cmp > 0 || (cmp == 0 && !(lo_inc && hi_inc));
}

std::string QueryPlan::AccessPathName() const {
    switch (kind) {
        case AccessKind::FullTableScan:
            return "Full Table Scan";
        case AccessKind::IndexPoint:
            switch (index_kind) {
                case IndexKind::UniqueDirect: return "UniqueDirectIndex Point Lookup";
                case IndexKind::UniqueHash:   return "UniqueHashIndex Point Lookup";
                case IndexKind::Hash:         return "HashIndex Point Lookup";
                case IndexKind::UniqueBTree:  return "UniqueBTree Point Lookup";
                case IndexKind::BTree:        return "BTree Point Lookup";
            }
            return "Index Point Lookup";
        case AccessKind::IndexRange:
            switch (index_kind) {
                case IndexKind::UniqueDirect: return "UniqueDirectIndex Range Scan";
                case IndexKind::UniqueBTree:  return "UniqueBTree Range Scan";
                case IndexKind::BTree:        return "BTree Range Scan";
                default:                      return "Index Range Scan";
            }
    }
    return "Full Table Scan";
}

std::string QueryPlan::IndexPredicateDetail() const {
    if (kind == AccessKind::IndexPoint) {
        return index_name + " (" + index_col_name + " = " + point_key.Format() + ")";
    }
    if (kind == AccessKind::IndexRange) {
        std::string cond;
        if (lo_key.has_value() && hi_key.has_value()) {
            cond = lo_key->Format() + (lo_inc ? " <= " : " < ") + index_col_name +
                   (hi_inc ? " <= " : " < ") + hi_key->Format();
        } else if (lo_key.has_value()) {
            cond = index_col_name + (lo_inc ? " >= " : " > ") + lo_key->Format();
        } else if (hi_key.has_value()) {
            cond = index_col_name + (hi_inc ? " <= " : " < ") + hi_key->Format();
        }
        return index_name + " (" + cond + ")";
    }
    return {};
}

std::string QueryPlan::ResidualFilterDetail() const {
    std::string out;
    for (size_t i = 0; i < residual_conjuncts.size(); ++i) {
        if (i > 0) out += " AND ";
        out += FormatExpr(*residual_conjuncts[i]);
    }
    return out;
}

QueryPlan PlanQuery(const Table& table, std::string_view table_alias, const Expr* where) {
    QueryPlan plan;
    if (!where) return plan;

    std::vector<const Expr*> conjuncts;
    FlattenAnd(where, conjuncts);

    const TableSchema& schema = table.Schema();
    if (schema.indexes.empty()) {
        plan.residual_conjuncts = std::move(conjuncts);
        return plan;
    }

    std::vector<EqCandidate> eq_cands;
    std::vector<BoundCandidate> range_cands;

    for (size_t ci = 0; ci < conjuncts.size(); ++ci) {
        const Expr* c = conjuncts[ci];

        if (const auto* bin = std::get_if<BinaryExpr>(&c->node)) {
            if (bin->op != BinaryOp::Eq && bin->op != BinaryOp::Lt &&
                bin->op != BinaryOp::Le && bin->op != BinaryOp::Gt &&
                bin->op != BinaryOp::Ge) {
                continue;
            }

            std::optional<ColId> col_id;
            std::optional<Value> const_val;
            BinaryOp op = bin->op;

            if (auto cid = MatchColumnRef(*bin->lhs, schema, table_alias)) {
                if (auto cv = TryEvalConstExpr(*bin->rhs)) {
                    col_id = cid;
                    const_val = std::move(cv);
                }
            }
            if (!col_id.has_value()) {
                if (auto cid = MatchColumnRef(*bin->rhs, schema, table_alias)) {
                    if (auto cv = TryEvalConstExpr(*bin->lhs)) {
                        col_id = cid;
                        const_val = std::move(cv);
                        op = FlipCompOp(bin->op);
                    }
                }
            }
            if (!col_id.has_value() || !const_val.has_value()) continue;

            const ColumnType col_type = schema.columns[*col_id].type;
            auto key_opt = TryValueToExactKey(*const_val, col_type);
            if (!key_opt) continue;

            if (op == BinaryOp::Eq) {
                eq_cands.push_back(EqCandidate{ci, *col_id, std::move(*key_opt)});
            } else {
                BoundCandidate bc;
                bc.conjunct_idx = ci;
                bc.col_id = *col_id;
                if (op == BinaryOp::Gt || op == BinaryOp::Ge) {
                    bc.has_lo = true;
                    bc.lo = std::move(*key_opt);
                    bc.lo_inc = (op == BinaryOp::Ge);
                } else {
                    bc.has_hi = true;
                    bc.hi = std::move(*key_opt);
                    bc.hi_inc = (op == BinaryOp::Le);
                }
                range_cands.push_back(std::move(bc));
            }
        } else if (const auto* btw = std::get_if<BetweenExpr>(&c->node)) {
            if (btw->negated) continue;
            auto cid = MatchColumnRef(*btw->operand, schema, table_alias);
            if (!cid) continue;
            auto lo_val = TryEvalConstExpr(*btw->lo);
            auto hi_val = TryEvalConstExpr(*btw->hi);
            if (!lo_val || !hi_val) continue;
            const ColumnType col_type = schema.columns[*cid].type;
            auto lo_key = TryValueToExactKey(*lo_val, col_type);
            auto hi_key = TryValueToExactKey(*hi_val, col_type);
            if (!lo_key || !hi_key) continue;

            BoundCandidate bc;
            bc.conjunct_idx = ci;
            bc.col_id = *cid;
            bc.has_lo = true;
            bc.lo = std::move(*lo_key);
            bc.lo_inc = true;
            bc.has_hi = true;
            bc.hi = std::move(*hi_key);
            bc.hi_inc = true;
            range_cands.push_back(std::move(bc));
        }
    }

    // 1. Prefer Equality (Point Lookup): UniqueDirect -> UniqueHash -> UniqueBTree -> Hash -> BTree
    bool found_point = false;
    int best_point_rank = 100;
    size_t best_eq_idx = 0;
    size_t best_point_schema_idx = 0;
    IndexKind best_point_kind = IndexKind::BTree;

    for (size_t ei = 0; ei < eq_cands.size(); ++ei) {
        const auto& eq = eq_cands[ei];
        for (size_t si = 0; si < schema.indexes.size(); ++si) {
            const auto& idx_def = schema.indexes[si];
            if (idx_def.col_id != eq.col_id) continue;
            const IndexKind eff_kind = EffectiveIndexKind(table, idx_def);
            const int rank = PointIndexRank(eff_kind);
            if (!found_point || rank < best_point_rank) {
                found_point = true;
                best_point_rank = rank;
                best_eq_idx = ei;
                best_point_schema_idx = si;
                best_point_kind = eff_kind;
            }
        }
    }

    if (found_point) {
        const auto& idx_def = schema.indexes[best_point_schema_idx];
        const auto& eq = eq_cands[best_eq_idx];
        plan.kind = AccessKind::IndexPoint;
        plan.index_id = idx_def.id;
        plan.index_kind = best_point_kind;
        plan.index_name = idx_def.name;
        plan.index_col = idx_def.col_id;
        plan.index_col_name = schema.columns[idx_def.col_id].name;
        plan.point_key = eq.key;
        for (size_t ci = 0; ci < conjuncts.size(); ++ci) {
            if (ci != eq.conjunct_idx) {
                plan.residual_conjuncts.push_back(conjuncts[ci]);
            }
        }
        return plan;
    }

    // 2. Range Scan on any ordered index (SupportsRangeScan)
    struct BestRange {
        bool found{false};
        bool both_bounds{false};
        int rank{100};
        size_t schema_idx{0};
        IndexKind eff_kind{IndexKind::BTree};
        std::optional<OwnedKey> lo;
        bool lo_inc{false};
        std::optional<OwnedKey> hi;
        bool hi_inc{false};
        std::vector<size_t> consumed;
    } best_range;

    for (size_t si = 0; si < schema.indexes.size(); ++si) {
        const auto& idx_def = schema.indexes[si];
        const IndexKind eff_kind = EffectiveIndexKind(table, idx_def);
        if (!SupportsRangeScan(eff_kind)) continue;

        std::optional<OwnedKey> lo;
        bool lo_inc = false;
        std::optional<OwnedKey> hi;
        bool hi_inc = false;
        std::vector<size_t> consumed;

        for (const auto& rc : range_cands) {
            if (rc.col_id != idx_def.col_id) continue;
            consumed.push_back(rc.conjunct_idx);

            if (rc.has_lo) {
                if (!lo.has_value()) {
                    lo = rc.lo;
                    lo_inc = rc.lo_inc;
                } else {
                    const int cmp = CompareOwnedKeys(rc.lo, *lo);
                    if (cmp > 0) {
                        lo = rc.lo;
                        lo_inc = rc.lo_inc;
                    } else if (cmp == 0) {
                        lo_inc = lo_inc && rc.lo_inc;
                    }
                }
            }
            if (rc.has_hi) {
                if (!hi.has_value()) {
                    hi = rc.hi;
                    hi_inc = rc.hi_inc;
                } else {
                    const int cmp = CompareOwnedKeys(rc.hi, *hi);
                    if (cmp < 0) {
                        hi = rc.hi;
                        hi_inc = rc.hi_inc;
                    } else if (cmp == 0) {
                        hi_inc = hi_inc && rc.hi_inc;
                    }
                }
            }
        }

        if (consumed.empty()) continue;

        const bool both = lo.has_value() && hi.has_value();
        const int rank = RangeIndexRank(eff_kind);
        const bool better = !best_range.found ||
                            (both && !best_range.both_bounds) ||
                            (both == best_range.both_bounds && rank < best_range.rank);
        if (better) {
            best_range.found = true;
            best_range.both_bounds = both;
            best_range.rank = rank;
            best_range.schema_idx = si;
            best_range.eff_kind = eff_kind;
            best_range.lo = std::move(lo);
            best_range.lo_inc = lo_inc;
            best_range.hi = std::move(hi);
            best_range.hi_inc = hi_inc;
            best_range.consumed = std::move(consumed);
        }
    }

    if (best_range.found) {
        const auto& idx_def = schema.indexes[best_range.schema_idx];
        plan.kind = AccessKind::IndexRange;
        plan.index_id = idx_def.id;
        plan.index_kind = best_range.eff_kind;
        plan.index_name = idx_def.name;
        plan.index_col = idx_def.col_id;
        plan.index_col_name = schema.columns[idx_def.col_id].name;
        plan.lo_key = std::move(best_range.lo);
        plan.lo_inc = best_range.lo_inc;
        plan.hi_key = std::move(best_range.hi);
        plan.hi_inc = best_range.hi_inc;

        for (size_t ci = 0; ci < conjuncts.size(); ++ci) {
            bool was_consumed = false;
            for (size_t cidx : best_range.consumed) {
                if (cidx == ci) {
                    was_consumed = true;
                    break;
                }
            }
            if (!was_consumed) {
                plan.residual_conjuncts.push_back(conjuncts[ci]);
            }
        }
        return plan;
    }

    // 3. Fallback: Full Table Scan
    plan.kind = AccessKind::FullTableScan;
    plan.residual_conjuncts = std::move(conjuncts);
    return plan;
}

Result<void> ExecutePlannedScan(const Datastore& db,
                                TableId tid,
                                const QueryPlan& plan,
                                const std::function<bool(const Table&, RowPointer)>& fn) {
    switch (plan.kind) {
        case AccessKind::FullTableScan:
            return db.ScanTable(tid, fn);
        case AccessKind::IndexPoint:
            return db.ScanIndexPoint(tid, plan.index_id, plan.point_key.View(), fn);
        case AccessKind::IndexRange: {
            if (plan.IsEmptyRange()) return {};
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
            return db.ScanIndexRange(tid, plan.index_id, lo_ptr, plan.lo_inc, hi_ptr, plan.hi_inc, fn);
        }
    }
    return {};
}

Result<bool> EvalResidualFilter(const QueryPlan& plan, const EvalContext& ctx) {
    for (const Expr* conj : plan.residual_conjuncts) {
        auto ok = EvalPredicate(*conj, ctx);
        if (!ok) return std::unexpected(ok.error());
        if (!*ok) return false;
    }
    return true;
}

} // namespace database::sql
