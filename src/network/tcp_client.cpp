#include "network/tcp_client.hpp"
#include "network/framing.hpp"

#include <sys/socket.h>
#include <sys/time.h>

namespace database {

TcpClient::TcpClient() : socket_(io_context_) {
    send_buffer_.reserve(4096);
}

TcpClient::~TcpClient() {
    Close();
}

void TcpClient::SetTimeout(std::chrono::milliseconds timeout) {
    timeout_ = timeout;
    if (IsConnected()) ApplySocketTimeouts();
}

void TcpClient::ApplySocketTimeouts() {
    if (!socket_.is_open()) return;
    struct timeval tv{};
    tv.tv_sec = static_cast<time_t>(timeout_.count() / 1000);
    tv.tv_usec = static_cast<suseconds_t>((timeout_.count() % 1000) * 1000);
    ::setsockopt(socket_.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(socket_.native_handle(), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

Result<void> TcpClient::Connect(const std::string& host, uint16_t port) {
    Close();
    asio::error_code ec;
    asio::ip::tcp::resolver resolver(io_context_);
    auto endpoints = resolver.resolve(host, std::to_string(port), ec);
    if (ec) return MAKE_ERROR(ErrorCode::IoError, "Resolve {}:{} failed: {}", host, port, ec.message());

    asio::connect(socket_, endpoints, ec);
    if (ec) return MAKE_ERROR(ErrorCode::IoError, "Connect {}:{} failed: {}", host, port, ec.message());

    socket_.set_option(asio::ip::tcp::no_delay(true), ec);
    ApplySocketTimeouts();
    return {};
}

void TcpClient::Close() {
    if (socket_.is_open()) {
        asio::error_code ec;
        socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
        socket_.close(ec);
    }
    buffered_pushes_.clear();
}

bool TcpClient::IsConnected() const {
    return socket_.is_open();
}

Result<std::vector<uint8_t>> TcpClient::ReadOneBody() {
    if (!IsConnected()) {
        return MAKE_ERROR(ErrorCode::ConnectionClosed, "Not connected");
    }
    uint8_t hdr[4]{};
    asio::error_code ec;
    asio::read(socket_, asio::buffer(hdr, 4), ec);
    if (ec) {
        if (ec == asio::error::eof) return MAKE_ERROR(ErrorCode::ConnectionClosed, "EOF");
        return MAKE_ERROR(ErrorCode::IoError, "Read frame header failed: {}", ec.message());
    }
    const uint32_t body_len = Framing::ReadBe32(hdr);
    if (body_len == 0 || body_len > Framing::MAX_PAYLOAD_SIZE) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Invalid frame body length {}", body_len);
    }
    std::vector<uint8_t> body(body_len);
    asio::read(socket_, asio::buffer(body), ec);
    if (ec) {
        return MAKE_ERROR(ErrorCode::IoError, "Read frame body failed: {}", ec.message());
    }
    return body;
}

Result<Response> TcpClient::Send(Request req) {
    if (!IsConnected()) {
        return MAKE_ERROR(ErrorCode::ConnectionClosed, "Not connected");
    }
    if (req.req_id == 0) {
        req.req_id = next_req_id_++;
        if (next_req_id_ == 0) next_req_id_ = 1;
    }

    send_buffer_.clear();
    Protocol::EncodeRequestFrame(send_buffer_, req);

    asio::error_code ec;
    asio::write(socket_, asio::buffer(send_buffer_), ec);
    if (ec) {
        return MAKE_ERROR(ErrorCode::IoError, "Write request failed: {}", ec.message());
    }

    while (true) {
        auto body_res = ReadOneBody();
        if (!body_res) return std::unexpected(body_res.error());
        if (Protocol::IsPushBody(*body_res)) {
            auto push = Protocol::DecodePushBody(*body_res);
            if (!push) return std::unexpected(push.error());
            buffered_pushes_.push_back(std::move(*push));
            continue;
        }
        return Protocol::DecodeResponseBody(*body_res);
    }
}

Result<PushFrame> TcpClient::ReadPush() {
    if (!buffered_pushes_.empty()) {
        PushFrame p = std::move(buffered_pushes_.front());
        buffered_pushes_.pop_front();
        return p;
    }
    auto body_res = ReadOneBody();
    if (!body_res) return std::unexpected(body_res.error());
    if (!Protocol::IsPushBody(*body_res)) {
        return MAKE_ERROR(ErrorCode::ProtocolError, "Expected PushFrame but received Response");
    }
    return Protocol::DecodePushBody(*body_res);
}

} // namespace database
