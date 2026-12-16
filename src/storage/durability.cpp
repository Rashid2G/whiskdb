#include "storage/durability.hpp"

#include <algorithm>
#include <cctype>
#include <string>

namespace database {

Result<DurabilityMode> ParseDurabilityMode(std::string_view s) {
    std::string lower;
    lower.reserve(s.size());
    for (char c : s) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }

    if (lower == "strict" || lower == "sync") {
        return DurabilityMode::Strict;
    }
    if (lower == "relaxed" || lower == "async") {
        return DurabilityMode::Relaxed;
    }
    if (lower == "ephemeral" || lower == "memory_only" || lower == "memory") {
        return DurabilityMode::Ephemeral;
    }
    return MAKE_ERROR(ErrorCode::InvalidArgument,
                      "Unsupported durability mode '{}' (expected: strict | relaxed | ephemeral)", s);
}

std::string_view ToString(DurabilityMode m) noexcept {
    switch (m) {
        case DurabilityMode::Strict:    return "strict";
        case DurabilityMode::Relaxed:   return "relaxed";
        case DurabilityMode::Ephemeral: return "ephemeral";
    }
    return "relaxed";
}

} // namespace database
