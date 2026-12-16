#include "lexer.hpp"

#include <array>

namespace database::sql {

namespace {

inline char ToUpperAscii(char c) noexcept {
    return (c >= 'a' && c <= 'z') ? static_cast<char>(c - ('a' - 'A')) : c;
}

inline bool IsSpace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

inline bool IsDigit(char c) noexcept {
    return c >= '0' && c <= '9';
}

inline bool IsHexDigit(char c) noexcept {
    return IsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

inline int HexValue(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

inline bool IsIdentStart(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

inline bool IsIdentCont(char c) noexcept {
    return IsIdentStart(c) || IsDigit(c) || c == '$';
}

struct KwEntry {
    std::string_view name;
    TokenKind kind;
};

constexpr auto kKeywordTable = std::to_array<KwEntry>({
    {"ADD",            TokenKind::KwAdd},
    {"ALTER",          TokenKind::KwAlter},
    {"AND",            TokenKind::KwAnd},
    {"AS",             TokenKind::KwAs},
    {"ASC",            TokenKind::KwAsc},
    {"AUTOINCREMENT",  TokenKind::KwAutoIncrement},
    {"AUTO_INCREMENT", TokenKind::KwAutoIncrement},
    {"AVG",            TokenKind::KwAvg},
    {"BETWEEN",        TokenKind::KwBetween},
    {"BIGINT",         TokenKind::KwBigint},
    {"BLOB",           TokenKind::KwBlob},
    {"BOOL",           TokenKind::KwBool},
    {"BOOLEAN",        TokenKind::KwBoolean},
    {"BTREE",          TokenKind::KwBtree},
    {"BY",             TokenKind::KwBy},
    {"BYTEA",          TokenKind::KwBytea},
    {"BYTES",          TokenKind::KwBytes},
    {"COLUMN",         TokenKind::KwColumn},
    {"COUNT",          TokenKind::KwCount},
    {"CREATE",         TokenKind::KwCreate},
    {"DEFAULT",        TokenKind::KwDefault},
    {"DELETE",         TokenKind::KwDelete},
    {"DESC",           TokenKind::KwDesc},
    {"DESCRIBE",       TokenKind::KwDescribe},
    {"DIRECT",         TokenKind::KwDirect},
    {"DISTINCT",       TokenKind::KwDistinct},
    {"DOUBLE",         TokenKind::KwDouble},
    {"DROP",           TokenKind::KwDrop},
    {"EXISTS",         TokenKind::KwExists},
    {"EXPLAIN",        TokenKind::KwExplain},
    {"F32",            TokenKind::KwF32},
    {"F64",            TokenKind::KwF64},
    {"FALSE",          TokenKind::KwFalse},
    {"FIRST",          TokenKind::KwFirst},
    {"FLOAT",          TokenKind::KwFloat},
    {"FROM",           TokenKind::KwFrom},
    {"HASH",           TokenKind::KwHash},
    {"I32",            TokenKind::KwI32},
    {"I64",            TokenKind::KwI64},
    {"IF",             TokenKind::KwIf},
    {"IN",             TokenKind::KwIn},
    {"INDEX",          TokenKind::KwIndex},
    {"INDEXES",        TokenKind::KwIndexes},
    {"INSERT",         TokenKind::KwInsert},
    {"INT",            TokenKind::KwInt},
    {"INT32",          TokenKind::KwInt32},
    {"INT64",          TokenKind::KwInt64},
    {"INTEGER",        TokenKind::KwInteger},
    {"INTO",           TokenKind::KwInto},
    {"IS",             TokenKind::KwIs},
    {"KEY",            TokenKind::KwKey},
    {"LAST",           TokenKind::KwLast},
    {"LIKE",           TokenKind::KwLike},
    {"LIMIT",          TokenKind::KwLimit},
    {"MAX",            TokenKind::KwMax},
    {"MIN",            TokenKind::KwMin},
    {"NOT",            TokenKind::KwNot},
    {"NULL",           TokenKind::KwNull},
    {"NULLS",          TokenKind::KwNulls},
    {"OFFSET",         TokenKind::KwOffset},
    {"ON",             TokenKind::KwOn},
    {"OR",             TokenKind::KwOr},
    {"ORDER",          TokenKind::KwOrder},
    {"PRECISION",      TokenKind::KwPrecision},
    {"PRIMARY",        TokenKind::KwPrimary},
    {"REAL",           TokenKind::KwReal},
    {"RENAME",         TokenKind::KwRename},
    {"SELECT",         TokenKind::KwSelect},
    {"SET",            TokenKind::KwSet},
    {"SHOW",           TokenKind::KwShow},
    {"STRING",         TokenKind::KwString},
    {"SUM",            TokenKind::KwSum},
    {"TABLE",          TokenKind::KwTable},
    {"TABLES",         TokenKind::KwTables},
    {"TEXT",           TokenKind::KwText},
    {"TO",             TokenKind::KwTo},
    {"TRUE",           TokenKind::KwTrue},
    {"TRUNCATE",       TokenKind::KwTruncate},
    {"U32",            TokenKind::KwU32},
    {"U64",            TokenKind::KwU64},
    {"UINT",           TokenKind::KwUint},
    {"UINT32",         TokenKind::KwUint32},
    {"UINT64",         TokenKind::KwUint64},
    {"UNIQUE",         TokenKind::KwUnique},
    {"UPDATE",         TokenKind::KwUpdate},
    {"USING",          TokenKind::KwUsing},
    {"VALUES",         TokenKind::KwValues},
    {"VARCHAR",        TokenKind::KwVarchar},
    {"WHERE",          TokenKind::KwWhere},
});

constexpr bool IsKeywordTableSorted() noexcept {
    for (size_t i = 1; i < kKeywordTable.size(); ++i) {
        if (!(kKeywordTable[i - 1].name < kKeywordTable[i].name)) return false;
    }
    return true;
}
static_assert(IsKeywordTableSorted(), "kKeywordTable must be strictly sorted");

int CompareUpper(std::string_view word, std::string_view upper_kw) noexcept {
    const size_t n = (word.size() < upper_kw.size()) ? word.size() : upper_kw.size();
    for (size_t i = 0; i < n; ++i) {
        const unsigned char a = static_cast<unsigned char>(ToUpperAscii(word[i]));
        const unsigned char b = static_cast<unsigned char>(upper_kw[i]);
        if (a < b) return -1;
        if (a > b) return 1;
    }
    if (word.size() < upper_kw.size()) return -1;
    if (word.size() > upper_kw.size()) return 1;
    return 0;
}

TokenKind LookupKeyword(std::string_view word) noexcept {
    size_t lo = 0;
    size_t hi = kKeywordTable.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const int cmp = CompareUpper(word, kKeywordTable[mid].name);
        if (cmp == 0) return kKeywordTable[mid].kind;
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    return TokenKind::Ident;
}

} // namespace

bool AsciiIEquals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (ToUpperAscii(a[i]) != ToUpperAscii(b[i])) return false;
    }
    return true;
}

std::string AsciiToUpper(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        out.push_back(ToUpperAscii(c));
    }
    return out;
}

Result<std::vector<Token>> Tokenize(std::string_view input) {
    std::vector<Token> tokens;
    tokens.reserve(input.size() / 4 + 8);

    size_t pos = 0;
    const size_t len = input.size();

    while (pos < len) {
        const char c = input[pos];

        // Whitespace
        if (IsSpace(c)) {
            ++pos;
            continue;
        }

        // Line comment: -- ...
        if (c == '-' && pos + 1 < len && input[pos + 1] == '-') {
            pos += 2;
            while (pos < len && input[pos] != '\n') ++pos;
            continue;
        }

        // Block comment: /* ... */
        if (c == '/' && pos + 1 < len && input[pos + 1] == '*') {
            const size_t start = pos;
            pos += 2;
            bool closed = false;
            while (pos + 1 < len) {
                if (input[pos] == '*' && input[pos + 1] == '/') {
                    pos += 2;
                    closed = true;
                    break;
                }
                ++pos;
            }
            if (!closed) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Unterminated block comment at offset {}", start);
            }
            continue;
        }

        // Single-quoted string literal: '...' with '' escape
        if (c == '\'') {
            const size_t start = pos++;
            bool closed = false;
            while (pos < len) {
                if (input[pos] == '\'') {
                    if (pos + 1 < len && input[pos + 1] == '\'') {
                        pos += 2; // escaped single quote
                        continue;
                    }
                    ++pos;
                    closed = true;
                    break;
                }
                ++pos;
            }
            if (!closed) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Unterminated string literal at offset {}", start);
            }
            tokens.push_back(Token{TokenKind::StringLiteral, input.substr(start, pos - start), start});
            continue;
        }

        // Hex blob literal: X'...' or x'...'
        if ((c == 'x' || c == 'X') && pos + 1 < len && input[pos + 1] == '\'') {
            const size_t start = pos;
            pos += 2;
            bool closed = false;
            while (pos < len) {
                if (input[pos] == '\'') {
                    ++pos;
                    closed = true;
                    break;
                }
                if (!IsHexDigit(input[pos])) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Invalid hex character '{}' in blob literal at offset {}",
                                      input[pos], pos);
                }
                ++pos;
            }
            if (!closed) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Unterminated hex blob literal at offset {}", start);
            }
            const size_t hex_digits = (pos - start) - 3;
            if ((hex_digits & 1U) != 0) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Hex blob literal must have an even number of hex digits at offset {}",
                                  start);
            }
            tokens.push_back(Token{TokenKind::BlobLiteral, input.substr(start, pos - start), start});
            continue;
        }

        // Quoted identifier: "..." or `...`
        if (c == '"' || c == '`') {
            const char quote = c;
            const size_t start = pos++;
            bool closed = false;
            while (pos < len) {
                if (input[pos] == quote) {
                    if (pos + 1 < len && input[pos + 1] == quote) {
                        pos += 2;
                        continue;
                    }
                    ++pos;
                    closed = true;
                    break;
                }
                ++pos;
            }
            if (!closed) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Unterminated quoted identifier at offset {}", start);
            }
            if (pos - start == 2) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Empty quoted identifier at offset {}", start);
            }
            tokens.push_back(Token{TokenKind::QuotedIdent, input.substr(start, pos - start), start});
            continue;
        }

        // Numeric literal: hex (0x...), integer, or float (including .5)
        if (IsDigit(c) || (c == '.' && pos + 1 < len && IsDigit(input[pos + 1]))) {
            const size_t start = pos;
            if (c == '0' && pos + 1 < len && (input[pos + 1] == 'x' || input[pos + 1] == 'X')) {
                pos += 2;
                const size_t hex_start = pos;
                while (pos < len && IsHexDigit(input[pos])) ++pos;
                if (pos == hex_start) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Invalid hex literal at offset {}", start);
                }
                tokens.push_back(Token{TokenKind::HexLiteral, input.substr(start, pos - start), start});
                continue;
            }

            bool is_float = false;
            while (pos < len && IsDigit(input[pos])) ++pos;
            if (pos < len && input[pos] == '.') {
                is_float = true;
                ++pos;
                while (pos < len && IsDigit(input[pos])) ++pos;
            }
            if (pos < len && (input[pos] == 'e' || input[pos] == 'E')) {
                is_float = true;
                ++pos;
                if (pos < len && (input[pos] == '+' || input[pos] == '-')) ++pos;
                const size_t exp_start = pos;
                while (pos < len && IsDigit(input[pos])) ++pos;
                if (pos == exp_start) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Invalid float exponent at offset {}", start);
                }
            }
            tokens.push_back(Token{
                is_float ? TokenKind::FloatLiteral : TokenKind::IntLiteral,
                input.substr(start, pos - start),
                start,
            });
            continue;
        }

        // Identifier or keyword
        if (IsIdentStart(c)) {
            const size_t start = pos++;
            while (pos < len && IsIdentCont(input[pos])) ++pos;
            const std::string_view word = input.substr(start, pos - start);
            tokens.push_back(Token{LookupKeyword(word), word, start});
            continue;
        }

        // Multi-character operators
        if (c == '|' && pos + 1 < len && input[pos + 1] == '|') {
            tokens.push_back(Token{TokenKind::Concat, input.substr(pos, 2), pos});
            pos += 2;
            continue;
        }
        if (c == '!' && pos + 1 < len && input[pos + 1] == '=') {
            tokens.push_back(Token{TokenKind::Neq, input.substr(pos, 2), pos});
            pos += 2;
            continue;
        }
        if (c == '<') {
            if (pos + 1 < len && input[pos + 1] == '=') {
                tokens.push_back(Token{TokenKind::Le, input.substr(pos, 2), pos});
                pos += 2;
            } else if (pos + 1 < len && input[pos + 1] == '>') {
                tokens.push_back(Token{TokenKind::Neq, input.substr(pos, 2), pos});
                pos += 2;
            } else {
                tokens.push_back(Token{TokenKind::Lt, input.substr(pos, 1), pos});
                ++pos;
            }
            continue;
        }
        if (c == '>') {
            if (pos + 1 < len && input[pos + 1] == '=') {
                tokens.push_back(Token{TokenKind::Ge, input.substr(pos, 2), pos});
                pos += 2;
            } else {
                tokens.push_back(Token{TokenKind::Gt, input.substr(pos, 1), pos});
                ++pos;
            }
            continue;
        }

        // Single-character punctuation & operators
        TokenKind single = TokenKind::Eof;
        switch (c) {
            case '(': single = TokenKind::LParen; break;
            case ')': single = TokenKind::RParen; break;
            case ',': single = TokenKind::Comma; break;
            case ';': single = TokenKind::Semicolon; break;
            case '.': single = TokenKind::Dot; break;
            case '+': single = TokenKind::Plus; break;
            case '-': single = TokenKind::Minus; break;
            case '*': single = TokenKind::Star; break;
            case '/': single = TokenKind::Slash; break;
            case '%': single = TokenKind::Percent; break;
            case '=': single = TokenKind::Eq; break;
            default: break;
        }
        if (single != TokenKind::Eof) {
            tokens.push_back(Token{single, input.substr(pos, 1), pos});
            ++pos;
            continue;
        }

        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Unexpected character '{}' at offset {}", c, pos);
    }

    tokens.push_back(Token{TokenKind::Eof, std::string_view{}, len});
    return tokens;
}

std::string UnescapeStringLiteral(std::string_view raw) {
    if (raw.size() < 2) return {};
    const std::string_view inner = raw.substr(1, raw.size() - 2);
    std::string out;
    out.reserve(inner.size());
    for (size_t i = 0; i < inner.size(); ++i) {
        if (inner[i] == '\'' && i + 1 < inner.size() && inner[i + 1] == '\'') {
            out.push_back('\'');
            ++i;
        } else {
            out.push_back(inner[i]);
        }
    }
    return out;
}

std::string UnescapeQuotedIdent(std::string_view raw) {
    if (raw.size() < 2) return {};
    const char quote = raw.front();
    const std::string_view inner = raw.substr(1, raw.size() - 2);
    std::string out;
    out.reserve(inner.size());
    for (size_t i = 0; i < inner.size(); ++i) {
        if (inner[i] == quote && i + 1 < inner.size() && inner[i + 1] == quote) {
            out.push_back(quote);
            ++i;
        } else {
            out.push_back(inner[i]);
        }
    }
    return out;
}

Result<Blob> DecodeBlobLiteral(std::string_view raw) {
    if (raw.size() < 3) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid blob literal");
    }
    const std::string_view hex = raw.substr(2, raw.size() - 3);
    if ((hex.size() & 1U) != 0) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Hex blob literal must have even length");
    }
    Blob out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = HexValue(hex[i]);
        const int lo = HexValue(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Invalid hex digit in blob literal");
        }
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return out;
}

} // namespace database::sql
