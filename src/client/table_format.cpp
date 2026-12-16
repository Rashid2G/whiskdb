#include "client/table_format.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <string_view>
#include <type_traits>

namespace database {

namespace {

std::string FormatGrid(const std::vector<std::string>& col_names,
                       const std::vector<std::vector<Value>>& rows) {
    const size_t ncols = col_names.size();
    std::vector<size_t> widths(ncols, 0);
    for (size_t c = 0; c < ncols; ++c) {
        widths[c] = col_names[c].size();
    }

    std::vector<std::vector<std::string>> cells(rows.size(), std::vector<std::string>(ncols));
    for (size_t r = 0; r < rows.size(); ++r) {
        for (size_t c = 0; c < ncols; ++c) {
            cells[r][c] = (c < rows[r].size()) ? FormatValue(rows[r][c]) : "NULL";
            widths[c] = std::max(widths[c], cells[r][c].size());
        }
    }

    auto sep = [&]() {
        std::string s = "+";
        for (size_t w : widths) s += std::string(w + 2, '-') + "+";
        s += "\n";
        return s;
    };

    std::string out = sep();
    out += "|";
    for (size_t c = 0; c < ncols; ++c) {
        out += " " + col_names[c] + std::string(widths[c] - col_names[c].size() + 1, ' ') + "|";
    }
    out += "\n" + sep();
    for (const auto& row : cells) {
        out += "|";
        for (size_t c = 0; c < ncols; ++c) {
            out += " " + row[c] + std::string(widths[c] - row[c].size() + 1, ' ') + "|";
        }
        out += "\n";
    }
    out += sep();
    return out;
}

#ifndef WHISKDB_DISABLE_SQL
std::string EscapeJsonString(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (char ch : s) {
        const auto uc = static_cast<unsigned char>(ch);
        switch (ch) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (uc < 0x20U) {
                    out += std::format("\\u{:04x}", static_cast<unsigned int>(uc));
                } else {
                    out.push_back(ch);
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

std::string FormatValueJson(const Value& v) {
    return std::visit(
        [](const auto& val) -> std::string {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, std::monostate>) {
                return "null";
            } else if constexpr (std::is_same_v<T, bool>) {
                return val ? "true" : "false";
            } else if constexpr (std::is_same_v<T, int32_t> || std::is_same_v<T, int64_t> ||
                                 std::is_same_v<T, uint32_t> || std::is_same_v<T, uint64_t>) {
                return std::to_string(val);
            } else if constexpr (std::is_same_v<T, float> || std::is_same_v<T, double>) {
                if (!std::isfinite(val)) return "null";
                return std::format("{}", val);
            } else if constexpr (std::is_same_v<T, std::string>) {
                return EscapeJsonString(val);
            } else {
                static constexpr char kHex[] = "0123456789abcdef";
                std::string hex;
                hex.reserve(4 + val.size() * 2);
                hex += "\"0x";
                for (uint8_t b : val) {
                    hex.push_back(kHex[(b >> 4) & 0x0FU]);
                    hex.push_back(kHex[b & 0x0FU]);
                }
                hex.push_back('"');
                return hex;
            }
        },
        v);
}
#endif

} // namespace

std::string FormatValue(const Value& v) {
    return std::visit(
        [](const auto& val) -> std::string {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, std::monostate>) return "NULL";
            else if constexpr (std::is_same_v<T, bool>) return val ? "true" : "false";
            else if constexpr (std::is_same_v<T, int32_t> || std::is_same_v<T, int64_t> ||
                               std::is_same_v<T, uint32_t> || std::is_same_v<T, uint64_t>) {
                return std::to_string(val);
            } else if constexpr (std::is_same_v<T, float> || std::is_same_v<T, double>) {
                return std::format("{:.6g}", val);
            } else if constexpr (std::is_same_v<T, std::string>) {
                if (val.size() > 60) return val.substr(0, 57) + "...";
                return val;
            } else {
                return std::format("<{} bytes>", val.size());
            }
        },
        v);
}

std::string FormatTableRows(const TableSchema& schema, const std::vector<std::vector<Value>>& rows) {
    std::vector<std::string> names;
    names.reserve(schema.columns.size());
    for (const auto& col : schema.columns) {
        names.push_back(col.name);
    }
    std::string out = FormatGrid(names, rows);
    out += std::format("({} rows)\n", rows.size());
    return out;
}

#ifndef WHISKDB_DISABLE_SQL
std::string FormatSqlResult(const SqlResult& result) {
    switch (result.kind) {
        case SqlResultKind::Rows: {
            if (result.columns.empty()) {
                return std::format("({} {})\n", result.rows.size(),
                                   result.rows.size() == 1 ? "row" : "rows");
            }
            std::vector<std::string> names;
            names.reserve(result.columns.size());
            for (const auto& col : result.columns) {
                names.push_back(col.name);
            }
            std::string out = FormatGrid(names, result.rows);
            out += std::format("({} {})\n", result.rows.size(),
                               result.rows.size() == 1 ? "row" : "rows");
            return out;
        }
        case SqlResultKind::Affected: {
            if (!result.message.empty()) {
                return std::format("{} ({} {} affected)\n", result.message, result.affected_rows,
                                   result.affected_rows == 1 ? "row" : "rows");
            }
            return std::format("OK ({} {} affected)\n", result.affected_rows,
                               result.affected_rows == 1 ? "row" : "rows");
        }
        case SqlResultKind::Message: {
            return (result.message.empty() ? std::string("OK") : result.message) + "\n";
        }
    }
    return "OK\n";
}

std::string FormatSqlResultJson(const SqlResult& result) {
    switch (result.kind) {
        case SqlResultKind::Rows: {
            if (result.rows.empty()) {
                return "[]\n";
            }
            std::string out = "[\n";
            for (size_t r = 0; r < result.rows.size(); ++r) {
                if (r > 0) out += ",\n";
                out += "  {";
                for (size_t c = 0; c < result.columns.size(); ++c) {
                    if (c > 0) out += ", ";
                    out += EscapeJsonString(result.columns[c].name);
                    out += ": ";
                    if (c < result.rows[r].size()) {
                        out += FormatValueJson(result.rows[r][c]);
                    } else {
                        out += "null";
                    }
                }
                out += "}";
            }
            out += "\n]\n";
            return out;
        }
        case SqlResultKind::Affected: {
            return std::format("{{\"affected_rows\": {}, \"message\": {}}}\n",
                               result.affected_rows, EscapeJsonString(result.message));
        }
        case SqlResultKind::Message: {
            const std::string_view msg = result.message.empty() ? std::string_view("OK")
                                                                : std::string_view(result.message);
            return std::format("{{\"message\": {}}}\n", EscapeJsonString(msg));
        }
    }
    return "{\"message\": \"OK\"}\n";
}
#endif

} // namespace database
