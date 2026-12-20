#include "parser.hpp"

#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <limits>
#include <string>

namespace database::sql {

namespace {

enum class Prec : uint8_t {
    None = 0,
    Or = 1,
    And = 2,
    Not = 3,
    Compare = 4,
    Additive = 5,
    Multiplicative = 6,
    Unary = 7,
};

bool IsContextualIdent(TokenKind k) noexcept {
    switch (k) {
        case TokenKind::Ident:
        case TokenKind::QuotedIdent:
        case TokenKind::KwKey:
        case TokenKind::KwCount:
        case TokenKind::KwSum:
        case TokenKind::KwMin:
        case TokenKind::KwMax:
        case TokenKind::KwAvg:
        case TokenKind::KwBool:
        case TokenKind::KwBoolean:
        case TokenKind::KwI32:
        case TokenKind::KwInt:
        case TokenKind::KwInt32:
        case TokenKind::KwI64:
        case TokenKind::KwInteger:
        case TokenKind::KwBigint:
        case TokenKind::KwInt64:
        case TokenKind::KwU32:
        case TokenKind::KwUint:
        case TokenKind::KwUint32:
        case TokenKind::KwU64:
        case TokenKind::KwUint64:
        case TokenKind::KwF32:
        case TokenKind::KwFloat:
        case TokenKind::KwF64:
        case TokenKind::KwDouble:
        case TokenKind::KwPrecision:
        case TokenKind::KwReal:
        case TokenKind::KwText:
        case TokenKind::KwString:
        case TokenKind::KwVarchar:
        case TokenKind::KwBlob:
        case TokenKind::KwBytes:
        case TokenKind::KwBytea:
        case TokenKind::KwBtree:
        case TokenKind::KwHash:
        case TokenKind::KwDirect:
        case TokenKind::KwFirst:
        case TokenKind::KwLast:
        case TokenKind::KwNulls:
        case TokenKind::KwColumn:
        case TokenKind::KwTable:
        case TokenKind::KwTables:
        case TokenKind::KwIndex:
        case TokenKind::KwIndexes:
        case TokenKind::KwDesc:
        case TokenKind::KwAsc:
        case TokenKind::KwShow:
        case TokenKind::KwDescribe:
        case TokenKind::KwExplain:
        case TokenKind::KwTruncate:
        case TokenKind::KwRename:
        case TokenKind::KwAdd:
            return true;
        default:
            return false;
    }
}

Result<Value> ParseIntToken(const Token& tok) {
    int64_t sv = 0;
    const char* begin = tok.text.data();
    const char* end = begin + tok.text.size();
    auto res = std::from_chars(begin, end, sv, 10);
    if (res.ec == std::errc{} && res.ptr == end) {
        return Value{sv};
    }
    uint64_t uv = 0;
    auto ures = std::from_chars(begin, end, uv, 10);
    if (ures.ec == std::errc{} && ures.ptr == end) {
        return Value{uv};
    }
    return MAKE_ERROR(ErrorCode::InvalidArgument,
                      "Integer literal '{}' out of range at offset {}", tok.text, tok.offset);
}

Result<Value> ParseHexToken(const Token& tok) {
    if (tok.text.size() <= 2) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Invalid hex literal '{}' at offset {}", tok.text, tok.offset);
    }
    uint64_t uv = 0;
    const char* begin = tok.text.data() + 2;
    const char* end = tok.text.data() + tok.text.size();
    auto res = std::from_chars(begin, end, uv, 16);
    if (res.ec != std::errc{} || res.ptr != end) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Hex literal '{}' out of range at offset {}", tok.text, tok.offset);
    }
    if (uv <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        return Value{static_cast<int64_t>(uv)};
    }
    return Value{uv};
}

Result<Value> ParseFloatToken(const Token& tok) {
    std::string buf(tok.text);
    errno = 0;
    char* endptr = nullptr;
    const double val = std::strtod(buf.c_str(), &endptr);
    if (errno == ERANGE || endptr != buf.c_str() + buf.size()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Invalid float literal '{}' at offset {}", tok.text, tok.offset);
    }
    return Value{val};
}

class Parser {
public:
    explicit Parser(const std::vector<Token>& tokens) noexcept : tokens_(tokens) {}

    Result<std::vector<Statement>> ParseAll() {
        std::vector<Statement> stmts;
        while (true) {
            while (Match(TokenKind::Semicolon)) {}
            if (IsEof()) break;

            auto stmt = ParseStatement();
            if (!stmt) return std::unexpected(stmt.error());
            stmts.push_back(std::move(*stmt));

            if (!IsEof() && !Match(TokenKind::Semicolon)) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Unexpected token '{}' at offset {}; expected ';'",
                                  Peek().text, Peek().offset);
            }
        }
        return stmts;
    }

private:
    static constexpr int kMaxExprDepth = 128;

    const Token& Peek(size_t lookahead = 0) const noexcept {
        const size_t idx = pos_ + lookahead;
        if (idx >= tokens_.size()) return tokens_.back();
        return tokens_[idx];
    }

    const Token& Advance() noexcept {
        const Token& t = Peek();
        if (pos_ + 1 < tokens_.size()) ++pos_;
        return t;
    }

    bool IsEof() const noexcept { return Peek().kind == TokenKind::Eof; }

    bool Check(TokenKind k) const noexcept { return Peek().kind == k; }

    bool Match(TokenKind k) noexcept {
        if (Check(k)) {
            Advance();
            return true;
        }
        return false;
    }

    Result<void> Expect(TokenKind k, std::string_view expected_desc) {
        if (Match(k)) return {};
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Expected {} at offset {}, got '{}'",
                          expected_desc, Peek().offset,
                          IsEof() ? std::string_view("<EOF>") : Peek().text);
    }

    Result<std::string> ParseIdent(std::string_view what = "identifier") {
        const Token& t = Peek();
        if (t.kind == TokenKind::QuotedIdent) {
            Advance();
            return UnescapeQuotedIdent(t.text);
        }
        if (IsContextualIdent(t.kind)) {
            Advance();
            return std::string(t.text);
        }
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Expected {} at offset {}, got '{}'",
                          what, t.offset,
                          IsEof() ? std::string_view("<EOF>") : t.text);
    }

    Result<std::optional<std::string>> ParseOptionalAliasChecked() {
        if (Match(TokenKind::KwAs)) {
            auto id = ParseIdent("alias");
            if (!id) return std::unexpected(id.error());
            return std::optional<std::string>(std::move(*id));
        }
        if (Check(TokenKind::Ident)) {
            return std::optional<std::string>(std::string(Advance().text));
        }
        if (Check(TokenKind::QuotedIdent)) {
            return std::optional<std::string>(UnescapeQuotedIdent(Advance().text));
        }
        return std::optional<std::string>(std::nullopt);
    }

    bool MatchKeywordCI(std::string_view word) noexcept {
        const Token& t = Peek();
        if (t.kind != TokenKind::Ident || t.text.size() != word.size()) return false;
        for (size_t i = 0; i < word.size(); ++i) {
            if (static_cast<char>(std::toupper(static_cast<unsigned char>(t.text[i]))) !=
                static_cast<char>(std::toupper(static_cast<unsigned char>(word[i])))) {
                return false;
            }
        }
        Advance();
        return true;
    }

    Result<ColumnType> ParseColumnType() {
        const Token& t = Advance();
        switch (t.kind) {
            case TokenKind::KwBool:
            case TokenKind::KwBoolean:
                return ColumnType::Bool;
            case TokenKind::KwI32:
            case TokenKind::KwInt:
            case TokenKind::KwInt32:
                return MatchKeywordCI("UNSIGNED") ? ColumnType::U32 : ColumnType::I32;
            case TokenKind::KwI64:
            case TokenKind::KwInteger:
            case TokenKind::KwBigint:
            case TokenKind::KwInt64:
                return MatchKeywordCI("UNSIGNED") ? ColumnType::U64 : ColumnType::I64;
            case TokenKind::KwU32:
            case TokenKind::KwUint:
            case TokenKind::KwUint32:
                return ColumnType::U32;
            case TokenKind::KwU64:
            case TokenKind::KwUint64:
                return ColumnType::U64;
            case TokenKind::KwF32:
            case TokenKind::KwFloat:
                return ColumnType::F32;
            case TokenKind::KwF64:
            case TokenKind::KwReal:
                return ColumnType::F64;
            case TokenKind::KwDouble:
                (void)Match(TokenKind::KwPrecision);
                return ColumnType::F64;
            case TokenKind::KwText:
            case TokenKind::KwString:
                return ColumnType::String;
            case TokenKind::KwVarchar:
                if (Match(TokenKind::LParen)) {
                    if (!Check(TokenKind::IntLiteral)) {
                        return MAKE_ERROR(ErrorCode::InvalidArgument,
                                          "Expected VARCHAR length at offset {}", Peek().offset);
                    }
                    Advance();
                    if (auto r = Expect(TokenKind::RParen, "')'"); !r) {
                        return std::unexpected(r.error());
                    }
                }
                return ColumnType::String;
            case TokenKind::KwBlob:
            case TokenKind::KwBytes:
            case TokenKind::KwBytea:
                return ColumnType::Bytes;
            default:
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Unknown column type '{}' at offset {}",
                                  t.kind == TokenKind::Eof ? std::string_view("<EOF>") : t.text,
                                  t.offset);
        }
    }

    Result<uint64_t> ParseNonNegativeU64(std::string_view what) {
        const Token& t = Peek();
        if (t.kind == TokenKind::IntLiteral) {
            Advance();
            uint64_t v = 0;
            const char* begin = t.text.data();
            const char* end = begin + t.text.size();
            auto res = std::from_chars(begin, end, v, 10);
            if (res.ec != std::errc{} || res.ptr != end) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "{} value '{}' out of range at offset {}", what, t.text, t.offset);
            }
            return v;
        }
        if (t.kind == TokenKind::HexLiteral) {
            Advance();
            auto hv = ParseHexToken(t);
            if (!hv) return std::unexpected(hv.error());
            if (const auto* iv = std::get_if<int64_t>(&*hv)) {
                return static_cast<uint64_t>(*iv);
            }
            return std::get<uint64_t>(*hv);
        }
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Expected non-negative integer for {} at offset {}, got '{}'",
                          what, t.offset, IsEof() ? std::string_view("<EOF>") : t.text);
    }

    // -------------------------------------------------------------------------
    // Statement Dispatch
    // -------------------------------------------------------------------------
    Result<Statement> ParseStatement() {
        switch (Peek().kind) {
            case TokenKind::KwCreate:   return ParseCreate();
            case TokenKind::KwDrop:     return ParseDrop();
            case TokenKind::KwAlter:    return ParseAlterTable();
            case TokenKind::KwTruncate: return ParseTruncate();
            case TokenKind::KwInsert:   return ParseInsert();
            case TokenKind::KwUpdate: {
                auto u = ParseUpdate();
                if (!u) return std::unexpected(u.error());
                return Statement(std::move(*u));
            }
            case TokenKind::KwDelete: {
                auto d = ParseDelete();
                if (!d) return std::unexpected(d.error());
                return Statement(std::move(*d));
            }
            case TokenKind::KwSelect: {
                auto s = ParseSelect();
                if (!s) return std::unexpected(s.error());
                return Statement(std::move(*s));
            }
            case TokenKind::KwShow:     return ParseShow();
            case TokenKind::KwDescribe:
            case TokenKind::KwDesc:     return ParseDescribe();
            case TokenKind::KwExplain:  return ParseExplain();
            default:
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Unexpected token '{}' at offset {}",
                                  Peek().text, Peek().offset);
        }
    }

    // -------------------------------------------------------------------------
    // DDL Parsers
    // -------------------------------------------------------------------------
    Result<Statement> ParseCreate() {
        Advance(); // CREATE
        if (Match(TokenKind::KwTable)) {
            return ParseCreateTable();
        }
        bool unique = Match(TokenKind::KwUnique);
        if (Match(TokenKind::KwIndex)) {
            return ParseCreateIndex(unique);
        }
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Expected TABLE or [UNIQUE] INDEX after CREATE at offset {}", Peek().offset);
    }

    Result<Statement> ParseCreateTable() {
        CreateTableStmt stmt;
        if (Match(TokenKind::KwIf)) {
            if (auto r = Expect(TokenKind::KwNot, "NOT"); !r) return std::unexpected(r.error());
            if (auto r = Expect(TokenKind::KwExists, "EXISTS"); !r) return std::unexpected(r.error());
            stmt.if_not_exists = true;
        }

        auto tname = ParseIdent("table name");
        if (!tname) return std::unexpected(tname.error());
        stmt.table_name = std::move(*tname);

        if (auto r = Expect(TokenKind::LParen, "'('"); !r) return std::unexpected(r.error());

        if (Check(TokenKind::RParen)) {
            return MAKE_ERROR(ErrorCode::InvalidArgument,
                              "CREATE TABLE '{}' must define at least one column", stmt.table_name);
        }

        do {
            // Table-level PRIMARY KEY (col)
            if (Check(TokenKind::KwPrimary) && Peek(1).kind == TokenKind::KwKey) {
                Advance(); // PRIMARY
                Advance(); // KEY
                if (auto r = Expect(TokenKind::LParen, "'('"); !r) return std::unexpected(r.error());
                auto pk_col = ParseIdent("primary key column name");
                if (!pk_col) return std::unexpected(pk_col.error());
                if (Check(TokenKind::Comma)) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Composite primary keys are not supported (at offset {})",
                                      Peek().offset);
                }
                if (auto r = Expect(TokenKind::RParen, "')'"); !r) return std::unexpected(r.error());
                if (stmt.table_pk_col.has_value()) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Multiple table-level PRIMARY KEY constraints in '{}'",
                                      stmt.table_name);
                }
                stmt.table_pk_col = std::move(*pk_col);
                continue;
            }

            // Table-level UNIQUE (col)
            if (Check(TokenKind::KwUnique) && Peek(1).kind == TokenKind::LParen) {
                Advance(); // UNIQUE
                Advance(); // (
                auto uq_col = ParseIdent("unique column name");
                if (!uq_col) return std::unexpected(uq_col.error());
                if (Check(TokenKind::Comma)) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Composite UNIQUE constraints are not supported (at offset {})",
                                      Peek().offset);
                }
                if (auto r = Expect(TokenKind::RParen, "')'"); !r) return std::unexpected(r.error());
                stmt.table_unique_cols.push_back(std::move(*uq_col));
                continue;
            }

            CreateTableStmt::ColSpec col;
            auto cname = ParseIdent("column name");
            if (!cname) return std::unexpected(cname.error());
            col.name = std::move(*cname);

            auto ctype = ParseColumnType();
            if (!ctype) return std::unexpected(ctype.error());
            col.type = *ctype;

            while (!Check(TokenKind::Comma) && !Check(TokenKind::RParen) && !IsEof()) {
                if (Match(TokenKind::KwPrimary)) {
                    if (auto r = Expect(TokenKind::KwKey, "KEY"); !r) return std::unexpected(r.error());
                    col.primary_key = true;
                } else if (Match(TokenKind::KwAutoIncrement)) {
                    col.auto_inc = true;
                } else if (Match(TokenKind::KwNot)) {
                    if (auto r = Expect(TokenKind::KwNull, "NULL"); !r) return std::unexpected(r.error());
                    if (col.explicit_nullable.has_value() && *col.explicit_nullable) {
                        return MAKE_ERROR(ErrorCode::InvalidArgument,
                                          "Conflicting NULL and NOT NULL constraints on column '{}'",
                                          col.name);
                    }
                    col.explicit_nullable = false;
                } else if (Match(TokenKind::KwNull)) {
                    if (col.explicit_nullable.has_value() && !*col.explicit_nullable) {
                        return MAKE_ERROR(ErrorCode::InvalidArgument,
                                          "Conflicting NOT NULL and NULL constraints on column '{}'",
                                          col.name);
                    }
                    col.explicit_nullable = true;
                } else if (Match(TokenKind::KwUnique)) {
                    col.unique = true;
                } else {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Unexpected token '{}' in definition of column '{}' at offset {}",
                                      Peek().text, col.name, Peek().offset);
                }
            }

            stmt.columns.push_back(std::move(col));
        } while (Match(TokenKind::Comma));

        if (auto r = Expect(TokenKind::RParen, "')'"); !r) return std::unexpected(r.error());
        return Statement(std::move(stmt));
    }

    Result<CreateIndexStmt::Method> ParseIndexMethod() {
        const Token& t = Advance();
        switch (t.kind) {
            case TokenKind::KwBtree:  return CreateIndexStmt::Method::BTree;
            case TokenKind::KwHash:   return CreateIndexStmt::Method::Hash;
            case TokenKind::KwDirect: return CreateIndexStmt::Method::Direct;
            default:
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Expected BTREE, HASH, or DIRECT after USING at offset {}, got '{}'",
                                  t.offset, t.kind == TokenKind::Eof ? std::string_view("<EOF>") : t.text);
        }
    }

    Result<Statement> ParseCreateIndex(bool unique) {
        CreateIndexStmt stmt;
        stmt.unique = unique;

        if (Match(TokenKind::KwIf)) {
            if (auto r = Expect(TokenKind::KwNot, "NOT"); !r) return std::unexpected(r.error());
            if (auto r = Expect(TokenKind::KwExists, "EXISTS"); !r) return std::unexpected(r.error());
            stmt.if_not_exists = true;
        }

        auto iname = ParseIdent("index name");
        if (!iname) return std::unexpected(iname.error());
        stmt.index_name = std::move(*iname);

        if (auto r = Expect(TokenKind::KwOn, "ON"); !r) return std::unexpected(r.error());

        auto tname = ParseIdent("table name");
        if (!tname) return std::unexpected(tname.error());
        stmt.table_name = std::move(*tname);

        bool got_using = false;
        if (Match(TokenKind::KwUsing)) {
            auto m = ParseIndexMethod();
            if (!m) return std::unexpected(m.error());
            stmt.method = *m;
            got_using = true;
        }

        if (auto r = Expect(TokenKind::LParen, "'('"); !r) return std::unexpected(r.error());
        auto cname = ParseIdent("column name");
        if (!cname) return std::unexpected(cname.error());
        stmt.col_name = std::move(*cname);
        if (Check(TokenKind::Comma)) {
            return MAKE_ERROR(ErrorCode::InvalidArgument,
                              "Multi-column indexes are not supported (at offset {})", Peek().offset);
        }
        if (auto r = Expect(TokenKind::RParen, "')'"); !r) return std::unexpected(r.error());

        if (Match(TokenKind::KwUsing)) {
            if (got_using) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Duplicate USING clause in CREATE INDEX at offset {}", Peek().offset);
            }
            auto m = ParseIndexMethod();
            if (!m) return std::unexpected(m.error());
            stmt.method = *m;
        }

        return Statement(std::move(stmt));
    }

    Result<Statement> ParseDrop() {
        Advance(); // DROP
        if (Match(TokenKind::KwTable)) {
            DropTableStmt stmt;
            if (Match(TokenKind::KwIf)) {
                if (auto r = Expect(TokenKind::KwExists, "EXISTS"); !r) return std::unexpected(r.error());
                stmt.if_exists = true;
            }
            auto tname = ParseIdent("table name");
            if (!tname) return std::unexpected(tname.error());
            stmt.table_name = std::move(*tname);
            return Statement(std::move(stmt));
        }
        if (Match(TokenKind::KwIndex)) {
            DropIndexStmt stmt;
            if (Match(TokenKind::KwIf)) {
                if (auto r = Expect(TokenKind::KwExists, "EXISTS"); !r) return std::unexpected(r.error());
                stmt.if_exists = true;
            }
            auto iname = ParseIdent("index name");
            if (!iname) return std::unexpected(iname.error());
            stmt.index_name = std::move(*iname);
            if (Match(TokenKind::KwOn)) {
                auto tname = ParseIdent("table name");
                if (!tname) return std::unexpected(tname.error());
                stmt.table_name = std::move(*tname);
            }
            return Statement(std::move(stmt));
        }
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Expected TABLE or INDEX after DROP at offset {}", Peek().offset);
    }

    Result<Statement> ParseAlterTable() {
        Advance(); // ALTER
        if (auto r = Expect(TokenKind::KwTable, "TABLE"); !r) return std::unexpected(r.error());

        AlterTableStmt stmt;
        auto tname = ParseIdent("table name");
        if (!tname) return std::unexpected(tname.error());
        stmt.table_name = std::move(*tname);

        if (Match(TokenKind::KwAdd)) {
            stmt.action = AlterTableStmt::Action::AddColumn;
            (void)Match(TokenKind::KwColumn);
            auto cname = ParseIdent("column name");
            if (!cname) return std::unexpected(cname.error());
            stmt.col_name = std::move(*cname);

            auto ctype = ParseColumnType();
            if (!ctype) return std::unexpected(ctype.error());
            stmt.col_type = *ctype;

            std::optional<bool> explicit_null;
            while (!IsEof() && !Check(TokenKind::Semicolon)) {
                if (Match(TokenKind::KwNot)) {
                    if (auto r = Expect(TokenKind::KwNull, "NULL"); !r) return std::unexpected(r.error());
                    if (explicit_null.has_value() && *explicit_null) {
                        return MAKE_ERROR(ErrorCode::InvalidArgument,
                                          "Conflicting NULL and NOT NULL in ALTER TABLE ADD COLUMN");
                    }
                    explicit_null = false;
                } else if (Match(TokenKind::KwNull)) {
                    if (explicit_null.has_value() && !*explicit_null) {
                        return MAKE_ERROR(ErrorCode::InvalidArgument,
                                          "Conflicting NOT NULL and NULL in ALTER TABLE ADD COLUMN");
                    }
                    explicit_null = true;
                } else if (Match(TokenKind::KwDefault)) {
                    if (stmt.default_expr) {
                        return MAKE_ERROR(ErrorCode::InvalidArgument,
                                          "Duplicate DEFAULT clause in ALTER TABLE ADD COLUMN");
                    }
                    auto def_expr = ParseExpr(Prec::Or);
                    if (!def_expr) return std::unexpected(def_expr.error());
                    stmt.default_expr = std::move(*def_expr);
                } else {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Unexpected token '{}' in ALTER TABLE ADD COLUMN at offset {}",
                                      Peek().text, Peek().offset);
                }
            }
            stmt.col_nullable = explicit_null.value_or(true);
            return Statement(std::move(stmt));
        }

        if (Match(TokenKind::KwDrop)) {
            stmt.action = AlterTableStmt::Action::DropColumn;
            (void)Match(TokenKind::KwColumn);
            auto cname = ParseIdent("column name");
            if (!cname) return std::unexpected(cname.error());
            stmt.col_name = std::move(*cname);
            return Statement(std::move(stmt));
        }

        if (Match(TokenKind::KwRename)) {
            if (Match(TokenKind::KwTo)) {
                stmt.action = AlterTableStmt::Action::RenameTable;
                auto new_t = ParseIdent("new table name");
                if (!new_t) return std::unexpected(new_t.error());
                stmt.new_name = std::move(*new_t);
                return Statement(std::move(stmt));
            }
            stmt.action = AlterTableStmt::Action::RenameColumn;
            (void)Match(TokenKind::KwColumn);
            auto old_c = ParseIdent("column name");
            if (!old_c) return std::unexpected(old_c.error());
            stmt.col_name = std::move(*old_c);
            if (auto r = Expect(TokenKind::KwTo, "TO"); !r) return std::unexpected(r.error());
            auto new_c = ParseIdent("new column name");
            if (!new_c) return std::unexpected(new_c.error());
            stmt.new_name = std::move(*new_c);
            return Statement(std::move(stmt));
        }

        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Expected ADD, DROP, or RENAME after ALTER TABLE '{}' at offset {}",
                          stmt.table_name, Peek().offset);
    }

    Result<Statement> ParseTruncate() {
        Advance(); // TRUNCATE
        (void)Match(TokenKind::KwTable);
        auto tname = ParseIdent("table name");
        if (!tname) return std::unexpected(tname.error());
        return Statement(TruncateStmt{std::move(*tname)});
    }

    // -------------------------------------------------------------------------
    // DML Parsers
    // -------------------------------------------------------------------------
    Result<Statement> ParseInsert() {
        Advance(); // INSERT
        if (auto r = Expect(TokenKind::KwInto, "INTO"); !r) return std::unexpected(r.error());

        InsertStmt stmt;
        auto tname = ParseIdent("table name");
        if (!tname) return std::unexpected(tname.error());
        stmt.table_name = std::move(*tname);

        if (Match(TokenKind::LParen)) {
            do {
                auto cname = ParseIdent("column name");
                if (!cname) return std::unexpected(cname.error());
                stmt.columns.push_back(std::move(*cname));
            } while (Match(TokenKind::Comma));
            if (auto r = Expect(TokenKind::RParen, "')'"); !r) return std::unexpected(r.error());
        }

        if (auto r = Expect(TokenKind::KwValues, "VALUES"); !r) return std::unexpected(r.error());

        do {
            if (auto r = Expect(TokenKind::LParen, "'('"); !r) return std::unexpected(r.error());
            std::vector<ExprPtr> row;
            if (!Check(TokenKind::RParen)) {
                do {
                    auto e = ParseExpr(Prec::Or);
                    if (!e) return std::unexpected(e.error());
                    row.push_back(std::move(*e));
                } while (Match(TokenKind::Comma));
            }
            if (auto r = Expect(TokenKind::RParen, "')'"); !r) return std::unexpected(r.error());
            stmt.rows.push_back(std::move(row));
        } while (Match(TokenKind::Comma));

        return Statement(std::move(stmt));
    }

    Result<UpdateStmt> ParseUpdate() {
        Advance(); // UPDATE
        UpdateStmt stmt;

        auto tname = ParseIdent("table name");
        if (!tname) return std::unexpected(tname.error());
        stmt.table_name = std::move(*tname);

        if (!Check(TokenKind::KwSet)) {
            auto al = ParseOptionalAliasChecked();
            if (!al) return std::unexpected(al.error());
            stmt.alias = std::move(*al);
        }

        if (auto r = Expect(TokenKind::KwSet, "SET"); !r) return std::unexpected(r.error());

        do {
            auto cname = ParseIdent("column name");
            if (!cname) return std::unexpected(cname.error());
            if (auto r = Expect(TokenKind::Eq, "'='"); !r) return std::unexpected(r.error());
            auto val = ParseExpr(Prec::Or);
            if (!val) return std::unexpected(val.error());
            stmt.assignments.push_back(UpdateStmt::Assignment{std::move(*cname), std::move(*val)});
        } while (Match(TokenKind::Comma));

        if (Match(TokenKind::KwWhere)) {
            auto w = ParseExpr(Prec::Or);
            if (!w) return std::unexpected(w.error());
            stmt.where = std::move(*w);
        }

        return stmt;
    }

    Result<DeleteStmt> ParseDelete() {
        Advance(); // DELETE
        if (auto r = Expect(TokenKind::KwFrom, "FROM"); !r) return std::unexpected(r.error());

        DeleteStmt stmt;
        auto tname = ParseIdent("table name");
        if (!tname) return std::unexpected(tname.error());
        stmt.table_name = std::move(*tname);

        if (!Check(TokenKind::KwWhere) && !Check(TokenKind::Semicolon) && !IsEof()) {
            auto al = ParseOptionalAliasChecked();
            if (!al) return std::unexpected(al.error());
            stmt.alias = std::move(*al);
        }

        if (Match(TokenKind::KwWhere)) {
            auto w = ParseExpr(Prec::Or);
            if (!w) return std::unexpected(w.error());
            stmt.where = std::move(*w);
        }

        return stmt;
    }

    // -------------------------------------------------------------------------
    // DQL Parser
    // -------------------------------------------------------------------------
    Result<SelectStmt> ParseSelect() {
        Advance(); // SELECT
        SelectStmt stmt;

        if (Match(TokenKind::KwDistinct)) {
            stmt.distinct = true;
        }

        do {
            if (Match(TokenKind::Star)) {
                stmt.items.push_back(SelectStmt::SelectItem{true, nullptr, std::nullopt});
            } else if (IsContextualIdent(Peek().kind) && Peek(1).kind == TokenKind::Dot &&
                       Peek(2).kind == TokenKind::Star) {
                // table.*
                Advance();
                Advance();
                Advance();
                stmt.items.push_back(SelectStmt::SelectItem{true, nullptr, std::nullopt});
            } else {
                auto expr = ParseExpr(Prec::Or);
                if (!expr) return std::unexpected(expr.error());
                auto alias = ParseOptionalAliasChecked();
                if (!alias) return std::unexpected(alias.error());
                stmt.items.push_back(SelectStmt::SelectItem{false, std::move(*expr), std::move(*alias)});
            }
        } while (Match(TokenKind::Comma));

        if (Match(TokenKind::KwFrom)) {
            auto tname = ParseIdent("table name");
            if (!tname) return std::unexpected(tname.error());
            stmt.table_name = std::move(*tname);

            if (!Check(TokenKind::KwWhere) && !Check(TokenKind::KwOrder) &&
                !Check(TokenKind::KwLimit) && !Check(TokenKind::KwOffset) &&
                !Check(TokenKind::Semicolon) && !IsEof()) {
                auto al = ParseOptionalAliasChecked();
                if (!al) return std::unexpected(al.error());
                stmt.alias = std::move(*al);
            }
        }

        if (Match(TokenKind::KwWhere)) {
            auto w = ParseExpr(Prec::Or);
            if (!w) return std::unexpected(w.error());
            stmt.where = std::move(*w);
        }

        if (Match(TokenKind::KwOrder)) {
            if (auto r = Expect(TokenKind::KwBy, "BY"); !r) return std::unexpected(r.error());
            do {
                auto expr = ParseExpr(Prec::Or);
                if (!expr) return std::unexpected(expr.error());
                SelectStmt::OrderByItem ob;
                ob.expr = std::move(*expr);
                if (Match(TokenKind::KwAsc)) {
                    ob.desc = false;
                } else if (Match(TokenKind::KwDesc)) {
                    ob.desc = true;
                }
                if (Match(TokenKind::KwNulls)) {
                    if (Match(TokenKind::KwFirst)) {
                        ob.nulls_first = true;
                    } else if (Match(TokenKind::KwLast)) {
                        ob.nulls_first = false;
                    } else {
                        return MAKE_ERROR(ErrorCode::InvalidArgument,
                                          "Expected FIRST or LAST after NULLS at offset {}",
                                          Peek().offset);
                    }
                }
                stmt.order_by.push_back(std::move(ob));
            } while (Match(TokenKind::Comma));
        }

        // Allow LIMIT / OFFSET in either order (reject duplicates)
        while (Check(TokenKind::KwLimit) || Check(TokenKind::KwOffset)) {
            if (Match(TokenKind::KwLimit)) {
                if (stmt.limit.has_value()) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument, "Duplicate LIMIT clause");
                }
                auto lim = ParseNonNegativeU64("LIMIT");
                if (!lim) return std::unexpected(lim.error());
                stmt.limit = *lim;
            } else if (Match(TokenKind::KwOffset)) {
                if (stmt.offset.has_value()) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument, "Duplicate OFFSET clause");
                }
                auto off = ParseNonNegativeU64("OFFSET");
                if (!off) return std::unexpected(off.error());
                stmt.offset = *off;
            }
        }

        return stmt;
    }

    // -------------------------------------------------------------------------
    // Introspection & EXPLAIN Parsers
    // -------------------------------------------------------------------------
    Result<Statement> ParseShow() {
        Advance(); // SHOW
        if (Match(TokenKind::KwTables)) {
            return Statement(ShowTablesStmt{false});
        }
        if (Peek().kind == TokenKind::Ident && AsciiIEquals(Peek().text, "SYSTEM")) {
            Advance();
            if (auto r = Expect(TokenKind::KwTables, "TABLES"); !r) return std::unexpected(r.error());
            return Statement(ShowTablesStmt{true});
        }
        if (Match(TokenKind::KwIndexes)) {
            (void)(Match(TokenKind::KwFrom) || Match(TokenKind::KwOn));
            auto tname = ParseIdent("table name");
            if (!tname) return std::unexpected(tname.error());
            return Statement(ShowIndexesStmt{std::move(*tname)});
        }
        if (Match(TokenKind::KwCreate)) {
            if (auto r = Expect(TokenKind::KwTable, "TABLE"); !r) return std::unexpected(r.error());
            auto tname = ParseIdent("table name");
            if (!tname) return std::unexpected(tname.error());
            return Statement(ShowCreateTableStmt{std::move(*tname)});
        }
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Expected TABLES, INDEXES, or CREATE TABLE after SHOW at offset {}",
                          Peek().offset);
    }

    Result<Statement> ParseDescribe() {
        Advance(); // DESCRIBE or DESC
        auto tname = ParseIdent("table name");
        if (!tname) return std::unexpected(tname.error());
        return Statement(DescribeStmt{std::move(*tname)});
    }

    Result<Statement> ParseExplain() {
        Advance(); // EXPLAIN
        if (Check(TokenKind::KwSelect)) {
            auto s = ParseSelect();
            if (!s) return std::unexpected(s.error());
            return Statement(ExplainStmt{std::move(*s)});
        }
        if (Check(TokenKind::KwUpdate)) {
            auto u = ParseUpdate();
            if (!u) return std::unexpected(u.error());
            return Statement(ExplainStmt{std::move(*u)});
        }
        if (Check(TokenKind::KwDelete)) {
            auto d = ParseDelete();
            if (!d) return std::unexpected(d.error());
            return Statement(ExplainStmt{std::move(*d)});
        }
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "EXPLAIN supports SELECT, UPDATE, or DELETE (got '{}' at offset {})",
                          IsEof() ? std::string_view("<EOF>") : Peek().text, Peek().offset);
    }

    // -------------------------------------------------------------------------
    // Pratt Expression Parser
    // -------------------------------------------------------------------------
    Prec InfixPrec() const noexcept {
        switch (Peek().kind) {
            case TokenKind::KwOr:      return Prec::Or;
            case TokenKind::KwAnd:     return Prec::And;
            case TokenKind::Eq:
            case TokenKind::Neq:
            case TokenKind::Lt:
            case TokenKind::Le:
            case TokenKind::Gt:
            case TokenKind::Ge:
            case TokenKind::KwIs:
            case TokenKind::KwLike:
            case TokenKind::KwIn:
            case TokenKind::KwBetween: return Prec::Compare;
            case TokenKind::KwNot: {
                const TokenKind next = Peek(1).kind;
                if (next == TokenKind::KwLike || next == TokenKind::KwIn ||
                    next == TokenKind::KwBetween) {
                    return Prec::Compare;
                }
                return Prec::None;
            }
            case TokenKind::Plus:
            case TokenKind::Minus:
            case TokenKind::Concat:    return Prec::Additive;
            case TokenKind::Star:
            case TokenKind::Slash:
            case TokenKind::Percent:   return Prec::Multiplicative;
            default:                   return Prec::None;
        }
    }

    Result<ExprPtr> ParseExpr(Prec min_prec) {
        struct DepthGuard {
            int& d;
            ~DepthGuard() { --d; }
        } guard{depth_};
        if (++depth_ > kMaxExprDepth) {
            return MAKE_ERROR(ErrorCode::InvalidArgument,
                              "Expression nesting depth limit ({}) exceeded", kMaxExprDepth);
        }

        auto lhs_res = ParsePrefix();
        if (!lhs_res) return std::unexpected(lhs_res.error());
        ExprPtr lhs = std::move(*lhs_res);

        while (static_cast<uint8_t>(InfixPrec()) >= static_cast<uint8_t>(min_prec) &&
               InfixPrec() != Prec::None) {
            const TokenKind kind = Peek().kind;

            // IS [NOT] NULL
            if (kind == TokenKind::KwIs) {
                Advance();
                const bool neg = Match(TokenKind::KwNot);
                if (auto r = Expect(TokenKind::KwNull, "NULL"); !r) return std::unexpected(r.error());
                lhs = MakeExpr(IsNullExpr{std::move(lhs), neg});
                continue;
            }

            // [NOT] LIKE / [NOT] IN / [NOT] BETWEEN
            if (kind == TokenKind::KwNot || kind == TokenKind::KwLike ||
                kind == TokenKind::KwIn || kind == TokenKind::KwBetween) {
                const bool neg = Match(TokenKind::KwNot);
                if (Match(TokenKind::KwLike)) {
                    auto pat = ParseExpr(Prec::Additive);
                    if (!pat) return std::unexpected(pat.error());
                    lhs = MakeExpr(LikeExpr{std::move(lhs), std::move(*pat), neg});
                    continue;
                }
                if (Match(TokenKind::KwIn)) {
                    if (auto r = Expect(TokenKind::LParen, "'('"); !r) return std::unexpected(r.error());
                    std::vector<ExprPtr> items;
                    if (!Check(TokenKind::RParen)) {
                        do {
                            auto item = ParseExpr(Prec::Or);
                            if (!item) return std::unexpected(item.error());
                            items.push_back(std::move(*item));
                        } while (Match(TokenKind::Comma));
                    }
                    if (auto r = Expect(TokenKind::RParen, "')'"); !r) return std::unexpected(r.error());
                    lhs = MakeExpr(InListExpr{std::move(lhs), std::move(items), neg});
                    continue;
                }
                if (Match(TokenKind::KwBetween)) {
                    // Parse bounds at Additive precedence so AND closes BETWEEN instead of being swallowed
                    auto lo = ParseExpr(Prec::Additive);
                    if (!lo) return std::unexpected(lo.error());
                    if (auto r = Expect(TokenKind::KwAnd, "AND"); !r) return std::unexpected(r.error());
                    auto hi = ParseExpr(Prec::Additive);
                    if (!hi) return std::unexpected(hi.error());
                    lhs = MakeExpr(BetweenExpr{std::move(lhs), std::move(*lo), std::move(*hi), neg});
                    continue;
                }
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Expected LIKE, IN, or BETWEEN after NOT at offset {}", Peek().offset);
            }

            // Standard binary operator (left-associative => next min_prec = op_prec + 1)
            const Prec op_prec = InfixPrec();
            Advance();
            BinaryOp bop = BinaryOp::Eq;
            switch (kind) {
                case TokenKind::KwOr:    bop = BinaryOp::Or; break;
                case TokenKind::KwAnd:   bop = BinaryOp::And; break;
                case TokenKind::Eq:      bop = BinaryOp::Eq; break;
                case TokenKind::Neq:     bop = BinaryOp::Neq; break;
                case TokenKind::Lt:      bop = BinaryOp::Lt; break;
                case TokenKind::Le:      bop = BinaryOp::Le; break;
                case TokenKind::Gt:      bop = BinaryOp::Gt; break;
                case TokenKind::Ge:      bop = BinaryOp::Ge; break;
                case TokenKind::Plus:    bop = BinaryOp::Add; break;
                case TokenKind::Minus:   bop = BinaryOp::Sub; break;
                case TokenKind::Concat:  bop = BinaryOp::Concat; break;
                case TokenKind::Star:    bop = BinaryOp::Mul; break;
                case TokenKind::Slash:   bop = BinaryOp::Div; break;
                case TokenKind::Percent: bop = BinaryOp::Mod; break;
                default: break;
            }
            const auto next_prec = static_cast<Prec>(static_cast<uint8_t>(op_prec) + 1);
            auto rhs = ParseExpr(next_prec);
            if (!rhs) return std::unexpected(rhs.error());
            lhs = MakeExpr(BinaryExpr{bop, std::move(lhs), std::move(*rhs)});
        }

        return lhs;
    }

    Result<ExprPtr> ParsePrefix() {
        const Token& t = Peek();

        // Unary operators
        if (Match(TokenKind::KwNot)) {
            auto sub = ParseExpr(Prec::Not);
            if (!sub) return std::unexpected(sub.error());
            return MakeExpr(UnaryExpr{UnaryOp::Not, std::move(*sub)});
        }
        if (Match(TokenKind::Minus)) {
            auto sub = ParseExpr(Prec::Unary);
            if (!sub) return std::unexpected(sub.error());
            return MakeExpr(UnaryExpr{UnaryOp::Neg, std::move(*sub)});
        }
        if (Match(TokenKind::Plus)) {
            auto sub = ParseExpr(Prec::Unary);
            if (!sub) return std::unexpected(sub.error());
            return MakeExpr(UnaryExpr{UnaryOp::Pos, std::move(*sub)});
        }

        // Parenthesized expression
        if (Match(TokenKind::LParen)) {
            auto inner = ParseExpr(Prec::Or);
            if (!inner) return std::unexpected(inner.error());
            if (auto r = Expect(TokenKind::RParen, "')'"); !r) return std::unexpected(r.error());
            return inner;
        }

        // Literals
        if (Match(TokenKind::KwNull)) {
            return MakeExpr(LiteralExpr{Value{std::monostate{}}});
        }
        if (Match(TokenKind::KwTrue)) {
            return MakeExpr(LiteralExpr{Value{true}});
        }
        if (Match(TokenKind::KwFalse)) {
            return MakeExpr(LiteralExpr{Value{false}});
        }
        if (t.kind == TokenKind::IntLiteral) {
            Advance();
            auto v = ParseIntToken(t);
            if (!v) return std::unexpected(v.error());
            return MakeExpr(LiteralExpr{std::move(*v)});
        }
        if (t.kind == TokenKind::HexLiteral) {
            Advance();
            auto v = ParseHexToken(t);
            if (!v) return std::unexpected(v.error());
            return MakeExpr(LiteralExpr{std::move(*v)});
        }
        if (t.kind == TokenKind::FloatLiteral) {
            Advance();
            auto v = ParseFloatToken(t);
            if (!v) return std::unexpected(v.error());
            return MakeExpr(LiteralExpr{std::move(*v)});
        }
        if (t.kind == TokenKind::StringLiteral) {
            Advance();
            return MakeExpr(LiteralExpr{Value{UnescapeStringLiteral(t.text)}});
        }
        if (t.kind == TokenKind::BlobLiteral) {
            Advance();
            auto b = DecodeBlobLiteral(t.text);
            if (!b) return std::unexpected(b.error());
            return MakeExpr(LiteralExpr{Value{std::move(*b)}});
        }

        // Aggregate function calls: COUNT/SUM/MIN/MAX/AVG(...)
        if ((t.kind == TokenKind::KwCount || t.kind == TokenKind::KwSum ||
             t.kind == TokenKind::KwMin || t.kind == TokenKind::KwMax ||
             t.kind == TokenKind::KwAvg) &&
            Peek(1).kind == TokenKind::LParen) {
            Advance(); // func name
            Advance(); // '('
            AggFunc func = AggFunc::Count;
            switch (t.kind) {
                case TokenKind::KwCount: func = AggFunc::Count; break;
                case TokenKind::KwSum:   func = AggFunc::Sum; break;
                case TokenKind::KwMin:   func = AggFunc::Min; break;
                case TokenKind::KwMax:   func = AggFunc::Max; break;
                case TokenKind::KwAvg:   func = AggFunc::Avg; break;
                default: break;
            }
            AggregateExpr agg;
            agg.func = func;
            if (func == AggFunc::Count && Match(TokenKind::Star)) {
                agg.star = true;
            } else {
                agg.distinct = Match(TokenKind::KwDistinct);
                auto arg = ParseExpr(Prec::Or);
                if (!arg) return std::unexpected(arg.error());
                agg.arg = std::move(*arg);
            }
            if (auto r = Expect(TokenKind::RParen, "')'"); !r) return std::unexpected(r.error());
            return MakeExpr(std::move(agg));
        }

        // Column reference: col or table.col
        if (IsContextualIdent(t.kind)) {
            auto first = ParseIdent("column name");
            if (!first) return std::unexpected(first.error());
            if (Match(TokenKind::Dot)) {
                auto second = ParseIdent("column name");
                if (!second) return std::unexpected(second.error());
                return MakeExpr(ColumnRefExpr{std::move(*first), std::move(*second)});
            }
            return MakeExpr(ColumnRefExpr{std::nullopt, std::move(*first)});
        }

        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Expected expression at offset {}, got '{}'",
                          t.offset, IsEof() ? std::string_view("<EOF>") : t.text);
    }

    const std::vector<Token>& tokens_;
    size_t pos_{0};
    int depth_{0};
};

} // namespace

Result<std::vector<Statement>> ParseSql(std::string_view sql) {
    auto toks = Tokenize(sql);
    if (!toks) return std::unexpected(toks.error());
    Parser parser(*toks);
    return parser.ParseAll();
}

} // namespace database::sql
