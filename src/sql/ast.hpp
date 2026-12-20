#ifndef WHISKDB_SQL_AST_HPP
#define WHISKDB_SQL_AST_HPP

#include "store/types.hpp"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace database::sql {

struct Expr;

/// Owning handle to an AST Expr node (safe to embed inside std::variant before Expr is complete).
struct ExprPtr {
    std::unique_ptr<Expr> ptr;

    ExprPtr() noexcept;
    ExprPtr(std::nullptr_t) noexcept;
    explicit ExprPtr(std::unique_ptr<Expr> p) noexcept;
    ~ExprPtr();
    ExprPtr(ExprPtr&&) noexcept;
    ExprPtr& operator=(ExprPtr&&) noexcept;
    ExprPtr(const ExprPtr&) = delete;
    ExprPtr& operator=(const ExprPtr&) = delete;

    Expr* get() const noexcept { return ptr.get(); }
    Expr* operator->() const noexcept { return ptr.get(); }
    Expr& operator*() const noexcept { return *ptr; }
    explicit operator bool() const noexcept { return static_cast<bool>(ptr); }
    bool operator==(std::nullptr_t) const noexcept { return ptr == nullptr; }
    void reset() noexcept;
};

enum class UnaryOp : uint8_t {
    Pos,
    Neg,
    Not,
};

enum class BinaryOp : uint8_t {
    Add,
    Sub,
    Mul,
    Div,
    Mod,
    Concat,
    Eq,
    Neq,
    Lt,
    Le,
    Gt,
    Ge,
    And,
    Or,
};

enum class AggFunc : uint8_t {
    Count,
    Sum,
    Min,
    Max,
    Avg,
};

struct LiteralExpr {
    Value value;
};

struct ColumnRefExpr {
    std::optional<std::string> table;
    std::string column;
};

struct UnaryExpr {
    UnaryOp op{UnaryOp::Pos};
    ExprPtr operand;
};

struct BinaryExpr {
    BinaryOp op{BinaryOp::Eq};
    ExprPtr lhs;
    ExprPtr rhs;
};

struct IsNullExpr {
    ExprPtr operand;
    bool negated{false};
};

struct LikeExpr {
    ExprPtr operand;
    ExprPtr pattern;
    bool negated{false};
};

struct InListExpr {
    ExprPtr operand;
    std::vector<ExprPtr> items;
    bool negated{false};
};

struct BetweenExpr {
    ExprPtr operand;
    ExprPtr lo;
    ExprPtr hi;
    bool negated{false};
};

struct AggregateExpr {
    AggFunc func{AggFunc::Count};
    ExprPtr arg;
    bool star{false};
    bool distinct{false};
};

struct Expr {
    using Node = std::variant<
        LiteralExpr,
        ColumnRefExpr,
        UnaryExpr,
        BinaryExpr,
        IsNullExpr,
        LikeExpr,
        InListExpr,
        BetweenExpr,
        AggregateExpr>;

    Node node;

    Expr(Expr&&) noexcept = default;
    Expr& operator=(Expr&&) noexcept = default;
    Expr(const Expr&) = delete;
    Expr& operator=(const Expr&) = delete;

    template <typename T>
        requires (!std::same_as<std::remove_cvref_t<T>, Expr>)
    explicit Expr(T&& n) : node(std::forward<T>(n)) {}
};

inline ExprPtr::ExprPtr() noexcept = default;
inline ExprPtr::ExprPtr(std::nullptr_t) noexcept : ptr(nullptr) {}
inline ExprPtr::ExprPtr(std::unique_ptr<Expr> p) noexcept : ptr(std::move(p)) {}
inline ExprPtr::~ExprPtr() = default;
inline ExprPtr::ExprPtr(ExprPtr&&) noexcept = default;
inline ExprPtr& ExprPtr::operator=(ExprPtr&&) noexcept = default;
inline void ExprPtr::reset() noexcept { ptr.reset(); }

template <typename T>
inline ExprPtr MakeExpr(T&& n) {
    return ExprPtr(std::make_unique<Expr>(std::forward<T>(n)));
}

// -----------------------------------------------------------------------------
// Statements
// -----------------------------------------------------------------------------

struct CreateTableStmt {
    struct ColSpec {
        std::string name;
        ColumnType type{ColumnType::I64};
        std::optional<bool> explicit_nullable;
        bool primary_key{false};
        bool auto_inc{false};
        bool unique{false};
    };

    std::string table_name;
    bool if_not_exists{false};
    std::vector<ColSpec> columns;
    std::optional<std::string> table_pk_col;
    std::vector<std::string> table_unique_cols;
};

struct DropTableStmt {
    std::string table_name;
    bool if_exists{false};
};

struct AlterTableStmt {
    enum class Action : uint8_t {
        AddColumn,
        DropColumn,
        RenameTable,
        RenameColumn,
    };

    Action action{Action::AddColumn};
    std::string table_name;
    std::string col_name;
    ColumnType col_type{ColumnType::I64};
    bool col_nullable{true};
    ExprPtr default_expr;
    std::string new_name;
};

struct CreateIndexStmt {
    enum class Method : uint8_t {
        Default,
        BTree,
        Hash,
        Direct,
    };

    std::string index_name;
    std::string table_name;
    std::string col_name;
    bool unique{false};
    bool if_not_exists{false};
    Method method{Method::Default};
};

struct DropIndexStmt {
    std::string index_name;
    std::optional<std::string> table_name;
    bool if_exists{false};
};

struct TruncateStmt {
    std::string table_name;
};

struct InsertStmt {
    std::string table_name;
    std::vector<std::string> columns;
    std::vector<std::vector<ExprPtr>> rows;
};

struct UpdateStmt {
    struct Assignment {
        std::string column;
        ExprPtr value;
    };

    std::string table_name;
    std::optional<std::string> alias;
    std::vector<Assignment> assignments;
    ExprPtr where;
};

struct DeleteStmt {
    std::string table_name;
    std::optional<std::string> alias;
    ExprPtr where;
};

struct SelectStmt {
    struct SelectItem {
        bool star{false};
        ExprPtr expr;
        std::optional<std::string> alias;
    };

    struct OrderByItem {
        ExprPtr expr;
        bool desc{false};
        std::optional<bool> nulls_first;
    };

    bool distinct{false};
    std::vector<SelectItem> items;
    std::optional<std::string> table_name;
    std::optional<std::string> alias;
    ExprPtr where;
    std::vector<OrderByItem> order_by;
    std::optional<uint64_t> limit;
    std::optional<uint64_t> offset;
};

struct ShowTablesStmt {
    bool system_only{false};
};

struct DescribeStmt {
    std::string table_name;
};

struct ShowIndexesStmt {
    std::string table_name;
};

struct ShowCreateTableStmt {
    std::string table_name;
};

struct ExplainStmt {
    std::variant<SelectStmt, UpdateStmt, DeleteStmt> target;
};

struct Statement {
    using Node = std::variant<
        CreateTableStmt,
        DropTableStmt,
        AlterTableStmt,
        CreateIndexStmt,
        DropIndexStmt,
        TruncateStmt,
        InsertStmt,
        UpdateStmt,
        DeleteStmt,
        SelectStmt,
        ShowTablesStmt,
        DescribeStmt,
        ShowIndexesStmt,
        ShowCreateTableStmt,
        ExplainStmt>;

    Node node;

    Statement(Statement&&) noexcept = default;
    Statement& operator=(Statement&&) noexcept = default;
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;

    template <typename T>
        requires (!std::same_as<std::remove_cvref_t<T>, Statement>)
    explicit Statement(T&& n) : node(std::forward<T>(n)) {}
};

} // namespace database::sql

#endif // WHISKDB_SQL_AST_HPP
