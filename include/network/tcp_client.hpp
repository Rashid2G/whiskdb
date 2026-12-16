#ifndef WHISKDB_NETWORK_TCP_CLIENT_HPP
#define WHISKDB_NETWORK_TCP_CLIENT_HPP

#include "common/types.hpp"
#include "errors.hpp"
#include "network/protocol.hpp"

#include <asio.hpp>
#include <chrono>
#include <deque>
#include <string>
#include <vector>

namespace database {

/**
 * @brief Persistent binary TCP client for WhiskDB v2 (supports pipelined req_id & buffered pushes).
 */
class TcpClient {
public:
    TcpClient();
    ~TcpClient();

    TcpClient(const TcpClient&) = delete;
    TcpClient& operator=(const TcpClient&) = delete;

    Result<void> Connect(const std::string& host, uint16_t port);

    /// Sends a request and waits for its matching Response (buffering any interleaved PushFrames).
    Result<Response> Send(Request req);

    /// Reads the next PushFrame (pops buffered push first, otherwise blocks reading from socket).
    Result<PushFrame> ReadPush();

    bool HasBufferedPush() const noexcept { return !buffered_pushes_.empty(); }
    void Close();
    bool IsConnected() const;

    void SetTimeout(std::chrono::milliseconds timeout);
    std::chrono::milliseconds GetTimeout() const noexcept { return timeout_; }

private:
    Result<std::vector<uint8_t>> ReadOneBody();
    void ApplySocketTimeouts();

    asio::io_context io_context_;
    asio::ip::tcp::socket socket_;
    std::chrono::milliseconds timeout_{std::chrono::seconds(10)};
    uint32_t next_req_id_{1};

    std::vector<uint8_t> send_buffer_;
    std::deque<PushFrame> buffered_pushes_;
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_NETWORK_TCP_CLIENT_HPP
