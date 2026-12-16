#ifndef WHISKDB_COMMON_SHA256_HPP
#define WHISKDB_COMMON_SHA256_HPP

#include <array>
#include <span>
#include <string>
#include <string_view>
#include <cstdint>

namespace database {

using Sha256Digest = std::array<uint8_t, 32>;

/**
 * @brief Computes raw 32-byte FIPS 180-4 SHA-256 digest.
 */
Sha256Digest Sha256Raw(std::span<const uint8_t> data);

/**
 * @brief Converts a 32-byte digest to lowercase 64-char hex.
 */
std::string DigestToHex(const Sha256Digest& digest);

/**
 * @brief Computes standard FIPS 180-4 SHA-256 hash.
 * @return Lowercase 64-character hexadecimal string.
 */
std::string Sha256Hex(std::span<const uint8_t> data);

/**
 * @brief Computes standard FIPS 180-4 SHA-256 hash of a string view.
 * @return Lowercase 64-character hexadecimal string.
 */
std::string Sha256Hex(std::string_view text);

} // namespace database

#endif // WHISKDB_COMMON_SHA256_HPP
