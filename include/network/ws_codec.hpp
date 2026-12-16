#ifndef WHISKDB_NETWORK_WS_CODEC_HPP
#define WHISKDB_NETWORK_WS_CODEC_HPP

#include "errors.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace database {

/**
 * @brief Minimal zero-dependency RFC 6455 Binary WebSocket codec.
 *
 * Enables WhiskDB to serve both raw binary TCP and browser WebSocket (`ws://`)
 * clients on the exact same port with zero third-party HTTP/WS libraries.
 */
struct WsFrame {
    uint8_t opcode{0x02}; // 0x02 = binary, 0x08 = close, 0x09 = ping, 0x0A = pong
    bool fin{true};
    std::vector<uint8_t> payload;
};

class WsCodec {
public:
    /// Parses an HTTP Upgrade request header and builds the `HTTP/1.1 101 Switching Protocols` response.
    static Result<std::string> BuildHandshakeResponse(std::string_view http_request);

    /// Computes RFC 6455 `Sec-WebSocket-Accept` from `Sec-WebSocket-Key`.
    static std::string ComputeAcceptKey(std::string_view ws_key);

    /// Attempts to decode one complete WebSocket frame from `buf`.
    /// Returns bytes consumed (>0) + decoded frame, or 0 if more bytes are needed.
    static Result<std::pair<size_t, std::optional<WsFrame>>> TryDecodeFrame(std::span<const uint8_t> buf);

    /// Encodes a server-to-client (unmasked) WebSocket frame.
    static void EncodeServerFrame(std::vector<uint8_t>& out, uint8_t opcode, std::span<const uint8_t> payload);
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_NETWORK_WS_CODEC_HPP
