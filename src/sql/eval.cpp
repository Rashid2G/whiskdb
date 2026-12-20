#include "eval.hpp"
#include "lexer.hpp"

#include <cmath>
#include <format>
#include <limits>
#include <type_traits>

namespace database::sql {

namespace {

enum class TriBool : uint8_t {
    False = 0,
    True = 1,
    Null = 2,
};

bool IsNull(const Value& v) noexcept {
    return std::holds_alternative<std::monostate>(v);
}

bool IsSignedInt(const Value& v) noexcept {
    return std::holds_alternative<int32_t>(v) || std::holds_alternative<int64_t>(v);
}

bool IsUnsignedInt(const Value& v) noexcept {
    return std::holds_alternative<uint32_t>(v) || std::holds_alternative<uint64_t>(v);
}

bool IsInteger(const Value& v) noexcept {
    return IsSignedInt(v) || IsUnsignedInt(v);
}

bool IsFloat(const Value& v) noexcept {
    return std::holds_alternative<float>(v) || std::holds_alternative<double>(v);
}

bool IsNumeric(const Value& v) noexcept {
    return IsInteger(v) || IsFloat(v);
}

double ToDouble(const Value& v) noexcept {
    return std::visit(
        [](const auto& x) -> double {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, int32_t> || std::is_same_v<T, int64_t> ||
                          std::is_same_v<T, uint32_t> || std::is_same_v<T, uint64_t> ||
                          std::is_same_v<T, float> || std::is_same_v<T, double>) {
                return static_cast<double>(x);
            } else {
                return 0.0;
            }
        },
        v);
}

bool TryToInt64(const Value& v, int64_t& out) noexcept {
    if (const auto* p = std::get_if<int64_t>(&v)) {
        out = *p;
        return true;
    }
    if (const auto* p = std::get_if<int32_t>(&v)) {
        out = *p;
        return true;
    }
    if (const auto* p = std::get_if<uint32_t>(&v)) {
        out = static_cast<int64_t>(*p);
        return true;
    }
    if (const auto* p = std::get_if<uint64_t>(&v)) {
        if (*p <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            out = static_cast<int64_t>(*p);
            return true;
        }
        return false;
    }
    return false;
}

bool TryToUint64(const Value& v, uint64_t& out) noexcept {
    if (const auto* p = std::get_if<uint64_t>(&v)) {
        out = *p;
        return true;
    }
    if (const auto* p = std::get_if<uint32_t>(&v)) {
        out = *p;
        return true;
    }
    if (const auto* p = std::get_if<int32_t>(&v)) {
        if (*p >= 0) {
            out = static_cast<uint64_t>(*p);
            return true;
        }
        return false;
    }
    if (const auto* p = std::get_if<int64_t>(&v)) {
        if (*p >= 0) {
            out = static_cast<uint64_t>(*p);
            return true;
        }
        return false;
    }
    return false;
}

std::partial_ordering CompareInt64Double(int64_t i, double d) noexcept {
    if (std::isnan(d)) return std::partial_ordering::unordered;
    constexpr double kMinI64 = -9223372036854775808.0; // exact -2^63
    constexpr double kMaxI64Plus1 = 9223372036854775808.0; // exact +2^63
    if (d < kMinI64) return std::partial_ordering::greater;
    if (d >= kMaxI64Plus1) return std::partial_ordering::less;
    const double fl = std::floor(d);
    const auto di = static_cast<int64_t>(fl);
    if (i < di) return std::partial_ordering::less;
    if (i > di) return std::partial_ordering::greater;
    if (d > fl) return std::partial_ordering::less;
    return std::partial_ordering::equivalent;
}

std::partial_ordering CompareUint64Double(uint64_t u, double d) noexcept {
    if (std::isnan(d)) return std::partial_ordering::unordered;
    constexpr double kMaxU64Plus1 = 18446744073709551616.0; // exact +2^64
    if (d < 0.0) return std::partial_ordering::greater;
    if (d >= kMaxU64Plus1) return std::partial_ordering::less;
    const double fl = std::floor(d);
    const auto du = static_cast<uint64_t>(fl);
    if (u < du) return std::partial_ordering::less;
    if (u > du) return std::partial_ordering::greater;
    if (d > fl) return std::partial_ordering::less;
    return std::partial_ordering::equivalent;
}

std::partial_ordering FlipOrder(std::partial_ordering ord) noexcept {
    if (ord == std::partial_ordering::less) return std::partial_ordering::greater;
    if (ord == std::partial_ordering::greater) return std::partial_ordering::less;
    return ord;
}

Result<TriBool> ToTriBool(const Value& v) {
    if (IsNull(v)) return TriBool::Null;
    if (const auto* b = std::get_if<bool>(&v)) {
        return *b ? TriBool::True : TriBool::False;
    }
    if (const auto* p = std::get_if<int32_t>(&v)) return (*p != 0) ? TriBool::True : TriBool::False;
    if (const auto* p = std::get_if<int64_t>(&v)) return (*p != 0) ? TriBool::True : TriBool::False;
    if (const auto* p = std::get_if<uint32_t>(&v)) return (*p != 0) ? TriBool::True : TriBool::False;
    if (const auto* p = std::get_if<uint64_t>(&v)) return (*p != 0) ? TriBool::True : TriBool::False;
    if (const auto* p = std::get_if<float>(&v)) return (*p != 0.0f) ? TriBool::True : TriBool::False;
    if (const auto* p = std::get_if<double>(&v)) return (*p != 0.0) ? TriBool::True : TriBool::False;
    return MAKE_ERROR(ErrorCode::InvalidArgument, "Expected boolean expression");
}

Value TriBoolToValue(TriBool tb) noexcept {
    switch (tb) {
        case TriBool::False: return Value{false};
        case TriBool::True:  return Value{true};
        case TriBool::Null:  return Value{std::monostate{}};
    }
    return Value{std::monostate{}};
}

TriBool TriNot(TriBool tb) noexcept {
    if (tb == TriBool::True) return TriBool::False;
    if (tb == TriBool::False) return TriBool::True;
    return TriBool::Null;
}

TriBool TriAnd(TriBool a, TriBool b) noexcept {
    if (a == TriBool::False || b == TriBool::False) return TriBool::False;
    if (a == TriBool::True && b == TriBool::True) return TriBool::True;
    return TriBool::Null;
}

TriBool TriOr(TriBool a, TriBool b) noexcept {
    if (a == TriBool::True || b == TriBool::True) return TriBool::True;
    if (a == TriBool::False && b == TriBool::False) return TriBool::False;
    return TriBool::Null;
}

std::string ValueToConcatString(const Value& v) {
    return std::visit(
        [](const auto& x) -> std::string {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, std::monostate>) return {};
            else if constexpr (std::is_same_v<T, bool>) return x ? "true" : "false";
            else if constexpr (std::is_same_v<T, int32_t> || std::is_same_v<T, int64_t> ||
                               std::is_same_v<T, uint32_t> || std::is_same_v<T, uint64_t>) {
                return std::to_string(x);
            } else if constexpr (std::is_same_v<T, float> || std::is_same_v<T, double>) {
                return std::format("{:g}", x);
            } else if constexpr (std::is_same_v<T, std::string>) {
                return x;
            } else {
                static constexpr char kHex[] = "0123456789abcdef";
                std::string s;
                s.reserve(x.size() * 2);
                for (uint8_t byte : x) {
                    s.push_back(kHex[byte >> 4]);
                    s.push_back(kHex[byte & 0x0F]);
                }
                return s;
            }
        },
        v);
}

bool EvalComparisonOrder(BinaryOp op, std::partial_ordering ord) noexcept {
    switch (op) {
        case BinaryOp::Eq:  return ord == std::partial_ordering::equivalent;
        case BinaryOp::Neq: return ord != std::partial_ordering::equivalent;
        case BinaryOp::Lt:  return ord == std::partial_ordering::less;
        case BinaryOp::Le:  return ord == std::partial_ordering::less || ord == std::partial_ordering::equivalent;
        case BinaryOp::Gt:  return ord == std::partial_ordering::greater;
        case BinaryOp::Ge:  return ord == std::partial_ordering::greater || ord == std::partial_ordering::equivalent;
        default:            return false;
    }
}

Result<Value> EvalArithmetic(BinaryOp op, const Value& lhs, const Value& rhs) {
    if (IsNull(lhs) || IsNull(rhs)) return Value{std::monostate{}};
    if (!IsNumeric(lhs) || !IsNumeric(rhs)) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Arithmetic operator requires numeric operands");
    }

    if (IsFloat(lhs) || IsFloat(rhs)) {
        const double a = ToDouble(lhs);
        const double b = ToDouble(rhs);
        switch (op) {
            case BinaryOp::Add: return Value{a + b};
            case BinaryOp::Sub: return Value{a - b};
            case BinaryOp::Mul: return Value{a * b};
            case BinaryOp::Div:
                if (b == 0.0) return MAKE_ERROR(ErrorCode::InvalidArgument, "Division by zero");
                return Value{a / b};
            case BinaryOp::Mod:
                if (b == 0.0) return MAKE_ERROR(ErrorCode::InvalidArgument, "Modulo by zero");
                return Value{std::fmod(a, b)};
            default: break;
        }
    }

    int64_t sa = 0;
    int64_t sb = 0;
    if (TryToInt64(lhs, sa) && TryToInt64(rhs, sb)) {
        switch (op) {
            case BinaryOp::Add: return Value{sa + sb};
            case BinaryOp::Sub: return Value{sa - sb};
            case BinaryOp::Mul: return Value{sa * sb};
            case BinaryOp::Div:
                if (sb == 0) return MAKE_ERROR(ErrorCode::InvalidArgument, "Division by zero");
                if (sa == std::numeric_limits<int64_t>::min() && sb == -1) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument, "Integer division overflow");
                }
                return Value{sa / sb};
            case BinaryOp::Mod:
                if (sb == 0) return MAKE_ERROR(ErrorCode::InvalidArgument, "Modulo by zero");
                if (sa == std::numeric_limits<int64_t>::min() && sb == -1) {
                    return Value{int64_t{0}};
                }
                return Value{sa % sb};
            default: break;
        }
    }

    uint64_t ua = 0;
    uint64_t ub = 0;
    if (TryToUint64(lhs, ua) && TryToUint64(rhs, ub)) {
        switch (op) {
            case BinaryOp::Add: return Value{ua + ub};
            case BinaryOp::Sub:
                if (ua >= ub) return Value{ua - ub};
                return Value{static_cast<double>(ua) - static_cast<double>(ub)};
            case BinaryOp::Mul: return Value{ua * ub};
            case BinaryOp::Div:
                if (ub == 0) return MAKE_ERROR(ErrorCode::InvalidArgument, "Division by zero");
                return Value{ua / ub};
            case BinaryOp::Mod:
                if (ub == 0) return MAKE_ERROR(ErrorCode::InvalidArgument, "Modulo by zero");
                return Value{ua % ub};
            default: break;
        }
    }

    // Fallback for mixed huge unsigned + negative signed -> double
    const double a = ToDouble(lhs);
    const double b = ToDouble(rhs);
    switch (op) {
        case BinaryOp::Add: return Value{a + b};
        case BinaryOp::Sub: return Value{a - b};
        case BinaryOp::Mul: return Value{a * b};
        case BinaryOp::Div:
            if (b == 0.0) return MAKE_ERROR(ErrorCode::InvalidArgument, "Division by zero");
            return Value{a / b};
        case BinaryOp::Mod:
            if (b == 0.0) return MAKE_ERROR(ErrorCode::InvalidArgument, "Modulo by zero");
            return Value{std::fmod(a, b)};
        default: break;
    }
    return MAKE_ERROR(ErrorCode::Internal, "Unhandled arithmetic operator");
}

bool QualifierMatches(const std::optional<std::string>& qualifier,
                      const TableSchema* schema,
                      std::string_view alias) noexcept {
    if (!qualifier.has_value()) return true;
    if (!alias.empty() && AsciiIEquals(*qualifier, alias)) return true;
    if (schema && AsciiIEquals(*qualifier, schema->name)) return true;
    return false;
}

} // namespace

// -----------------------------------------------------------------------------
// Catalog Lookups
// -----------------------------------------------------------------------------
std::optional<TableId> FindTableIdInsensitive(const Datastore& db, std::string_view name) noexcept {
    if (auto exact = db.FindTableId(name)) return exact;
    for (const TableSchema* s : db.ListSchemas(true)) {
        if (s && AsciiIEquals(s->name, name)) return s->id;
    }
    return std::nullopt;
}

std::optional<ColId> FindColumnIdInsensitive(const TableSchema& schema, std::string_view name) noexcept {
    if (auto exact = schema.FindColumn(name)) return exact;
    for (ColId i = 0; i < static_cast<ColId>(schema.columns.size()); ++i) {
        if (AsciiIEquals(schema.columns[i].name, name)) return i;
    }
    return std::nullopt;
}

std::optional<size_t> FindIndexSlotInsensitive(const TableSchema& schema, std::string_view name) noexcept {
    if (auto exact = schema.FindIndexSlotByName(name)) return exact;
    for (size_t i = 0; i < schema.indexes.size(); ++i) {
        if (AsciiIEquals(schema.indexes[i].name, name)) return i;
    }
    return std::nullopt;
}

// -----------------------------------------------------------------------------
// OwnedKey
// -----------------------------------------------------------------------------
KeyView OwnedKey::View() const noexcept {
    if (is_null) return KeyView::Null(type);
    switch (type) {
        case ColumnType::Bool:   return KeyView::FromBool(scalar.b);
        case ColumnType::I32:    return KeyView::FromI32(scalar.i32);
        case ColumnType::I64:    return KeyView::FromI64(scalar.i64);
        case ColumnType::U32:    return KeyView::FromU32(scalar.u32);
        case ColumnType::U64:    return KeyView::FromU64(scalar.u64);
        case ColumnType::F32:    return KeyView::FromF32(scalar.f32);
        case ColumnType::F64:    return KeyView::FromF64(scalar.f64);
        case ColumnType::String: return KeyView::FromString(str_buf);
        case ColumnType::Bytes:  return KeyView::FromBytes(str_buf);
    }
    return {};
}

std::string OwnedKey::Format() const {
    if (is_null) return "NULL";
    switch (type) {
        case ColumnType::Bool:   return scalar.b ? "TRUE" : "FALSE";
        case ColumnType::I32:    return std::to_string(scalar.i32);
        case ColumnType::I64:    return std::to_string(scalar.i64);
        case ColumnType::U32:    return std::to_string(scalar.u32);
        case ColumnType::U64:    return std::to_string(scalar.u64);
        case ColumnType::F32:    return std::format("{:g}", scalar.f32);
        case ColumnType::F64:    return std::format("{:g}", scalar.f64);
        case ColumnType::String: return "'" + str_buf + "'";
        case ColumnType::Bytes: {
            static constexpr char kHex[] = "0123456789abcdef";
            std::string s = "X'";
            s.reserve(str_buf.size() * 2 + 3);
            for (char ch : str_buf) {
                const auto b = static_cast<uint8_t>(ch);
                s.push_back(kHex[b >> 4]);
                s.push_back(kHex[b & 0x0F]);
            }
            s.push_back('\'');
            return s;
        }
    }
    return "?";
}

std::optional<OwnedKey> TryValueToExactKey(const Value& val, ColumnType target_type) {
    if (IsNull(val)) return std::nullopt;
    OwnedKey k;
    k.type = target_type;

    switch (target_type) {
        case ColumnType::Bool: {
            if (const auto* b = std::get_if<bool>(&val)) {
                k.scalar.b = *b;
                return k;
            }
            return std::nullopt;
        }
        case ColumnType::I32: {
            int64_t iv = 0;
            if (!TryToInt64(val, iv)) return std::nullopt;
            if (iv < std::numeric_limits<int32_t>::min() ||
                iv > std::numeric_limits<int32_t>::max()) {
                return std::nullopt;
            }
            k.scalar.i32 = static_cast<int32_t>(iv);
            return k;
        }
        case ColumnType::I64: {
            int64_t iv = 0;
            if (!TryToInt64(val, iv)) return std::nullopt;
            k.scalar.i64 = iv;
            return k;
        }
        case ColumnType::U32: {
            uint64_t uv = 0;
            if (!TryToUint64(val, uv)) return std::nullopt;
            if (uv > std::numeric_limits<uint32_t>::max()) return std::nullopt;
            k.scalar.u32 = static_cast<uint32_t>(uv);
            return k;
        }
        case ColumnType::U64: {
            uint64_t uv = 0;
            if (!TryToUint64(val, uv)) return std::nullopt;
            k.scalar.u64 = uv;
            return k;
        }
        case ColumnType::F32: {
            double dv = 0.0;
            if (const auto* f = std::get_if<float>(&val)) {
                dv = static_cast<double>(*f);
            } else if (const auto* d = std::get_if<double>(&val)) {
                dv = *d;
            } else if (IsInteger(val)) {
                int64_t iv = 0;
                if (!TryToInt64(val, iv) || iv < -(1LL << 24) || iv > (1LL << 24)) {
                    return std::nullopt;
                }
                dv = static_cast<double>(iv);
            } else {
                return std::nullopt;
            }
            if (std::isnan(dv)) return std::nullopt;
            const auto fv = static_cast<float>(dv);
            if (static_cast<double>(fv) != dv) return std::nullopt;
            k.scalar.f32 = (fv == 0.0f) ? 0.0f : fv;
            return k;
        }
        case ColumnType::F64: {
            double dv = 0.0;
            if (const auto* d = std::get_if<double>(&val)) {
                dv = *d;
            } else if (const auto* f = std::get_if<float>(&val)) {
                dv = static_cast<double>(*f);
            } else if (IsInteger(val)) {
                int64_t iv = 0;
                if (!TryToInt64(val, iv) || iv < -(1LL << 53) || iv > (1LL << 53)) {
                    return std::nullopt;
                }
                dv = static_cast<double>(iv);
            } else {
                return std::nullopt;
            }
            if (std::isnan(dv)) return std::nullopt;
            k.scalar.f64 = (dv == 0.0) ? 0.0 : dv;
            return k;
        }
        case ColumnType::String: {
            if (const auto* s = std::get_if<std::string>(&val)) {
                k.str_buf = *s;
                return k;
            }
            return std::nullopt;
        }
        case ColumnType::Bytes: {
            if (const auto* b = std::get_if<Blob>(&val)) {
                k.str_buf.assign(reinterpret_cast<const char*>(b->data()), b->size());
                return k;
            }
            return std::nullopt;
        }
    }
    return std::nullopt;
}

int CompareOwnedKeys(const OwnedKey& a, const OwnedKey& b) noexcept {
    switch (a.type) {
        case ColumnType::Bool:
            return (a.scalar.b == b.scalar.b) ? 0 : (a.scalar.b ? 1 : -1);
        case ColumnType::I32:
            return (a.scalar.i32 < b.scalar.i32) ? -1 : (a.scalar.i32 > b.scalar.i32 ? 1 : 0);
        case ColumnType::I64:
            return (a.scalar.i64 < b.scalar.i64) ? -1 : (a.scalar.i64 > b.scalar.i64 ? 1 : 0);
        case ColumnType::U32:
            return (a.scalar.u32 < b.scalar.u32) ? -1 : (a.scalar.u32 > b.scalar.u32 ? 1 : 0);
        case ColumnType::U64:
            return (a.scalar.u64 < b.scalar.u64) ? -1 : (a.scalar.u64 > b.scalar.u64 ? 1 : 0);
        case ColumnType::F32:
            return (a.scalar.f32 < b.scalar.f32) ? -1 : (a.scalar.f32 > b.scalar.f32 ? 1 : 0);
        case ColumnType::F64:
            return (a.scalar.f64 < b.scalar.f64) ? -1 : (a.scalar.f64 > b.scalar.f64 ? 1 : 0);
        case ColumnType::String:
        case ColumnType::Bytes: {
            const int c = a.str_buf.compare(b.str_buf);
            return (c < 0) ? -1 : (c > 0 ? 1 : 0);
        }
    }
    return 0;
}

// -----------------------------------------------------------------------------
// Value Coercion & Comparison
// -----------------------------------------------------------------------------
Result<Value> CoerceValueToType(const Value& val, ColumnType target_type, std::string_view label) {
    if (IsNull(val)) return Value{std::monostate{}};

    switch (target_type) {
        case ColumnType::Bool:
            if (const auto* b = std::get_if<bool>(&val)) return Value{*b};
            if (IsInteger(val)) {
                int64_t iv = 0;
                if (TryToInt64(val, iv)) return Value{iv != 0};
                uint64_t uv = 0;
                if (TryToUint64(val, uv)) return Value{uv != 0};
            }
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for Bool column '{}'", label);

        case ColumnType::I32: {
            if (const auto* v = std::get_if<int32_t>(&val)) return Value{*v};
            if (const auto* b = std::get_if<bool>(&val)) return Value{int32_t{*b ? 1 : 0}};
            int64_t iv = 0;
            if (TryToInt64(val, iv)) {
                if (iv < std::numeric_limits<int32_t>::min() ||
                    iv > std::numeric_limits<int32_t>::max()) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Value {} out of range for I32 column '{}'", iv, label);
                }
                return Value{static_cast<int32_t>(iv)};
            }
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for I32 column '{}'", label);
        }

        case ColumnType::I64: {
            if (const auto* v = std::get_if<int64_t>(&val)) return Value{*v};
            if (const auto* b = std::get_if<bool>(&val)) return Value{int64_t{*b ? 1 : 0}};
            int64_t iv = 0;
            if (TryToInt64(val, iv)) return Value{iv};
            if (std::holds_alternative<uint64_t>(val)) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Value {} out of range for I64 column '{}'",
                                  std::get<uint64_t>(val), label);
            }
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for I64 column '{}'", label);
        }

        case ColumnType::U32: {
            if (const auto* v = std::get_if<uint32_t>(&val)) return Value{*v};
            if (const auto* b = std::get_if<bool>(&val)) return Value{uint32_t{*b ? 1U : 0U}};
            uint64_t uv = 0;
            if (TryToUint64(val, uv)) {
                if (uv > std::numeric_limits<uint32_t>::max()) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Value {} out of range for U32 column '{}'", uv, label);
                }
                return Value{static_cast<uint32_t>(uv)};
            }
            if (IsSignedInt(val)) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Negative value cannot be stored in U32 column '{}'", label);
            }
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for U32 column '{}'", label);
        }

        case ColumnType::U64: {
            if (const auto* v = std::get_if<uint64_t>(&val)) return Value{*v};
            if (const auto* b = std::get_if<bool>(&val)) return Value{uint64_t{*b ? 1ULL : 0ULL}};
            uint64_t uv = 0;
            if (TryToUint64(val, uv)) return Value{uv};
            if (IsSignedInt(val)) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Negative value cannot be stored in U64 column '{}'", label);
            }
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for U64 column '{}'", label);
        }

        case ColumnType::F32:
            if (const auto* v = std::get_if<float>(&val)) return Value{*v};
            if (IsNumeric(val)) return Value{static_cast<float>(ToDouble(val))};
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for F32 column '{}'", label);

        case ColumnType::F64:
            if (const auto* v = std::get_if<double>(&val)) return Value{*v};
            if (IsNumeric(val)) return Value{ToDouble(val)};
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for F64 column '{}'", label);

        case ColumnType::String:
            if (const auto* s = std::get_if<std::string>(&val)) return Value{*s};
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for String column '{}'", label);

        case ColumnType::Bytes:
            if (const auto* b = std::get_if<Blob>(&val)) return Value{*b};
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Type mismatch for Bytes column '{}'", label);
    }

    return MAKE_ERROR(ErrorCode::InvalidArgument, "Unknown target column type for '{}'", label);
}

Result<Value> CoerceValueForColumn(const Value& val, const ColumnDef& col) {
    if (IsNull(val)) {
        if (!col.nullable) {
            return MAKE_ERROR(ErrorCode::InvalidArgument, "Column '{}' cannot be NULL", col.name);
        }
        return Value{std::monostate{}};
    }
    return CoerceValueToType(val, col.type, col.name);
}

Result<std::partial_ordering> CompareValues(const Value& a, const Value& b) {
    // Both numeric
    if (IsNumeric(a) && IsNumeric(b)) {
        if (IsFloat(a) || IsFloat(b)) {
            if (IsFloat(a) && IsFloat(b)) {
                const double da = ToDouble(a);
                const double db = ToDouble(b);
                if (std::isnan(da) || std::isnan(db)) return std::partial_ordering::unordered;
                return da <=> db;
            }
            if (IsFloat(a)) {
                const double da = ToDouble(a);
                int64_t sb = 0;
                if (TryToInt64(b, sb)) return FlipOrder(CompareInt64Double(sb, da));
                uint64_t ub = 0;
                if (TryToUint64(b, ub)) return FlipOrder(CompareUint64Double(ub, da));
                return std::partial_ordering::unordered;
            }
            const double db = ToDouble(b);
            int64_t sa = 0;
            if (TryToInt64(a, sa)) return CompareInt64Double(sa, db);
            uint64_t ua = 0;
            if (TryToUint64(a, ua)) return CompareUint64Double(ua, db);
            return std::partial_ordering::unordered;
        }

        // Both integers
        int64_t sa = 0;
        int64_t sb = 0;
        const bool a_i64 = TryToInt64(a, sa);
        const bool b_i64 = TryToInt64(b, sb);
        if (a_i64 && b_i64) {
            return sa <=> sb;
        }
        uint64_t ua = 0;
        uint64_t ub = 0;
        const bool a_u64 = TryToUint64(a, ua);
        const bool b_u64 = TryToUint64(b, ub);
        if (a_u64 && b_u64) {
            return ua <=> ub;
        }
        // One is negative signed, the other is > INT64_MAX unsigned
        if (a_i64 && sa < 0) return std::partial_ordering::less;
        return std::partial_ordering::greater;
    }

    if (const auto* ba = std::get_if<bool>(&a)) {
        if (const auto* bb = std::get_if<bool>(&b)) {
            return *ba <=> *bb;
        }
    }

    if (const auto* sa = std::get_if<std::string>(&a)) {
        if (const auto* sb = std::get_if<std::string>(&b)) {
            return *sa <=> *sb;
        }
    }

    if (const auto* xa = std::get_if<Blob>(&a)) {
        if (const auto* xb = std::get_if<Blob>(&b)) {
            return *xa <=> *xb;
        }
    }

    return MAKE_ERROR(ErrorCode::InvalidArgument, "Cannot compare incompatible SQL value types");
}

int CompareValuesForSort(const Value& a, const Value& b, bool desc, std::optional<bool> nulls_first) noexcept {
    const bool a_null = IsNull(a);
    const bool b_null = IsNull(b);
    if (a_null && b_null) return 0;
    if (a_null || b_null) {
        // Default: NULL < non-NULL (NULLS FIRST for ASC, NULLS LAST for DESC)
        const bool nf = nulls_first.value_or(!desc);
        if (a_null) return nf ? -1 : 1;
        return nf ? 1 : -1;
    }

    auto cmp = CompareValues(a, b);
    int res = 0;
    if (cmp) {
        if (*cmp == std::partial_ordering::less) res = -1;
        else if (*cmp == std::partial_ordering::greater) res = 1;
        else if (*cmp == std::partial_ordering::unordered) {
            // NaN sorts consistently after non-NaN numbers
            const bool a_nan = IsFloat(a) && std::isnan(ToDouble(a));
            const bool b_nan = IsFloat(b) && std::isnan(ToDouble(b));
            if (a_nan != b_nan) res = a_nan ? 1 : -1;
        }
    } else {
        // Deterministic fallback if heterogeneous values occur
        res = (a.index() < b.index()) ? -1 : (a.index() > b.index() ? 1 : 0);
    }
    return desc ? -res : res;
}

bool ValuesEqualForDistinct(const Value& a, const Value& b) noexcept {
    if (IsNull(a) && IsNull(b)) return true;
    if (IsNull(a) || IsNull(b)) return false;
    auto cmp = CompareValues(a, b);
    if (!cmp) return false;
    if (*cmp == std::partial_ordering::equivalent) return true;
    if (*cmp == std::partial_ordering::unordered) {
        return IsFloat(a) && IsFloat(b) && std::isnan(ToDouble(a)) && std::isnan(ToDouble(b));
    }
    return false;
}

bool MatchLike(std::string_view text, std::string_view pattern) noexcept {
    size_t ti = 0;
    size_t pi = 0;
    size_t star_pi = std::string_view::npos;
    size_t star_ti = 0;

    while (ti < text.size()) {
        if (pi < pattern.size() && (pattern[pi] == '_' || pattern[pi] == text[ti])) {
            ++ti;
            ++pi;
        } else if (pi < pattern.size() && pattern[pi] == '%') {
            star_pi = pi++;
            star_ti = ti;
        } else if (star_pi != std::string_view::npos) {
            pi = star_pi + 1;
            ti = ++star_ti;
        } else {
            return false;
        }
    }
    while (pi < pattern.size() && pattern[pi] == '%') {
        ++pi;
    }
    return pi == pattern.size();
}

// -----------------------------------------------------------------------------
// Expression Evaluator
// -----------------------------------------------------------------------------
Result<Value> EvalExpr(const Expr& expr, const EvalContext& ctx) {
    // Check precomputed aggregate substitution first
    if (ctx.agg_values != nullptr && std::holds_alternative<AggregateExpr>(expr.node)) {
        for (const auto& [ptr, val] : *ctx.agg_values) {
            if (ptr == &expr) return val;
        }
        return MAKE_ERROR(ErrorCode::Internal, "Aggregate expression was not precomputed");
    }

    return std::visit(
        [&](const auto& node) -> Result<Value> {
            using T = std::decay_t<decltype(node)>;

            if constexpr (std::is_same_v<T, LiteralExpr>) {
                return node.value;
            } else if constexpr (std::is_same_v<T, ColumnRefExpr>) {
                if (!node.table.has_value() && ctx.select_aliases != nullptr) {
                    for (const auto& [aname, aval] : *ctx.select_aliases) {
                        if (AsciiIEquals(aname, node.column)) return aval;
                    }
                }
                if (ctx.forbid_bare_columns) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Column '{}' cannot be referenced outside an aggregate function",
                                      node.column);
                }
                if (ctx.schema == nullptr) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Column '{}' cannot be referenced without a FROM table",
                                      node.column);
                }
                if (!QualifierMatches(node.table, ctx.schema, ctx.table_alias)) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Unknown table qualifier '{}' for column '{}'",
                                      *node.table, node.column);
                }
                const auto cid = FindColumnIdInsensitive(*ctx.schema, node.column);
                if (!cid) {
                    return MAKE_ERROR(ErrorCode::NotFound,
                                      "Column '{}' not found in table '{}'",
                                      node.column, ctx.schema->name);
                }
                if (*cid >= ctx.row.size()) {
                    return MAKE_ERROR(ErrorCode::Internal, "Row column index {} out of range", *cid);
                }
                return ctx.row[*cid];
            } else if constexpr (std::is_same_v<T, UnaryExpr>) {
                auto val_res = EvalExpr(*node.operand, ctx);
                if (!val_res) return std::unexpected(val_res.error());
                const Value& v = *val_res;

                switch (node.op) {
                    case UnaryOp::Not: {
                        auto tb = ToTriBool(v);
                        if (!tb) return std::unexpected(tb.error());
                        return TriBoolToValue(TriNot(*tb));
                    }
                    case UnaryOp::Pos:
                        if (IsNull(v)) return Value{std::monostate{}};
                        if (!IsNumeric(v)) {
                            return MAKE_ERROR(ErrorCode::InvalidArgument,
                                              "Unary '+' requires a numeric operand");
                        }
                        return v;
                    case UnaryOp::Neg:
                        if (IsNull(v)) return Value{std::monostate{}};
                        if (const auto* p = std::get_if<int32_t>(&v)) {
                            return Value{-static_cast<int64_t>(*p)};
                        }
                        if (const auto* p = std::get_if<int64_t>(&v)) {
                            if (*p == std::numeric_limits<int64_t>::min()) {
                                return MAKE_ERROR(ErrorCode::InvalidArgument, "Integer negation overflow");
                            }
                            return Value{-(*p)};
                        }
                        if (const auto* p = std::get_if<uint32_t>(&v)) {
                            return Value{-static_cast<int64_t>(*p)};
                        }
                        if (const auto* p = std::get_if<uint64_t>(&v)) {
                            constexpr uint64_t kMaxI64 = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
                            if (*p <= kMaxI64) return Value{-static_cast<int64_t>(*p)};
                            if (*p == kMaxI64 + 1ULL) return Value{std::numeric_limits<int64_t>::min()};
                            return MAKE_ERROR(ErrorCode::InvalidArgument, "Integer negation overflow");
                        }
                        if (const auto* p = std::get_if<float>(&v)) return Value{-(*p)};
                        if (const auto* p = std::get_if<double>(&v)) return Value{-(*p)};
                        return MAKE_ERROR(ErrorCode::InvalidArgument,
                                          "Unary '-' requires a numeric operand");
                }
                return MAKE_ERROR(ErrorCode::Internal, "Unknown unary operator");
            } else if constexpr (std::is_same_v<T, BinaryExpr>) {
                // Short-circuit 3-valued logical AND / OR
                if (node.op == BinaryOp::And) {
                    auto lres = EvalExpr(*node.lhs, ctx);
                    if (!lres) return std::unexpected(lres.error());
                    auto ltb = ToTriBool(*lres);
                    if (!ltb) return std::unexpected(ltb.error());
                    if (*ltb == TriBool::False) return Value{false};
                    auto rres = EvalExpr(*node.rhs, ctx);
                    if (!rres) return std::unexpected(rres.error());
                    auto rtb = ToTriBool(*rres);
                    if (!rtb) return std::unexpected(rtb.error());
                    return TriBoolToValue(TriAnd(*ltb, *rtb));
                }
                if (node.op == BinaryOp::Or) {
                    auto lres = EvalExpr(*node.lhs, ctx);
                    if (!lres) return std::unexpected(lres.error());
                    auto ltb = ToTriBool(*lres);
                    if (!ltb) return std::unexpected(ltb.error());
                    if (*ltb == TriBool::True) return Value{true};
                    auto rres = EvalExpr(*node.rhs, ctx);
                    if (!rres) return std::unexpected(rres.error());
                    auto rtb = ToTriBool(*rres);
                    if (!rtb) return std::unexpected(rtb.error());
                    return TriBoolToValue(TriOr(*ltb, *rtb));
                }

                auto lres = EvalExpr(*node.lhs, ctx);
                if (!lres) return std::unexpected(lres.error());
                auto rres = EvalExpr(*node.rhs, ctx);
                if (!rres) return std::unexpected(rres.error());

                if (node.op == BinaryOp::Concat) {
                    if (IsNull(*lres) || IsNull(*rres)) return Value{std::monostate{}};
                    return Value{ValueToConcatString(*lres) + ValueToConcatString(*rres)};
                }

                if (node.op == BinaryOp::Add || node.op == BinaryOp::Sub ||
                    node.op == BinaryOp::Mul || node.op == BinaryOp::Div ||
                    node.op == BinaryOp::Mod) {
                    return EvalArithmetic(node.op, *lres, *rres);
                }

                // Comparisons
                if (IsNull(*lres) || IsNull(*rres)) return Value{std::monostate{}};
                auto ord = CompareValues(*lres, *rres);
                if (!ord) return std::unexpected(ord.error());
                return Value{EvalComparisonOrder(node.op, *ord)};
            } else if constexpr (std::is_same_v<T, IsNullExpr>) {
                auto v = EvalExpr(*node.operand, ctx);
                if (!v) return std::unexpected(v.error());
                const bool is_null = IsNull(*v);
                return Value{node.negated ? !is_null : is_null};
            } else if constexpr (std::is_same_v<T, LikeExpr>) {
                auto lhs = EvalExpr(*node.operand, ctx);
                if (!lhs) return std::unexpected(lhs.error());
                auto pat = EvalExpr(*node.pattern, ctx);
                if (!pat) return std::unexpected(pat.error());
                if (IsNull(*lhs) || IsNull(*pat)) return Value{std::monostate{}};
                const auto* ls = std::get_if<std::string>(&*lhs);
                const auto* ps = std::get_if<std::string>(&*pat);
                if (!ls || !ps) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument, "LIKE requires string operands");
                }
                const bool matched = MatchLike(*ls, *ps);
                return Value{node.negated ? !matched : matched};
            } else if constexpr (std::is_same_v<T, InListExpr>) {
                auto lhs = EvalExpr(*node.operand, ctx);
                if (!lhs) return std::unexpected(lhs.error());
                if (node.items.empty()) {
                    return Value{node.negated};
                }
                if (IsNull(*lhs)) {
                    return Value{std::monostate{}};
                }
                bool saw_null = false;
                for (const auto& item_expr : node.items) {
                    auto iv = EvalExpr(*item_expr, ctx);
                    if (!iv) return std::unexpected(iv.error());
                    if (IsNull(*iv)) {
                        saw_null = true;
                        continue;
                    }
                    auto ord = CompareValues(*lhs, *iv);
                    if (!ord) return std::unexpected(ord.error());
                    if (*ord == std::partial_ordering::equivalent) {
                        return Value{!node.negated};
                    }
                }
                if (saw_null) return Value{std::monostate{}};
                return Value{node.negated};
            } else if constexpr (std::is_same_v<T, BetweenExpr>) {
                auto val = EvalExpr(*node.operand, ctx);
                if (!val) return std::unexpected(val.error());
                auto lo = EvalExpr(*node.lo, ctx);
                if (!lo) return std::unexpected(lo.error());
                auto hi = EvalExpr(*node.hi, ctx);
                if (!hi) return std::unexpected(hi.error());

                TriBool ge_lo = TriBool::Null;
                if (!IsNull(*val) && !IsNull(*lo)) {
                    auto c = CompareValues(*val, *lo);
                    if (!c) return std::unexpected(c.error());
                    ge_lo = EvalComparisonOrder(BinaryOp::Ge, *c) ? TriBool::True : TriBool::False;
                }
                TriBool le_hi = TriBool::Null;
                if (!IsNull(*val) && !IsNull(*hi)) {
                    auto c = CompareValues(*val, *hi);
                    if (!c) return std::unexpected(c.error());
                    le_hi = EvalComparisonOrder(BinaryOp::Le, *c) ? TriBool::True : TriBool::False;
                }
                TriBool res = TriAnd(ge_lo, le_hi);
                if (node.negated) res = TriNot(res);
                return TriBoolToValue(res);
            } else if constexpr (std::is_same_v<T, AggregateExpr>) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "Aggregate functions are not allowed in this clause");
            }
        },
        expr.node);
}

Result<bool> EvalPredicate(const Expr& expr, const EvalContext& ctx) {
    auto v = EvalExpr(expr, ctx);
    if (!v) return std::unexpected(v.error());
    auto tb = ToTriBool(*v);
    if (!tb) return std::unexpected(tb.error());
    return *tb == TriBool::True;
}

std::optional<Value> TryEvalConstExpr(const Expr& expr) {
    EvalContext empty_ctx;
    auto res = EvalExpr(expr, empty_ctx);
    if (!res) return std::nullopt;
    return std::move(*res);
}

// -----------------------------------------------------------------------------
// AST Inspection, Type Inference & Formatting
// -----------------------------------------------------------------------------
bool ExprContainsAggregate(const Expr& expr) noexcept {
    return std::visit(
        [](const auto& node) -> bool {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, AggregateExpr>) return true;
            else if constexpr (std::is_same_v<T, UnaryExpr>) return ExprContainsAggregate(*node.operand);
            else if constexpr (std::is_same_v<T, BinaryExpr>) {
                return ExprContainsAggregate(*node.lhs) || ExprContainsAggregate(*node.rhs);
            } else if constexpr (std::is_same_v<T, IsNullExpr>) {
                return ExprContainsAggregate(*node.operand);
            } else if constexpr (std::is_same_v<T, LikeExpr>) {
                return ExprContainsAggregate(*node.operand) || ExprContainsAggregate(*node.pattern);
            } else if constexpr (std::is_same_v<T, InListExpr>) {
                if (ExprContainsAggregate(*node.operand)) return true;
                for (const auto& it : node.items) {
                    if (ExprContainsAggregate(*it)) return true;
                }
                return false;
            } else if constexpr (std::is_same_v<T, BetweenExpr>) {
                return ExprContainsAggregate(*node.operand) ||
                       ExprContainsAggregate(*node.lo) ||
                       ExprContainsAggregate(*node.hi);
            } else {
                return false;
            }
        },
        expr.node);
}

void CollectAggregates(const Expr& expr, std::vector<const Expr*>& out) {
    std::visit(
        [&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, AggregateExpr>) {
                out.push_back(&expr);
            } else if constexpr (std::is_same_v<T, UnaryExpr>) {
                CollectAggregates(*node.operand, out);
            } else if constexpr (std::is_same_v<T, BinaryExpr>) {
                CollectAggregates(*node.lhs, out);
                CollectAggregates(*node.rhs, out);
            } else if constexpr (std::is_same_v<T, IsNullExpr>) {
                CollectAggregates(*node.operand, out);
            } else if constexpr (std::is_same_v<T, LikeExpr>) {
                CollectAggregates(*node.operand, out);
                CollectAggregates(*node.pattern, out);
            } else if constexpr (std::is_same_v<T, InListExpr>) {
                CollectAggregates(*node.operand, out);
                for (const auto& it : node.items) CollectAggregates(*it, out);
            } else if constexpr (std::is_same_v<T, BetweenExpr>) {
                CollectAggregates(*node.operand, out);
                CollectAggregates(*node.lo, out);
                CollectAggregates(*node.hi, out);
            }
        },
        expr.node);
}

Result<ColumnType> InferExprType(const Expr& expr, const TableSchema* schema, std::string_view table_alias) {
    return std::visit(
        [&](const auto& node) -> Result<ColumnType> {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, LiteralExpr>) {
                return std::visit(
                    [](const auto& v) -> ColumnType {
                        using V = std::decay_t<decltype(v)>;
                        if constexpr (std::is_same_v<V, bool>) return ColumnType::Bool;
                        else if constexpr (std::is_same_v<V, int32_t>) return ColumnType::I32;
                        else if constexpr (std::is_same_v<V, int64_t>) return ColumnType::I64;
                        else if constexpr (std::is_same_v<V, uint32_t>) return ColumnType::U32;
                        else if constexpr (std::is_same_v<V, uint64_t>) return ColumnType::U64;
                        else if constexpr (std::is_same_v<V, float>) return ColumnType::F32;
                        else if constexpr (std::is_same_v<V, double>) return ColumnType::F64;
                        else if constexpr (std::is_same_v<V, std::string>) return ColumnType::String;
                        else if constexpr (std::is_same_v<V, Blob>) return ColumnType::Bytes;
                        else return ColumnType::String; // NULL literal default column type
                    },
                    node.value);
            } else if constexpr (std::is_same_v<T, ColumnRefExpr>) {
                if (!schema) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Column '{}' requires a FROM table", node.column);
                }
                if (!QualifierMatches(node.table, schema, table_alias)) {
                    return MAKE_ERROR(ErrorCode::InvalidArgument,
                                      "Unknown table qualifier '{}' for column '{}'",
                                      *node.table, node.column);
                }
                auto cid = FindColumnIdInsensitive(*schema, node.column);
                if (!cid) {
                    return MAKE_ERROR(ErrorCode::NotFound,
                                      "Column '{}' not found in table '{}'",
                                      node.column, schema->name);
                }
                return schema->columns[*cid].type;
            } else if constexpr (std::is_same_v<T, UnaryExpr>) {
                if (node.op == UnaryOp::Not) return ColumnType::Bool;
                auto sub = InferExprType(*node.operand, schema, table_alias);
                if (!sub) return std::unexpected(sub.error());
                if (node.op == UnaryOp::Neg &&
                    (*sub == ColumnType::I32 || *sub == ColumnType::U32 || *sub == ColumnType::U64)) {
                    return ColumnType::I64;
                }
                return *sub;
            } else if constexpr (std::is_same_v<T, BinaryExpr>) {
                if (node.op == BinaryOp::Concat) return ColumnType::String;
                if (node.op == BinaryOp::Eq || node.op == BinaryOp::Neq ||
                    node.op == BinaryOp::Lt || node.op == BinaryOp::Le ||
                    node.op == BinaryOp::Gt || node.op == BinaryOp::Ge ||
                    node.op == BinaryOp::And || node.op == BinaryOp::Or) {
                    return ColumnType::Bool;
                }
                auto lt = InferExprType(*node.lhs, schema, table_alias);
                if (!lt) return std::unexpected(lt.error());
                auto rt = InferExprType(*node.rhs, schema, table_alias);
                if (!rt) return std::unexpected(rt.error());
                if (*lt == ColumnType::F64 || *rt == ColumnType::F64 ||
                    *lt == ColumnType::F32 || *rt == ColumnType::F32) {
                    return ColumnType::F64;
                }
                return ColumnType::I64;
            } else if constexpr (std::is_same_v<T, IsNullExpr> ||
                                 std::is_same_v<T, LikeExpr> ||
                                 std::is_same_v<T, InListExpr> ||
                                 std::is_same_v<T, BetweenExpr>) {
                return ColumnType::Bool;
            } else if constexpr (std::is_same_v<T, AggregateExpr>) {
                switch (node.func) {
                    case AggFunc::Count: return ColumnType::I64;
                    case AggFunc::Avg:   return ColumnType::F64;
                    case AggFunc::Sum: {
                        auto at = InferExprType(*node.arg, schema, table_alias);
                        if (!at) return std::unexpected(at.error());
                        if (*at == ColumnType::F32 || *at == ColumnType::F64) return ColumnType::F64;
                        if (*at == ColumnType::U64) return ColumnType::U64;
                        return ColumnType::I64;
                    }
                    case AggFunc::Min:
                    case AggFunc::Max:
                        return InferExprType(*node.arg, schema, table_alias);
                }
                return ColumnType::I64;
            }
        },
        expr.node);
}

std::string FormatValueForSql(const Value& val) {
    return std::visit(
        [](const auto& x) -> std::string {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, std::monostate>) return "NULL";
            else if constexpr (std::is_same_v<T, bool>) return x ? "TRUE" : "FALSE";
            else if constexpr (std::is_same_v<T, int32_t> || std::is_same_v<T, int64_t> ||
                               std::is_same_v<T, uint32_t> || std::is_same_v<T, uint64_t>) {
                return std::to_string(x);
            } else if constexpr (std::is_same_v<T, float> || std::is_same_v<T, double>) {
                return std::format("{:g}", x);
            } else if constexpr (std::is_same_v<T, std::string>) {
                std::string s = "'";
                for (char c : x) {
                    if (c == '\'') s += "''";
                    else s.push_back(c);
                }
                s.push_back('\'');
                return s;
            } else {
                static constexpr char kHex[] = "0123456789abcdef";
                std::string s = "X'";
                s.reserve(x.size() * 2 + 3);
                for (uint8_t b : x) {
                    s.push_back(kHex[b >> 4]);
                    s.push_back(kHex[b & 0x0F]);
                }
                s.push_back('\'');
                return s;
            }
        },
        val);
}

std::string FormatExpr(const Expr& expr) {
    return std::visit(
        [](const auto& node) -> std::string {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, LiteralExpr>) {
                return FormatValueForSql(node.value);
            } else if constexpr (std::is_same_v<T, ColumnRefExpr>) {
                if (node.table) return *node.table + "." + node.column;
                return node.column;
            } else if constexpr (std::is_same_v<T, UnaryExpr>) {
                switch (node.op) {
                    case UnaryOp::Pos: return "+" + FormatExpr(*node.operand);
                    case UnaryOp::Neg: return "-" + FormatExpr(*node.operand);
                    case UnaryOp::Not: return "NOT " + FormatExpr(*node.operand);
                }
                return {};
            } else if constexpr (std::is_same_v<T, BinaryExpr>) {
                std::string_view op_str = "?";
                switch (node.op) {
                    case BinaryOp::Add:    op_str = "+"; break;
                    case BinaryOp::Sub:    op_str = "-"; break;
                    case BinaryOp::Mul:    op_str = "*"; break;
                    case BinaryOp::Div:    op_str = "/"; break;
                    case BinaryOp::Mod:    op_str = "%"; break;
                    case BinaryOp::Concat: op_str = "||"; break;
                    case BinaryOp::Eq:     op_str = "="; break;
                    case BinaryOp::Neq:    op_str = "!="; break;
                    case BinaryOp::Lt:     op_str = "<"; break;
                    case BinaryOp::Le:     op_str = "<="; break;
                    case BinaryOp::Gt:     op_str = ">"; break;
                    case BinaryOp::Ge:     op_str = ">="; break;
                    case BinaryOp::And:    op_str = "AND"; break;
                    case BinaryOp::Or:     op_str = "OR"; break;
                }
                return FormatExpr(*node.lhs) + " " + std::string(op_str) + " " + FormatExpr(*node.rhs);
            } else if constexpr (std::is_same_v<T, IsNullExpr>) {
                return FormatExpr(*node.operand) + (node.negated ? " IS NOT NULL" : " IS NULL");
            } else if constexpr (std::is_same_v<T, LikeExpr>) {
                return FormatExpr(*node.operand) + (node.negated ? " NOT LIKE " : " LIKE ") +
                       FormatExpr(*node.pattern);
            } else if constexpr (std::is_same_v<T, InListExpr>) {
                std::string out = FormatExpr(*node.operand) + (node.negated ? " NOT IN (" : " IN (");
                for (size_t i = 0; i < node.items.size(); ++i) {
                    if (i > 0) out += ", ";
                    out += FormatExpr(*node.items[i]);
                }
                out += ")";
                return out;
            } else if constexpr (std::is_same_v<T, BetweenExpr>) {
                return FormatExpr(*node.operand) + (node.negated ? " NOT BETWEEN " : " BETWEEN ") +
                       FormatExpr(*node.lo) + " AND " + FormatExpr(*node.hi);
            } else if constexpr (std::is_same_v<T, AggregateExpr>) {
                std::string_view fname = "COUNT";
                switch (node.func) {
                    case AggFunc::Count: fname = "COUNT"; break;
                    case AggFunc::Sum:   fname = "SUM"; break;
                    case AggFunc::Min:   fname = "MIN"; break;
                    case AggFunc::Max:   fname = "MAX"; break;
                    case AggFunc::Avg:   fname = "AVG"; break;
                }
                if (node.star) return std::string(fname) + "(*)";
                return std::string(fname) + "(" + (node.distinct ? "DISTINCT " : "") +
                       FormatExpr(*node.arg) + ")";
            }
        },
        expr.node);
}

// -----------------------------------------------------------------------------
// Aggregate Accumulator
// -----------------------------------------------------------------------------
Result<void> AggAccumulator::Update(const Value& val) {
    if (IsNull(val)) return {};

    if (distinct_) {
        for (const auto& seen : distinct_seen_) {
            if (ValuesEqualForDistinct(seen, val)) return {};
        }
        distinct_seen_.push_back(val);
    }

    switch (func_) {
        case AggFunc::Count:
            ++count_;
            return {};

        case AggFunc::Sum:
        case AggFunc::Avg: {
            if (!IsNumeric(val)) {
                return MAKE_ERROR(ErrorCode::InvalidArgument,
                                  "{} requires numeric values",
                                  func_ == AggFunc::Sum ? "SUM" : "AVG");
            }
            ++count_;
            has_value_ = true;
            if (func_ == AggFunc::Avg || result_type_ == ColumnType::F64 || IsFloat(val)) {
                if (!use_f64_sum_) {
                    sum_f64_ = use_u64_sum_ ? static_cast<double>(sum_u64_)
                                            : static_cast<double>(sum_i64_);
                    use_f64_sum_ = true;
                }
                sum_f64_ += ToDouble(val);
            } else if (result_type_ == ColumnType::U64) {
                uint64_t uv = 0;
                if (TryToUint64(val, uv)) {
                    use_u64_sum_ = true;
                    sum_u64_ += uv;
                } else {
                    if (!use_f64_sum_) {
                        sum_f64_ = static_cast<double>(sum_u64_);
                        use_f64_sum_ = true;
                    }
                    sum_f64_ += ToDouble(val);
                }
            } else {
                int64_t iv = 0;
                if (TryToInt64(val, iv)) {
                    sum_i64_ += iv;
                } else {
                    if (!use_f64_sum_) {
                        sum_f64_ = static_cast<double>(sum_i64_);
                        use_f64_sum_ = true;
                    }
                    sum_f64_ += ToDouble(val);
                }
            }
            return {};
        }

        case AggFunc::Min:
        case AggFunc::Max: {
            if (!has_value_) {
                extrema_ = val;
                has_value_ = true;
                return {};
            }
            auto ord = CompareValues(val, extrema_);
            if (!ord) return std::unexpected(ord.error());
            if ((func_ == AggFunc::Min && *ord == std::partial_ordering::less) ||
                (func_ == AggFunc::Max && *ord == std::partial_ordering::greater)) {
                extrema_ = val;
            }
            return {};
        }
    }
    return {};
}

Result<Value> AggAccumulator::Finalize() const {
    switch (func_) {
        case AggFunc::Count:
            return Value{count_};
        case AggFunc::Sum:
            if (!has_value_) return Value{std::monostate{}};
            if (use_f64_sum_ || result_type_ == ColumnType::F64) return Value{sum_f64_};
            if (use_u64_sum_ || result_type_ == ColumnType::U64) return Value{sum_u64_};
            return Value{sum_i64_};
        case AggFunc::Avg:
            if (!has_value_ || count_ == 0) return Value{std::monostate{}};
            return Value{sum_f64_ / static_cast<double>(count_)};
        case AggFunc::Min:
        case AggFunc::Max:
            if (!has_value_) return Value{std::monostate{}};
            return extrema_;
    }
    return Value{std::monostate{}};
}

} // namespace database::sql
