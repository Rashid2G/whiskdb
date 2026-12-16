#include "network/protocol.hpp"

#include <cstring>

namespace database {

namespace {

inline void AppendBe16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
}

inline void AppendBe32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
}

inline uint16_t ReadBe16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline uint32_t ReadBe32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

} // namespace

void Protocol::EncodeRequestBody(std::vector<uint8_t>& out, const Request& req) {
    const size_t body_len = kRequestHeaderSize + req.payload.size();
    out.reserve(out.size() + body_len);
    AppendBe32(out, req.req_id);
    out.push_back(static_cast<uint8_t>(req.opcode));
    if (!req.payload.empty()) {
        const size_t old = out.size();
        out.resize(old + req.payload.size());
        std::memcpy(out.data() + old, req.payload.data(), req.payload.size());
    }
}

void Protocol::EncodeRequestFrame(std::vector<uint8_t>& out, const Request& req) {
    const uint32_t body_len = static_cast<uint32_t>(kRequestHeaderSize + req.payload.size());
    out.reserve(out.size() + 4 + body_len);
    AppendBe32(out, body_len);
    EncodeRequestBody(out, req);
}

Result<Request> Protocol::DecodeRequestBody(std::span<const uint8_t> body) {
    if (body.size() < kRequestHeaderSize) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Request body too short ({} bytes)", body.size());
    }
    const uint32_t req_id = ReadBe32(body.data());
    const uint8_t op = body[4];
    if (!IsValidOpcode(op)) {
        return MAKE_ERROR(ErrorCode::UnknownOpcode, "Unknown opcode 0x{:02x}", op);
    }
    Request req;
    req.req_id = req_id;
    req.opcode = static_cast<Opcode>(op);
    req.payload.assign(body.begin() + kRequestHeaderSize, body.end());
    return req;
}

void Protocol::EncodeResponseBody(std::vector<uint8_t>& out, const Response& resp) {
    const size_t body_len = kResponseHeaderSize + resp.payload.size();
    out.reserve(out.size() + body_len);
    AppendBe32(out, resp.req_id);
    AppendBe16(out, static_cast<uint16_t>(resp.status));
    AppendBe32(out, resp.exec_us);
    out.push_back(resp.flags);
    if (!resp.payload.empty()) {
        const size_t old = out.size();
        out.resize(old + resp.payload.size());
        std::memcpy(out.data() + old, resp.payload.data(), resp.payload.size());
    }
}

void Protocol::EncodeResponseFrame(std::vector<uint8_t>& out, const Response& resp) {
    const uint32_t body_len = static_cast<uint32_t>(kResponseHeaderSize + resp.payload.size());
    out.reserve(out.size() + 4 + body_len);
    AppendBe32(out, body_len);
    EncodeResponseBody(out, resp);
}

Result<Response> Protocol::DecodeResponseBody(std::span<const uint8_t> body) {
    if (body.size() < kResponseHeaderSize) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Response body too short ({} bytes)", body.size());
    }
    Response resp;
    resp.req_id = ReadBe32(body.data());
    resp.status = static_cast<ErrorCode>(ReadBe16(body.data() + 4));
    resp.exec_us = ReadBe32(body.data() + 6);
    resp.flags = body[10];
    resp.payload.assign(body.begin() + kResponseHeaderSize, body.end());
    return resp;
}

void Protocol::EncodePushBody(std::vector<uint8_t>& out, const PushFrame& push) {
    const size_t body_len = kPushHeaderSize + push.payload.size();
    out.reserve(out.size() + body_len);
    AppendBe32(out, 0); // req_id == 0 identifies server push
    out.push_back(static_cast<uint8_t>(push.event_type));
    const size_t lsn_pos = out.size();
    out.resize(lsn_pos + 13);
    std::memcpy(out.data() + lsn_pos, &push.lsn, 8);
    std::memcpy(out.data() + lsn_pos + 8, &push.table_id, 4);
    out[lsn_pos + 12] = push.flags;
    if (!push.payload.empty()) {
        const size_t old = out.size();
        out.resize(old + push.payload.size());
        std::memcpy(out.data() + old, push.payload.data(), push.payload.size());
    }
}

void Protocol::EncodePushFrame(std::vector<uint8_t>& out, const PushFrame& push) {
    const uint32_t body_len = static_cast<uint32_t>(kPushHeaderSize + push.payload.size());
    out.reserve(out.size() + 4 + body_len);
    AppendBe32(out, body_len);
    EncodePushBody(out, push);
}

Result<PushFrame> Protocol::DecodePushBody(std::span<const uint8_t> body) {
    if (body.size() < kPushHeaderSize) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Push body too short ({} bytes)", body.size());
    }
    if (ReadBe32(body.data()) != 0) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Push frame req_id must be 0");
    }
    PushFrame push;
    push.event_type = static_cast<PushEventType>(body[4]);
    std::memcpy(&push.lsn, body.data() + 5, 8);
    std::memcpy(&push.table_id, body.data() + 13, 4);
    push.flags = body[17];
    push.payload.assign(body.begin() + kPushHeaderSize, body.end());
    return push;
}

bool Protocol::IsPushBody(std::span<const uint8_t> body) noexcept {
    return body.size() >= 4 && ReadBe32(body.data()) == 0;
}

} // namespace database
