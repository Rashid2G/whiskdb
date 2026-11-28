#include "network/server.hpp"

#include <chrono>
#include <cstring>
#include <deque>
#include <optional>

namespace database {

namespace {
constexpr size_t kInitialReadBufferSize = 64 * 1024;
constexpr size_t kShrinkReadBufferThreshold = 256 * 1024;
constexpr size_t kMaxPendingRequests = 1024;
} // namespace

class TcpSession : public std::enable_shared_from_this<TcpSession> {
public:
    TcpSession(asio::ip::tcp::socket socket, Server& server, RequestHandler& handler)
        : socket_(std::move(socket)),
          strand_(asio::make_strand(socket_.get_executor())),
          server_(server),
          handler_(handler) {
        read_buffer_.resize(kInitialReadBufferSize);
    }

    ~TcpSession() {
        Close();
    }

    void Start() {
        asio::error_code ec;
        socket_.set_option(asio::ip::tcp::no_delay(true), ec);
        DoRead();
    }

    void PostClose() {
        auto self = shared_from_this();
        asio::post(strand_, [self]() {
            self->Close();
        });
    }

    void Close() {
        bool expected = false;
        if (!is_closed_.compare_exchange_strong(expected, true)) {
            return;
        }

        pending_requests_.clear();
        write_queue_.clear();

        asio::error_code ec;
        socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
        socket_.close(ec);

        if (auto self = weak_from_this().lock()) {
            server_.UnregisterSession(self);
        }
    }

private:
    struct PendingItem {
        std::optional<Request> req;
        std::optional<Response> immediate_err;
    };

    void DoRead() {
        if (is_closed_ || stop_reading_ || read_in_flight_ ||
            pending_requests_.size() >= kMaxPendingRequests) {
            return;
        }

        // Compact buffer if needed
        if (read_offset_ > 0) {
            if (read_offset_ == write_offset_) {
                read_offset_ = 0;
                write_offset_ = 0;
            } else if (read_buffer_.size() - write_offset_ < 4096) {
                size_t remaining = write_offset_ - read_offset_;
                std::memmove(read_buffer_.data(), read_buffer_.data() + read_offset_, remaining);
                read_offset_ = 0;
                write_offset_ = remaining;
            }
        }

        // Shrink oversized buffer once fully drained
        if (read_offset_ == write_offset_ && read_buffer_.capacity() > kShrinkReadBufferThreshold) {
            std::vector<uint8_t>(kInitialReadBufferSize).swap(read_buffer_);
            read_offset_ = 0;
            write_offset_ = 0;
        }

        // Ensure sufficient capacity for reading
        if (read_buffer_.size() - write_offset_ < 4096) {
            read_buffer_.resize(read_buffer_.size() * 2);
        }

        read_in_flight_ = true;
        auto self = shared_from_this();
        socket_.async_read_some(
            asio::buffer(read_buffer_.data() + write_offset_, read_buffer_.size() - write_offset_),
            asio::bind_executor(strand_, [this, self](const asio::error_code& ec, size_t bytes_transferred) {
                read_in_flight_ = false;
                if (ec || is_closed_) {
                    Close();
                    return;
                }
                write_offset_ += bytes_transferred;
                ProcessIncoming();
            })
        );
    }

    void ProcessIncoming() {
        while (write_offset_ - read_offset_ >= Framing::HEADER_SIZE) {
            std::span<const uint8_t, 4> hdr(read_buffer_.data() + read_offset_, 4);
            auto len_res = Framing::DecodeHeader(hdr);
            if (!len_res) {
                // Oversized frame error: queue PayloadTooLarge, stop reading, close once drained
                Response err_resp;
                err_resp.status = ErrorCode::PayloadTooLarge;
                std::string msg = "Payload length exceeds maximum allowed";
                err_resp.payload.assign(msg.begin(), msg.end());
                err_resp.exec_us = 0;

                stop_reading_ = true;
                close_after_drain_ = true;
                pending_requests_.push_back(PendingItem{std::nullopt, std::move(err_resp)});
                break;
            }

            uint32_t payload_len = *len_res;
            size_t total_frame_len = Framing::HEADER_SIZE + payload_len;

            if (total_frame_len > read_buffer_.size()) {
                size_t remaining = write_offset_ - read_offset_;
                std::vector<uint8_t> new_buf(std::max(read_buffer_.size() * 2, total_frame_len + 8192));
                if (remaining > 0) {
                    std::memcpy(new_buf.data(), read_buffer_.data() + read_offset_, remaining);
                }
                read_buffer_ = std::move(new_buf);
                read_offset_ = 0;
                write_offset_ = remaining;
            }

            if (write_offset_ - read_offset_ < total_frame_len) {
                // Incomplete frame, wait for more data
                break;
            }

            std::span<const uint8_t> frame_payload(read_buffer_.data() + read_offset_ + Framing::HEADER_SIZE, payload_len);
            read_offset_ += total_frame_len;

            auto req_res = Protocol::DecodeRequestBody(frame_payload);
            if (!req_res) {
                Response err_resp;
                err_resp.status = req_res.error().Code();
                std::string msg = req_res.error().Message();
                err_resp.payload.assign(msg.begin(), msg.end());
                err_resp.exec_us = 0;

                // Unknown opcode or protocol error: keep connection open, preserve FIFO order
                pending_requests_.push_back(PendingItem{std::nullopt, std::move(err_resp)});
                continue;
            }

            pending_requests_.push_back(PendingItem{std::move(*req_res), std::nullopt});
        }

        if (read_offset_ == write_offset_ && read_buffer_.capacity() > kShrinkReadBufferThreshold) {
            std::vector<uint8_t>(kInitialReadBufferSize).swap(read_buffer_);
            read_offset_ = 0;
            write_offset_ = 0;
        }

        DispatchNext();
        DoRead();
    }

    void DispatchNext() {
        while (!is_dispatching_ && !pending_requests_.empty() && !is_closed_) {
            PendingItem item = std::move(pending_requests_.front());
            pending_requests_.pop_front();

            if (item.immediate_err.has_value()) {
                const bool close_now = close_after_drain_ && pending_requests_.empty();
                SendResponse(*item.immediate_err, close_now);
                continue;
            }

            is_dispatching_ = true;
            auto self = shared_from_this();
            Request req = std::move(*item.req);
            asio::post(server_.WorkerExecutor(), [this, self, req = std::move(req)]() mutable {
                if (is_closed_) {
                    return;
                }
                auto start_time = std::chrono::steady_clock::now();
                Response resp = handler_(req);
                auto end_time = std::chrono::steady_clock::now();
                if (resp.exec_us == 0) {
                    resp.exec_us = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(end_time - start_time).count());
                }

                asio::post(strand_, [this, self, resp = std::move(resp)]() mutable {
                    is_dispatching_ = false;
                    if (is_closed_) {
                        return;
                    }
                    const bool close_now = close_after_drain_ && pending_requests_.empty();
                    SendResponse(resp, close_now);
                    DispatchNext();
                    DoRead();
                });
            });
            break;
        }
    }

    void SendResponse(const Response& resp, bool close_after) {
        if (close_after) {
            should_close_after_write_ = true;
        }

        std::vector<uint8_t> encoded;
        Protocol::EncodeResponse(encoded, resp);
        write_queue_.push_back(std::move(encoded));

        if (!is_writing_) {
            DoWrite();
        }
    }

    void DoWrite() {
        if (write_queue_.empty()) {
            if (should_close_after_write_) {
                Close();
            }
            return;
        }

        is_writing_ = true;
        write_buffer_.clear();
        while (!write_queue_.empty()) {
            const auto& chunk = write_queue_.front();
            write_buffer_.insert(write_buffer_.end(), chunk.begin(), chunk.end());
            write_queue_.pop_front();
        }

        auto self = shared_from_this();
        asio::async_write(
            socket_,
            asio::buffer(write_buffer_),
            asio::bind_executor(strand_, [this, self](const asio::error_code& ec, size_t /*bytes_transferred*/) {
                is_writing_ = false;
                if (ec || is_closed_) {
                    Close();
                    return;
                }
                if (!write_queue_.empty()) {
                    DoWrite();
                } else if (should_close_after_write_) {
                    Close();
                }
            })
        );
    }

private:
    asio::ip::tcp::socket socket_;
    asio::strand<asio::any_io_executor> strand_;
    Server& server_;
    RequestHandler& handler_;

    std::vector<uint8_t> read_buffer_;
    size_t read_offset_{0};
    size_t write_offset_{0};
    bool read_in_flight_{false};
    bool stop_reading_{false};
    bool close_after_drain_{false};

    std::deque<PendingItem> pending_requests_;
    bool is_dispatching_{false};

    std::vector<uint8_t> write_buffer_;
    std::deque<std::vector<uint8_t>> write_queue_;
    bool is_writing_{false};
    bool should_close_after_write_{false};
    std::atomic<bool> is_closed_{false};
};

Server::Server(std::string host, uint16_t port, RequestHandler handler, idx_t io_threads,
               idx_t worker_threads)
    : host_(std::move(host)),
      port_(port),
      handler_(std::move(handler)),
      io_threads_count_(io_threads > 0 ? io_threads : 1),
      request_pool_(worker_threads > 0 ? worker_threads : 16) {}

Server::~Server() {
    Stop();
}

Result<void> Server::Start() {
    if (is_running_) {
        return {};
    }

    asio::error_code ec;
    asio::ip::tcp::endpoint endpoint;

    asio::ip::tcp::resolver resolver(io_context_);
    auto endpoints = resolver.resolve(host_, std::to_string(port_), ec);
    if (ec) {
        return MakeError(ErrorCode::Internal, "Failed to resolve host: " + ec.message());
    }
    endpoint = *endpoints.begin();

    acceptor_ = std::make_unique<asio::ip::tcp::acceptor>(io_context_);
    acceptor_->open(endpoint.protocol(), ec);
    if (ec) {
        return MakeError(ErrorCode::Internal, "Failed to open acceptor: " + ec.message());
    }

    acceptor_->set_option(asio::ip::tcp::acceptor::reuse_address(true), ec);
    acceptor_->bind(endpoint, ec);
    if (ec) {
        return MakeError(ErrorCode::Internal, "Failed to bind: " + ec.message());
    }

    acceptor_->listen(asio::socket_base::max_listen_connections, ec);
    if (ec) {
        return MakeError(ErrorCode::Internal, "Failed to listen: " + ec.message());
    }

    bound_port_ = acceptor_->local_endpoint(ec).port();
    if (ec) {
        return MakeError(ErrorCode::Internal, "Failed to get bound port: " + ec.message());
    }

    is_running_ = true;
    DoAccept();

    worker_threads_.reserve(io_threads_count_);
    for (idx_t i = 0; i < io_threads_count_; ++i) {
        worker_threads_.emplace_back([this]() {
            io_context_.run();
        });
    }

    return {};
}

void Server::DoAccept() {
    if (!is_running_ || !acceptor_) {
        return;
    }

    acceptor_->async_accept([this](const asio::error_code& ec, asio::ip::tcp::socket socket) {
        if (!ec) {
            auto session = std::make_shared<TcpSession>(std::move(socket), *this, handler_);
            RegisterSession(session);
            session->Start();
        }

        if (is_running_) {
            DoAccept();
        }
    });
}

void Server::Stop() {
    bool expected = true;
    if (!is_running_.compare_exchange_strong(expected, false)) {
        return;
    }

    if (acceptor_) {
        asio::post(io_context_, [this]() {
            if (acceptor_) {
                asio::error_code ec;
                acceptor_->close(ec);
            }
        });
    }

    std::vector<std::shared_ptr<TcpSession>> sessions_to_close;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        sessions_to_close.assign(active_sessions_.begin(), active_sessions_.end());
    }

    for (auto& session : sessions_to_close) {
        session->PostClose();
    }

    request_pool_.stop();
    request_pool_.join();

    io_context_.stop();

    for (auto& th : worker_threads_) {
        if (th.joinable()) {
            th.join();
        }
    }
    worker_threads_.clear();

    // All I/O and worker threads have joined; synchronously release any sockets still open.
    if (acceptor_) {
        asio::error_code ec;
        acceptor_->close(ec);
        acceptor_.reset();
    }
    for (auto& session : sessions_to_close) {
        session->Close();
    }
}

uint16_t Server::Port() const {
    return bound_port_;
}

idx_t Server::ActiveConnections() const {
    return active_connections_.load();
}

void Server::RegisterSession(const std::shared_ptr<TcpSession>& session) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    active_sessions_.insert(session);
    active_connections_ = active_sessions_.size();
}

void Server::UnregisterSession(const std::shared_ptr<TcpSession>& session) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    active_sessions_.erase(session);
    active_connections_ = active_sessions_.size();
}

} // namespace database
