#ifndef WHISKDB_SQL_LEXER_HPP
#define WHISKDB_SQL_LEXER_HPP

#include "errors.hpp"
#include "store/types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace database::sql {

enum class TokenKind : uint16_t {
    Eof = 0,

    // Identifiers & literals
    Ident,
    QuotedIdent,
    IntLiteral,
    FloatLiteral,
    HexLiteral,
    StringLiteral,
    BlobLiteral,

    // Punctuation & operators
    LParen,      // (
    RParen,      // )
    Comma,       // ,
    Semicolon,   // ;
    Dot,         // .
    Plus,        // +
    Minus,       // -
    Star,        // *
    Slash,       // /
    Percent,     // %
    Concat,      // ||
    Eq,          // =
    Neq,         // != or <>
    Lt,          // <
    Le,          // <=
    Gt,          // >
    Ge,          // >=

    // SQL Keywords (case-insensitive)
    KwSelect,
    KwFrom,
    KwWhere,
    KwOrder,
    KwBy,
    KwAsc,
    KwDesc,
    KwLimit,
    KwOffset,
    KwAs,
    KwDistinct,
    KwInsert,
    KwInto,
    KwValues,
    KwUpdate,
    KwSet,
    KwDelete,
    KwCreate,
    KwDrop,
    KwAlter,
    KwTable,
    KwTables,
    KwColumn,
    KwAdd,
    KwRename,
    KwTo,
    KwIndex,
    KwIndexes,
    KwUnique,
    KwOn,
    KwUsing,
    KwBtree,
    KwHash,
    KwDirect,
    KwTruncate,
    KwIf,
    KwNot,
    KwExists,
    KwPrimary,
    KwKey,
    KwAutoIncrement,
    KwNull,
    KwNulls,
    KwFirst,
    KwLast,
    KwDefault,
    KwAnd,
    KwOr,
    KwIs,
    KwIn,
    KwBetween,
    KwLike,
    KwTrue,
    KwFalse,
    KwShow,
    KwDescribe,
    KwExplain,

    // Aggregate keywords
    KwCount,
    KwSum,
    KwMin,
    KwMax,
    KwAvg,

    // Type keywords
    KwBool,
    KwBoolean,
    KwI32,
    KwInt,
    KwInt32,
    KwI64,
    KwInteger,
    KwBigint,
    KwInt64,
    KwU32,
    KwUint,
    KwUint32,
    KwU64,
    KwUint64,
    KwF32,
    KwFloat,
    KwF64,
    KwDouble,
    KwPrecision,
    KwReal,
    KwText,
    KwString,
    KwVarchar,
    KwBlob,
    KwBytes,
    KwBytea,
};

struct Token {
    TokenKind kind{TokenKind::Eof};
    std::string_view text;
    size_t offset{0};
};

/// Case-insensitive ASCII comparison helpers.
bool AsciiIEquals(std::string_view a, std::string_view b) noexcept;
std::string AsciiToUpper(std::string_view s);

/// Tokenizes SQL input with zero copies into a vector of Tokens ending in Eof.
Result<std::vector<Token>> Tokenize(std::string_view input);

/// Unescapes a single-quoted SQL string literal token (strips outer quotes and converts '' -> ').
std::string UnescapeStringLiteral(std::string_view raw);

/// Unescapes a double-quoted or backtick-quoted SQL identifier token.
std::string UnescapeQuotedIdent(std::string_view raw);

/// Decodes a hex blob literal token X'...' / x'...' into raw bytes.
Result<Blob> DecodeBlobLiteral(std::string_view raw);

} // namespace database::sql

#endif // WHISKDB_SQL_LEXER_HPP
