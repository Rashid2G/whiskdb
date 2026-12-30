#include "network/framing.hpp"
#include "network/protocol.hpp"
#include "network/ws_codec.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace {

constexpr size_t kMaxWireInputBytes = 65536;
constexpr size_t kMaxWsFramesPerInput = 32;

void FuzzFramingAndProtocol(std::span<const uint8_t> buf) {
    if (buf.size() >= database::Framing::HEADER_SIZE) {
        std::array<uint8_t, 4> hdr_in{};
        for (size_t i = 0; i < 4; ++i) {
            hdr_in[i] = buf[i];
        }
        auto len_res = database::Framing::DecodeHeader(hdr_in);
        if (len_res) {
            std::array<uint8_t, 4> hdr_out{};
            database::Framing::EncodeHeader(*len_res, hdr_out);
            (void)database::Framing::DecodeHeader(hdr_out);

            const std::span<const uint8_t> body = buf.subspan(database::Framing::HEADER_SIZE);
            if (*len_res <= body.size()) {
                const std::span<const uint8_t> framed = body.subspan(0, *len_res);
                if (auto req = database::Protocol::DecodeRequestBody(framed)) {
                    std::vector<uint8_t> enc;
                    database::Protocol::EncodeRequestFrame(enc, *req);
                }
            }
        }
    }

    if (auto req = database::Protocol::DecodeRequestBody(buf)) {
        std::vector<uint8_t> enc;
        database::Protocol::EncodeRequestBody(enc, *req);
        auto roundtrip = database::Protocol::DecodeRequestBody(enc);
        (void)roundtrip;
    }

    const bool is_push = database::Protocol::IsPushBody(buf);
    (void)is_push;

    if (auto resp = database::Protocol::DecodeResponseBody(buf)) {
        std::vector<uint8_t> enc;
        database::Protocol::EncodeResponseBody(enc, *resp);
        auto roundtrip = database::Protocol::DecodeResponseBody(enc);
        (void)roundtrip;
    }

    if (auto push = database::Protocol::DecodePushBody(buf)) {
        std::vector<uint8_t> enc;
        database::Protocol::EncodePushBody(enc, *push);
        auto roundtrip = database::Protocol::DecodePushBody(enc);
        (void)roundtrip;
    }
}

void FuzzWebSocket(std::span<const uint8_t> buf) {
    // 1. Fuzz HTTP Upgrade handshake parser and Sec-WebSocket-Accept derivation
    const std::string_view http_req(reinterpret_cast<const char*>(buf.data()), buf.size());
    auto hs_res = database::WsCodec::BuildHandshakeResponse(http_req);
    (void)hs_res;
    if (buf.size() <= 128) {
        auto accept_key = database::WsCodec::ComputeAcceptKey(http_req);
        (void)accept_key;
    }

    // 2. Fuzz binary/control WebSocket frame decoding & unmasking in a bounded loop
    size_t offset = 0;
    size_t frames = 0;
    while (offset < buf.size() && frames < kMaxWsFramesPerInput) {
        auto dec_res = database::WsCodec::TryDecodeFrame(buf.subspan(offset));
        if (!dec_res) {
            break;
        }
        const size_t consumed = dec_res->first;
        if (consumed == 0 || consumed > buf.size() - offset) {
            break;
        }
        offset += consumed;
        ++frames;

        if (dec_res->second.has_value()) {
            const database::WsFrame& frame = *dec_res->second;
            if (frame.payload.size() <= kMaxWireInputBytes) {
                std::vector<uint8_t> server_wire;
                database::WsCodec::EncodeServerFrame(server_wire, frame.opcode, frame.payload);
                auto re_dec = database::WsCodec::TryDecodeFrame(server_wire);
                (void)re_dec;
            }
        }
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0 || size > kMaxWireInputBytes) {
        return 0;
    }

    const std::span<const uint8_t> buf(data, size);
    FuzzFramingAndProtocol(buf);
    FuzzWebSocket(buf);
    return 0;
}
