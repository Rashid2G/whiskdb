#include "network/ws_codec.hpp"

#include <array>
#include <cctype>
#include <cstring>

namespace database {

namespace {

// Compact RFC 3174 SHA-1 used strictly for RFC 6455 Sec-WebSocket-Accept
std::array<uint8_t, 20> Sha1(std::string_view input) {
    uint32_t h0 = 0x67452301U;
    uint32_t h1 = 0xEFCDAB89U;
    uint32_t h2 = 0x98BADCFEU;
    uint32_t h3 = 0x10325476U;
    uint32_t h4 = 0xC3D2E1F0U;

    const uint64_t bit_len = static_cast<uint64_t>(input.size()) * 8ULL;
    std::vector<uint8_t> msg(input.begin(), input.end());
    msg.push_back(0x80U);
    while ((msg.size() % 64) != 56) msg.push_back(0);
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFU));
    }

    auto rol = [](uint32_t v, unsigned bits) noexcept {
        return (v << bits) | (v >> (32U - bits));
    };

    uint32_t w[80]{};
    for (size_t off = 0; off < msg.size(); off += 64) {
        for (size_t i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(msg[off + i * 4 + 0]) << 24) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(msg[off + i * 4 + 3]);
        }
        for (size_t i = 16; i < 80; ++i) {
            w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }

        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (size_t i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999U; }
            else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1U; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCU; }
            else             { f = b ^ c ^ d;            k = 0xCA62C1D6U; }
            const uint32_t temp = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = temp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }

    std::array<uint8_t, 20> out{};
    const uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; ++i) {
        out[i * 4 + 0] = static_cast<uint8_t>((hs[i] >> 24) & 0xFFU);
        out[i * 4 + 1] = static_cast<uint8_t>((hs[i] >> 16) & 0xFFU);
        out[i * 4 + 2] = static_cast<uint8_t>((hs[i] >> 8) & 0xFFU);
        out[i * 4 + 3] = static_cast<uint8_t>(hs[i] & 0xFFU);
    }
    return out;
}

std::string Base64Encode(std::span<const uint8_t> data) {
    static constexpr char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    for (size_t i = 0; i < data.size(); i += 3) {
        const uint32_t b0 = data[i];
        const uint32_t b1 = (i + 1 < data.size()) ? data[i + 1] : 0;
        const uint32_t b2 = (i + 2 < data.size()) ? data[i + 2] : 0;
        const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kTable[(triple >> 18) & 0x3FU]);
        out.push_back(kTable[(triple >> 12) & 0x3FU]);
        out.push_back((i + 1 < data.size()) ? kTable[(triple >> 6) & 0x3FU] : '=');
        out.push_back((i + 2 < data.size()) ? kTable[triple & 0x3FU] : '=');
    }
    return out;
}

bool ICaseEquals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string_view Trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

} // namespace

std::string WsCodec::ComputeAcceptKey(std::string_view ws_key) {
    static constexpr std::string_view kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    std::string concat;
    concat.reserve(ws_key.size() + kGuid.size());
    concat.append(ws_key);
    concat.append(kGuid);
    const auto digest = Sha1(concat);
    return Base64Encode(digest);
}

Result<std::string> WsCodec::BuildHandshakeResponse(std::string_view http_request) {
    std::string_view key;
    size_t pos = 0;
    while (pos < http_request.size()) {
        size_t nl = http_request.find('\n', pos);
        if (nl == std::string_view::npos) nl = http_request.size();
        const std::string_view line = http_request.substr(pos, nl - pos);
        pos = (nl < http_request.size()) ? (nl + 1) : nl;

        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        const std::string_view name = Trim(line.substr(0, colon));
        if (ICaseEquals(name, "Sec-WebSocket-Key")) {
            key = Trim(line.substr(colon + 1));
            break;
        }
    }

    if (key.empty()) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Missing Sec-WebSocket-Key header");
    }

    const std::string accept = ComputeAcceptKey(key);
    return "HTTP/1.1 101 Switching Protocols\r\n"
           "Upgrade: websocket\r\n"
           "Connection: Upgrade\r\n"
           "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
}

Result<std::pair<size_t, std::optional<WsFrame>>> WsCodec::TryDecodeFrame(std::span<const uint8_t> buf) {
    if (buf.size() < 2) return std::make_pair(size_t{0}, std::optional<WsFrame>{});

    const uint8_t b0 = buf[0];
    const uint8_t b1 = buf[1];
    const bool fin = (b0 & 0x80U) != 0;
    const uint8_t opcode = b0 & 0x0FU;
    const bool masked = (b1 & 0x80U) != 0;
    uint64_t plen = b1 & 0x7FU;
    size_t hdr_len = 2;

    if (plen == 126) {
        if (buf.size() < 4) return std::make_pair(size_t{0}, std::optional<WsFrame>{});
        plen = (static_cast<uint64_t>(buf[2]) << 8) | buf[3];
        hdr_len = 4;
    } else if (plen == 127) {
        if (buf.size() < 10) return std::make_pair(size_t{0}, std::optional<WsFrame>{});
        plen = 0;
        for (int i = 0; i < 8; ++i) {
            plen = (plen << 8) | buf[2 + i];
        }
        hdr_len = 10;
    }

    if (plen > 16ULL * 1024ULL * 1024ULL) {
        return MAKE_ERROR(ErrorCode::PayloadTooLarge, "WebSocket frame exceeds 16 MiB limit");
    }

    const size_t mask_len = masked ? 4 : 0;
    const size_t total = hdr_len + mask_len + static_cast<size_t>(plen);
    if (buf.size() < total) {
        return std::make_pair(size_t{0}, std::optional<WsFrame>{});
    }

    WsFrame frame;
    frame.opcode = opcode;
    frame.fin = fin;
    frame.payload.resize(static_cast<size_t>(plen));

    const uint8_t* src = buf.data() + hdr_len + mask_len;
    if (masked) {
        const uint8_t* mask = buf.data() + hdr_len;
        for (size_t i = 0; i < plen; ++i) {
            frame.payload[i] = src[i] ^ mask[i & 3];
        }
    } else if (plen > 0) {
        std::memcpy(frame.payload.data(), src, static_cast<size_t>(plen));
    }

    return std::make_pair(total, std::optional<WsFrame>(std::move(frame)));
}

void WsCodec::EncodeServerFrame(std::vector<uint8_t>& out, uint8_t opcode, std::span<const uint8_t> payload) {
    const size_t n = payload.size();
    out.reserve(out.size() + 10 + n);
    out.push_back(static_cast<uint8_t>(0x80U | (opcode & 0x0FU))); // FIN=1
    if (n < 126) {
        out.push_back(static_cast<uint8_t>(n));
    } else if (n <= 0xFFFF) {
        out.push_back(126);
        out.push_back(static_cast<uint8_t>((n >> 8) & 0xFFU));
        out.push_back(static_cast<uint8_t>(n & 0xFFU));
    } else {
        out.push_back(127);
        for (int i = 7; i >= 0; --i) {
            out.push_back(static_cast<uint8_t>((static_cast<uint64_t>(n) >> (i * 8)) & 0xFFU));
        }
    }
    if (n > 0) {
        const size_t old = out.size();
        out.resize(old + n);
        std::memcpy(out.data() + old, payload.data(), n);
    }
}

} // namespace database
