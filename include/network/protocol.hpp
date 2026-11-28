#ifndef WHISKDB_NETWORK_PROTOCOL_HPP
#define WHISKDB_NETWORK_PROTOCOL_HPP

#include "common/types.hpp"
#include "errors.hpp"
#include "network/framing.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace database {

enum class Opcode : uint8_t {
    Ping         = 0x01,
    SqlQuery     = 0x02,
    WhiskPublish = 0x03,
    WhiskCall    = 0x04,
    WhiskList    = 0x05,
    Logs         = 0x06,
    Snapshot     = 0x07,
    WhiskDelete  = 0x08,
    Stats        = 0x09
};

constexpr bool IsValidOpcode(uint8_t raw_opcode) noexcept {
    return raw_opcode >= static_cast<uint8_t>(Opcode::Ping) &&
           raw_opcode <= static_cast<uint8_t>(Opcode::Stats);
}

constexpr std::string_view ToString(Opcode opcode) noexcept {
    switch (opcode) {
        case Opcode::Ping:         return "Ping";
        case Opcode::SqlQuery:     return "SqlQuery";
        case Opcode::WhiskPublish: return "WhiskPublish";
        case Opcode::WhiskCall:    return "WhiskCall";
        case Opcode::WhiskList:    return "WhiskList";
        case Opcode::Logs:         return "Logs";
        case Opcode::Snapshot:     return "Snapshot";
        case Opcode::WhiskDelete:  return "WhiskDelete";
        case Opcode::Stats:        return "Stats";
    }
    return "Unknown";
}

struct Request {
    Opcode opcode{Opcode::Ping};
    std::vector<uint8_t> payload;
};

struct Response {
    ErrorCode status = ErrorCode::Ok;
    uint64_t exec_us = 0;
    std::vector<uint8_t> payload;

    bool IsOk() const noexcept { return status == ErrorCode::Ok; }
};

struct Protocol {
    static constexpr idx_t REQUEST_HEADER_SIZE = 1;     // [u8 opcode]
    static constexpr idx_t RESPONSE_HEADER_SIZE = 10;   // [u16 BE ErrorCode][u64 BE exec_us]

    /// Encodes request frame into `out` (appends: [u32 BE len][u8 opcode][payload])
    static void EncodeRequest(std::vector<uint8_t>& out, const Request& req);

    /// Decodes a deframed request body ([u8 opcode][payload])
    static Result<Request> DecodeRequestBody(std::span<const uint8_t> body);

    /// Decodes a complete request frame ([u32 BE len][u8 opcode][payload])
    static Result<Request> DecodeRequestFrame(std::span<const uint8_t> frame);

    /// Encodes response frame into `out` (appends: [u32 BE len][u16 BE ErrorCode][u64 BE exec_us][payload])
    static void EncodeResponse(std::vector<uint8_t>& out, const Response& resp);

    /// Decodes a deframed response body ([u16 BE ErrorCode][u64 BE exec_us][payload])
    static Result<Response> DecodeResponseBody(std::span<const uint8_t> body);

    /// Decodes a complete response frame ([u32 BE len][u16 BE ErrorCode][u64 BE exec_us][payload])
    static Result<Response> DecodeResponseFrame(std::span<const uint8_t> frame);
};

inline void EncodeRequest(std::vector<uint8_t>& out, const Request& req) {
    Protocol::EncodeRequest(out, req);
}

inline Result<Request> DecodeRequestBody(std::span<const uint8_t> body) {
    return Protocol::DecodeRequestBody(body);
}

inline Result<Request> DecodeRequestFrame(std::span<const uint8_t> frame) {
    return Protocol::DecodeRequestFrame(frame);
}

inline void EncodeResponse(std::vector<uint8_t>& out, const Response& resp) {
    Protocol::EncodeResponse(out, resp);
}

inline Result<Response> DecodeResponseBody(std::span<const uint8_t> body) {
    return Protocol::DecodeResponseBody(body);
}

inline Result<Response> DecodeResponseFrame(std::span<const uint8_t> frame) {
    return Protocol::DecodeResponseFrame(frame);
}

} // namespace database

#endif // WHISKDB_NETWORK_PROTOCOL_HPP
