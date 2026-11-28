#include "network/protocol.hpp"

namespace database {

void Protocol::EncodeRequest(std::vector<uint8_t>& out, const Request& req) {
    uint32_t payload_len = static_cast<uint32_t>(1 + req.payload.size());
    size_t orig_size = out.size();
    out.resize(orig_size + 4);
    std::span<uint8_t, 4> hdr(out.data() + orig_size, 4);
    Framing::EncodeHeader(payload_len, hdr);

    out.push_back(static_cast<uint8_t>(req.opcode));
    out.insert(out.end(), req.payload.begin(), req.payload.end());
}

Result<Request> Protocol::DecodeRequestBody(std::span<const uint8_t> body) {
    if (body.empty()) {
        return MakeError(ErrorCode::ProtocolError, "Request payload is empty");
    }

    uint8_t raw_opcode = body[0];
    if (!IsValidOpcode(raw_opcode)) {
        return MakeError(ErrorCode::UnknownOpcode, "Unknown opcode");
    }

    Request req;
    req.opcode = static_cast<Opcode>(raw_opcode);
    auto payload_span = body.subspan(1);
    req.payload.assign(payload_span.begin(), payload_span.end());
    return req;
}

Result<Request> Protocol::DecodeRequestFrame(std::span<const uint8_t> frame) {
    if (frame.size() < Framing::HEADER_SIZE) {
        return MakeError(ErrorCode::ProtocolError, "Truncated request frame header");
    }
    auto len_res = Framing::DecodeHeader(std::span<const uint8_t, 4>(frame.data(), 4));
    if (!len_res) {
        return std::unexpected(len_res.error());
    }
    if (*len_res != frame.size() - Framing::HEADER_SIZE) {
        return MakeError(ErrorCode::ProtocolError, "Request frame length does not match buffer size");
    }
    return DecodeRequestBody(frame.subspan(Framing::HEADER_SIZE));
}

void Protocol::EncodeResponse(std::vector<uint8_t>& out, const Response& resp) {
    uint32_t payload_len = static_cast<uint32_t>(RESPONSE_HEADER_SIZE + resp.payload.size());
    size_t orig_size = out.size();
    out.resize(orig_size + 4);
    std::span<uint8_t, 4> hdr(out.data() + orig_size, 4);
    Framing::EncodeHeader(payload_len, hdr);

    uint16_t status_val = static_cast<uint16_t>(resp.status);
    out.push_back(static_cast<uint8_t>((status_val >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(status_val & 0xFF));

    for (int i = 7; i >= 0; --i) {
        out.push_back(static_cast<uint8_t>((resp.exec_us >> (i * 8)) & 0xFF));
    }

    out.insert(out.end(), resp.payload.begin(), resp.payload.end());
}

Result<Response> Protocol::DecodeResponseBody(std::span<const uint8_t> body) {
    if (body.size() < RESPONSE_HEADER_SIZE) {
        return MakeError(ErrorCode::ProtocolError, "Response buffer smaller than response header size");
    }

    uint16_t status_val = (static_cast<uint16_t>(body[0]) << 8) | static_cast<uint16_t>(body[1]);
    uint64_t exec_us = 0;
    for (int i = 0; i < 8; ++i) {
        exec_us = (exec_us << 8) | static_cast<uint64_t>(body[2 + i]);
    }

    Response resp;
    resp.status = static_cast<ErrorCode>(status_val);
    resp.exec_us = exec_us;
    auto payload_span = body.subspan(RESPONSE_HEADER_SIZE);
    resp.payload.assign(payload_span.begin(), payload_span.end());
    return resp;
}

Result<Response> Protocol::DecodeResponseFrame(std::span<const uint8_t> frame) {
    if (frame.size() < Framing::HEADER_SIZE) {
        return MakeError(ErrorCode::ProtocolError, "Truncated response frame header");
    }
    auto len_res = Framing::DecodeHeader(std::span<const uint8_t, 4>(frame.data(), 4));
    if (!len_res) {
        return std::unexpected(len_res.error());
    }
    if (*len_res != frame.size() - Framing::HEADER_SIZE) {
        return MakeError(ErrorCode::ProtocolError, "Response frame length does not match buffer size");
    }
    return DecodeResponseBody(frame.subspan(Framing::HEADER_SIZE));
}

} // namespace database
