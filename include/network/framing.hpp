#ifndef WHISKDB_NETWORK_FRAMING_HPP
#define WHISKDB_NETWORK_FRAMING_HPP

#include "common/types.hpp"
#include "errors.hpp"

#include <cstdint>
#include <span>

namespace database {

struct Framing {
    static constexpr uint32_t MAX_PAYLOAD_SIZE = 16 * 1024 * 1024;
    static constexpr idx_t HEADER_SIZE = 4;

    static void EncodeHeader(uint32_t payload_len, std::span<uint8_t, 4> out);
    static Result<uint32_t> DecodeHeader(std::span<const uint8_t, 4> in);

    static inline uint32_t ReadBe32(const uint8_t* p) noexcept {
        return (static_cast<uint32_t>(p[0]) << 24) |
               (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) |
               static_cast<uint32_t>(p[3]);
    }

    static inline void WriteBe32(uint8_t* p, uint32_t v) noexcept {
        p[0] = static_cast<uint8_t>((v >> 24) & 0xFFU);
        p[1] = static_cast<uint8_t>((v >> 16) & 0xFFU);
        p[2] = static_cast<uint8_t>((v >> 8) & 0xFFU);
        p[3] = static_cast<uint8_t>(v & 0xFFU);
    }
};

} // namespace database

#endif // WHISKDB_NETWORK_FRAMING_HPP
