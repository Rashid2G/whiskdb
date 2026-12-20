#include "network/server.hpp"
#include "logger.hpp"
#include "network/framing.hpp"
#include "network/ws_codec.hpp"
#include "store/wbin.hpp"

#include <cctype>
#include <cstring>
#include <format>

#ifndef WHISKDB_VERSION
#define WHISKDB_VERSION "0.2.0"
#endif

namespace database {

class ClientSession : public std::enable_shared_from_this<ClientSession> {
public:
    enum class Transport : uint8_t { Detecting, RawTcp, WebSocket, HttpClosing };

    ClientSession(SessionId id, asio::ip::tcp::socket socket, Server& server)
        : id_(id), socket_(std::move(socket)), server_(server) {
        read_buf_.reserve(8192);
        write_scratch_.reserve(8192);
    }

    SessionId Id() const noexcept { return id_; }
    void MarkAuthAttempted() noexcept { auth_attempted_.store(true, std::memory_order_release); }
    bool HasAuthAttempted() const noexcept { return auth_attempted_.load(std::memory_order_acquire); }

    void Start() {
        asio::error_code ec;
        socket_.set_option(asio::ip::tcp::no_delay(true), ec);
        DoRead();
    }

    void Close() {
        auto self = shared_from_this();
        asio::post(server_.io_context_, [self]() { self->CloseOnIo(); });
    }

    /// Thread-safe: enqueues an encoded protocol body (reply or push) onto this session's outbound queue.
    void SendBody(SharedPayload body) {
        auto self = shared_from_this();
        asio::post(server_.io_context_, [self, body = std::move(body)]() mutable {
            self->EnqueueOutboundOnIo(OutboundItem{OutboundKind::ProtocolBody, std::move(body), {}});
        });
    }

    void SendRawBytes(std::string bytes) {
        auto self = shared_from_this();
        asio::post(server_.io_context_, [self, bytes = std::move(bytes)]() mutable {
            self->EnqueueOutboundOnIo(OutboundItem{OutboundKind::RawBytes, nullptr, std::move(bytes)});
        });
    }

    void SendRawBytesAndClose(std::string bytes) {
        auto self = shared_from_this();
        asio::post(server_.io_context_, [self, bytes = std::move(bytes)]() mutable {
            self->EnqueueOutboundOnIo(OutboundItem{OutboundKind::RawBytesAndClose, nullptr, std::move(bytes)});
        });
    }

private:
    static constexpr size_t kMaxOutboundQueue = 4096;

    enum class OutboundKind : uint8_t { ProtocolBody, RawBytes, RawBytesAndClose, WsPong };
    struct OutboundItem {
        OutboundKind kind{OutboundKind::ProtocolBody};
        SharedPayload body;
        std::string raw;
    };

    void EnqueueOutboundOnIo(OutboundItem item) {
        if (closed_) return;
        if (outbound_.size() >= kMaxOutboundQueue) {
            LOG_WARN("Session {} outbound queue full; closing slow consumer", id_);
            CloseOnIo();
            return;
        }
        const bool idle = outbound_.empty();
        outbound_.push_back(std::move(item));
        if (idle) DoWrite();
    }

    void SendRawBytesOnIo(std::string bytes) {
        EnqueueOutboundOnIo(OutboundItem{OutboundKind::RawBytes, nullptr, std::move(bytes)});
    }

    void SendRawBytesAndCloseOnIo(std::string bytes) {
        EnqueueOutboundOnIo(OutboundItem{OutboundKind::RawBytesAndClose, nullptr, std::move(bytes)});
    }

    void SendWsPongOnIo(std::span<const uint8_t> payload) {
        EnqueueOutboundOnIo(OutboundItem{
            OutboundKind::WsPong,
            nullptr,
            std::string(reinterpret_cast<const char*>(payload.data()), payload.size()),
        });
    }

    bool DispatchWsBinaryMessage(std::span<const uint8_t> payload) {
        auto req_res = Protocol::DecodeRequestBody(payload);
        if (!req_res) return false;
        server_.DispatchClientRequest(id_, weak_from_this(), std::move(*req_res));
        return true;
    }

    void CloseOnIo() {
        if (closed_) return;
        closed_ = true;
        asio::error_code ec;
        socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
        socket_.close(ec);
        server_.UnregisterSession(id_);
    }

    void DoRead() {
        auto self = shared_from_this();
        socket_.async_read_some(asio::buffer(temp_chunk_),
            [self](const asio::error_code& ec, size_t n) {
                if (ec) {
                    self->CloseOnIo();
                    return;
                }
                const size_t old = self->read_buf_.size();
                self->read_buf_.resize(old + n);
                std::memcpy(self->read_buf_.data() + old, self->temp_chunk_.data(), n);
                if (!self->ProcessBuffer()) {
                    self->CloseOnIo();
                    return;
                }
                self->DoRead();
            });
    }

    bool ProcessBuffer() {
        if (transport_ == Transport::HttpClosing) {
            read_buf_.clear();
            return true;
        }
        if (transport_ == Transport::Detecting) {
            if (read_buf_.size() < 4) return true;
            if (std::memcmp(read_buf_.data(), "GET ", 4) == 0) {
                // Wait for end of HTTP headers "\r\n\r\n"
                std::string_view sv(reinterpret_cast<const char*>(read_buf_.data()), read_buf_.size());
                const size_t hdr_end = sv.find("\r\n\r\n");
                if (hdr_end == std::string_view::npos) {
                    return read_buf_.size() < 16384; // cap header size
                }
                const std::string_view req_hdrs = sv.substr(0, hdr_end + 4);
                auto has_ws_key = [&]() noexcept {
                    constexpr std::string_view kNeedle = "sec-websocket-key:";
                    if (req_hdrs.size() < kNeedle.size()) return false;
                    for (size_t pos = 0; pos + kNeedle.size() <= req_hdrs.size(); ++pos) {
                        bool match = true;
                        for (size_t k = 0; k < kNeedle.size(); ++k) {
                            if (static_cast<char>(std::tolower(static_cast<unsigned char>(req_hdrs[pos + k]))) !=
                                kNeedle[k]) {
                                match = false;
                                break;
                            }
                        }
                        if (match && (pos == 0 || req_hdrs[pos - 1] == '\n')) {
                            return true;
                        }
                    }
                    return false;
                };

                if (!has_ws_key()) {
                    const std::string_view req_line = req_hdrs.substr(0, req_hdrs.find("\r\n"));
                    std::string_view req_target;
                    if (req_line.size() > 4) {
                        const size_t sp2 = req_line.find(' ', 4);
                        req_target = (sp2 != std::string_view::npos)
                                         ? req_line.substr(4, sp2 - 4)
                                         : req_line.substr(4);
                        if (const size_t q = req_target.find('?'); q != std::string_view::npos) {
                            req_target = req_target.substr(0, q);
                        }
                    }
                    transport_ = Transport::HttpClosing;
                    read_buf_.clear();
                    if (req_target == "/health" || req_target == "/") {
                        Server::ActorTask health_task;
                        health_task.kind = Server::ActorTask::Kind::HttpHealth;
                        health_task.session_id = id_;
                        health_task.session = weak_from_this();
                        server_.EnqueueActorTask(std::move(health_task));
                    } else {
                        SendRawBytesAndCloseOnIo(
                            "HTTP/1.1 404 Not Found\r\n"
                            "Content-Type: application/json\r\n"
                            "Connection: close\r\n"
                            "Content-Length: 21\r\n"
                            "\r\n"
                            R"({"error":"not found"})");
                    }
                    return true;
                }

                auto hs = WsCodec::BuildHandshakeResponse(req_hdrs);
                if (!hs) {
                    LOG_WARN("Session {} invalid WebSocket handshake: {}", id_, hs.error().Message());
                    return false;
                }
                read_buf_.erase(read_buf_.begin(), read_buf_.begin() + static_cast<ptrdiff_t>(hdr_end + 4));
                transport_ = Transport::WebSocket;
                // Enqueue synchronously on the I/O thread so HTTP 101 strictly precedes any pipelined Pong/frames.
                SendRawBytesOnIo(std::move(*hs));
            } else {
                transport_ = Transport::RawTcp;
            }
        }

        if (transport_ == Transport::RawTcp) {
            size_t offset = 0;
            while (read_buf_.size() - offset >= Framing::HEADER_SIZE) {
                const uint32_t body_len = Framing::ReadBe32(read_buf_.data() + offset);
                if (body_len == 0 || body_len > Framing::MAX_PAYLOAD_SIZE) {
                    LOG_WARN("Session {} invalid TCP frame length {}", id_, body_len);
                    return false;
                }
                if (read_buf_.size() - offset < Framing::HEADER_SIZE + body_len) break;

                auto body = std::span<const uint8_t>(read_buf_.data() + offset + Framing::HEADER_SIZE, body_len);
                offset += Framing::HEADER_SIZE + body_len;

                auto req_res = Protocol::DecodeRequestBody(body);
                if (!req_res) {
                    Response err_resp;
                    err_resp.req_id = 0;
                    err_resp.status = req_res.error().Code();
                    auto err_body = std::make_shared<std::vector<uint8_t>>();
                    Protocol::EncodeResponseBody(*err_body, err_resp);
                    EnqueueOutboundOnIo(OutboundItem{OutboundKind::ProtocolBody, std::move(err_body), {}});
                    return false;
                }
                server_.DispatchClientRequest(id_, weak_from_this(), std::move(*req_res));
            }
            if (offset > 0) {
                read_buf_.erase(read_buf_.begin(), read_buf_.begin() + static_cast<ptrdiff_t>(offset));
            }
            return true;
        }

        // Binary WebSocket transport (RFC 6455 §5.4 fragmentation + interleaved control frames)
        size_t offset = 0;
        while (offset < read_buf_.size()) {
            auto dec = WsCodec::TryDecodeFrame(
                std::span<const uint8_t>(read_buf_.data() + offset, read_buf_.size() - offset));
            if (!dec) {
                LOG_WARN("Session {} WS frame error: {}", id_, dec.error().Message());
                return false;
            }
            const auto& [consumed, frame_opt] = *dec;
            if (consumed == 0 || !frame_opt) break;
            offset += consumed;

            const WsFrame& f = *frame_opt;

            // Control frames (0x08 Close, 0x09 Ping, 0x0A Pong): never fragmented, payload <= 125,
            // and permitted inside an in-progress fragmented data message per RFC 6455 §5.4/§5.5.
            if ((f.opcode & 0x08U) != 0) {
                if (!f.fin || f.payload.size() > 125) {
                    LOG_WARN("Session {} invalid WS control frame (opcode=0x{:x}, fin={}, len={})",
                             id_, f.opcode, f.fin, f.payload.size());
                    return false;
                }
                if (f.opcode == 0x08) { // Close
                    return false;
                }
                if (f.opcode == 0x09) { // Ping -> Pong
                    SendWsPongOnIo(f.payload);
                    continue;
                }
                if (f.opcode == 0x0A) { // Pong
                    continue;
                }
                LOG_WARN("Session {} unsupported WS control opcode 0x{:x}", id_, f.opcode);
                return false;
            }

            if (f.opcode == 0x00) { // Continuation frame
                if (!ws_in_frag_) {
                    LOG_WARN("Session {} unexpected WS continuation frame", id_);
                    return false;
                }
                if (f.payload.size() > Framing::MAX_PAYLOAD_SIZE - ws_frag_buf_.size()) {
                    LOG_WARN("Session {} fragmented WS message exceeds max payload size", id_);
                    return false;
                }
                ws_frag_buf_.insert(ws_frag_buf_.end(), f.payload.begin(), f.payload.end());
                if (f.fin) {
                    const uint8_t msg_opcode = ws_frag_opcode_;
                    ws_in_frag_ = false;
                    ws_frag_opcode_ = 0;
                    const bool ok = (msg_opcode != 0x02) || DispatchWsBinaryMessage(ws_frag_buf_);
                    ws_frag_buf_.clear();
                    if (ws_frag_buf_.capacity() > 65536) {
                        ws_frag_buf_.shrink_to_fit();
                    }
                    if (!ok) return false;
                }
                continue;
            }

            if (f.opcode == 0x01 || f.opcode == 0x02) { // Text or Binary data frame
                if (ws_in_frag_) {
                    LOG_WARN("Session {} new WS data frame while fragmented message in progress", id_);
                    return false;
                }
                if (f.payload.size() > Framing::MAX_PAYLOAD_SIZE) {
                    LOG_WARN("Session {} WS frame exceeds max payload size", id_);
                    return false;
                }
                if (f.fin) {
                    if (f.opcode == 0x02 && !DispatchWsBinaryMessage(f.payload)) {
                        return false;
                    }
                } else {
                    ws_in_frag_ = true;
                    ws_frag_opcode_ = f.opcode;
                    ws_frag_buf_.assign(f.payload.begin(), f.payload.end());
                }
                continue;
            }

            LOG_WARN("Session {} unsupported WS data opcode 0x{:x}", id_, f.opcode);
            return false;
        }
        if (offset > 0) {
            read_buf_.erase(read_buf_.begin(), read_buf_.begin() + static_cast<ptrdiff_t>(offset));
        }
        return true;
    }

    void DoWrite() {
        if (closed_ || outbound_.empty()) return;

        // Batch contiguous outbound items into one reusable write_scratch_ syscall!
        write_scratch_.clear();
        size_t batched = 0;
        bool close_after_write = false;
        while (!outbound_.empty() && write_scratch_.size() < 65536 && batched < 64) {
            const auto& item = outbound_.front();
            if (item.kind == OutboundKind::RawBytes || item.kind == OutboundKind::RawBytesAndClose) {
                const size_t old = write_scratch_.size();
                write_scratch_.resize(old + item.raw.size());
                std::memcpy(write_scratch_.data() + old, item.raw.data(), item.raw.size());
                if (item.kind == OutboundKind::RawBytesAndClose) {
                    close_after_write = true;
                }
            } else if (item.kind == OutboundKind::WsPong) {
                WsCodec::EncodeServerFrame(
                    write_scratch_, 0x0A,
                    std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(item.raw.data()), item.raw.size()));
            } else if (item.body) {
                if (transport_ == Transport::WebSocket) {
                    WsCodec::EncodeServerFrame(write_scratch_, 0x02, *item.body);
                } else {
                    const uint32_t len = static_cast<uint32_t>(item.body->size());
                    const size_t old = write_scratch_.size();
                    write_scratch_.resize(old + 4 + len);
                    Framing::WriteBe32(write_scratch_.data() + old, len);
                    if (len > 0) std::memcpy(write_scratch_.data() + old + 4, item.body->data(), len);
                }
            }
            outbound_.pop_front();
            ++batched;
            if (close_after_write) break;
        }

        auto self = shared_from_this();
        asio::async_write(socket_, asio::buffer(write_scratch_),
            [self, close_after_write](const asio::error_code& ec, size_t) {
                if (ec || close_after_write) {
                    self->CloseOnIo();
                    return;
                }
                if (!self->outbound_.empty()) {
                    self->DoWrite();
                }
            });
    }

    SessionId id_;
    asio::ip::tcp::socket socket_;
    Server& server_;
    Transport transport_{Transport::Detecting};
    bool closed_{false};
    std::atomic<bool> auth_attempted_{false};

    std::vector<uint8_t> ws_frag_buf_;
    uint8_t ws_frag_opcode_{0};
    bool ws_in_frag_{false};

    std::array<uint8_t, 8192> temp_chunk_{};
    std::vector<uint8_t> read_buf_;
    std::vector<uint8_t> write_scratch_;
    std::deque<OutboundItem> outbound_;
};

// -----------------------------------------------------------------------------
// Server Implementation
// -----------------------------------------------------------------------------
Server::Server(std::string host, uint16_t port, Engine& engine)
    : host_(std::move(host)), port_(port), engine_(engine) {}

Server::~Server() {
    Stop();
}

Result<void> Server::Start() {
    if (running_.exchange(true)) return {};

    io_context_.restart();

    try {
        asio::ip::tcp::endpoint ep(asio::ip::make_address(host_), port_);
        acceptor_ = std::make_unique<asio::ip::tcp::acceptor>(io_context_);
        acceptor_->open(ep.protocol());
        acceptor_->set_option(asio::ip::tcp::acceptor::reuse_address(true));
        acceptor_->bind(ep);
        acceptor_->listen(asio::socket_base::max_listen_connections);
        bound_port_ = acceptor_->local_endpoint().port();
    } catch (const std::exception& e) {
        running_.store(false);
        return MAKE_ERROR(ErrorCode::IoError, "Failed to bind {}:{}: {}", host_, port_, e.what());
    }

    if (engine_.Wal() && engine_.Durability() == DurabilityMode::Strict) {
        engine_.Wal()->SetDurableCallback([this](lsn_t new_lsn) { OnDurableLsnAdvanced(new_lsn); });
    }

    engine_.SetTickScheduleCallback([this](std::string mod, uint64_t interval_ms) {
        OnTickScheduleUpdated(std::move(mod), interval_ms);
    });
    {
        auto initial_ticks = engine_.ListTickSchedules();
        asio::post(io_context_, [this, initial = std::move(initial_ticks)]() {
            const auto now = std::chrono::steady_clock::now();
            for (const auto& [mod, ms] : initial) {
                if (ms == 0) continue;
                tick_schedules_[mod] = TickScheduleEntry{
                    .interval_ms = ms,
                    .last_fired = now,
                    .next_fire = now + std::chrono::milliseconds(ms),
                    .in_flight = false,
                };
            }
            ArmTickTimerOnIo();
        });
    }

    compile_pool_ = std::make_unique<asio::thread_pool>(1);
    actor_stop_ = false;
    actor_thread_ = std::thread(&Server::ActorLoop, this);
    DoAccept();
    io_thread_ = std::thread([this]() { io_context_.run(); });
    return {};
}

void Server::Stop() {
    if (!running_.exchange(false)) return;

    engine_.SetTickScheduleCallback(nullptr);
    if (engine_.Wal()) {
        engine_.Wal()->SetDurableCallback(nullptr);
    }

    asio::post(io_context_, [this]() {
        asio::error_code ec;
        ++tick_timer_gen_;
        tick_timer_.cancel();
        tick_schedules_.clear();
        if (acceptor_) acceptor_->close(ec);
        std::vector<std::shared_ptr<ClientSession>> to_close;
        {
            std::lock_guard<std::mutex> lk(sessions_mu_);
            for (auto& [_, s] : sessions_) to_close.push_back(s);
            sessions_.clear();
        }
        for (auto& s : to_close) s->Close();
    });

    io_context_.stop();
    if (io_thread_.joinable()) io_thread_.join();

    if (compile_pool_) {
        compile_pool_->stop();
        compile_pool_->join();
        compile_pool_.reset();
    }

    {
        std::lock_guard<std::mutex> lk(actor_mu_);
        actor_stop_ = true;
    }
    actor_cv_.notify_all();
    if (actor_thread_.joinable()) actor_thread_.join();

    {
        std::lock_guard<std::mutex> lk(hold_mu_);
        held_items_.clear();
    }
}

void Server::DoAccept() {
    if (!running_.load(std::memory_order_relaxed)) return;
    acceptor_->async_accept([this](const asio::error_code& ec, asio::ip::tcp::socket sock) {
        if (!ec && running_.load(std::memory_order_relaxed)) {
            const SessionId sid = next_session_id_.fetch_add(1, std::memory_order_relaxed);
            auto sess = std::make_shared<ClientSession>(sid, std::move(sock), *this);
            {
                std::lock_guard<std::mutex> lk(sessions_mu_);
                sessions_[sid] = sess;
            }
            active_connections_.fetch_add(1, std::memory_order_relaxed);
            {
                ActorTask open_task;
                open_task.kind = ActorTask::Kind::SessionOpened;
                open_task.session_id = sid;
                EnqueueActorTask(std::move(open_task));
            }
            sess->Start();
        }
        if (running_.load(std::memory_order_relaxed)) {
            DoAccept();
        }
    });
}

void Server::UnregisterSession(SessionId id) {
    bool removed = false;
    {
        std::lock_guard<std::mutex> lk(sessions_mu_);
        removed = (sessions_.erase(id) > 0);
    }
    if (removed) {
        active_connections_.fetch_sub(1, std::memory_order_relaxed);
        ActorTask task;
        task.kind = ActorTask::Kind::SessionClosed;
        task.session_id = id;
        EnqueueActorTask(std::move(task));
    }
}

void Server::DispatchClientRequest(SessionId session_id,
                                   std::weak_ptr<ClientSession> session,
                                   Request req) {
    if (req.opcode == Opcode::Auth) {
        if (auto s = session.lock()) s->MarkAuthAttempted();
    }

    if ((req.opcode == Opcode::WhiskPublish || req.opcode == Opcode::WhiskPut) && compile_pool_) {
        auto s = session.lock();
        const bool allow_offload = !engine_.HasAdminToken() || (s && s->HasAuthAttempted());
        if (allow_offload) {
            WbinReader r(req.payload);
            std::string_view mname;
            std::span<const uint8_t> wbytes;
            if (r.ReadStringView(mname) && r.ReadBytesSpan(wbytes)) {
                const bool is_put = (req.opcode == Opcode::WhiskPut);
                ModulePutOptions put_opts{};
                bool valid_put_tail = true;
                if (is_put && r.Remaining() >= 1) {
                    uint8_t flags = 0;
                    if (!r.ReadU8(flags)) {
                        valid_put_tail = false;
                    } else {
                        put_opts.create_only = (flags & kPutCreateOnly) != 0;
                        put_opts.update_only = (flags & kPutUpdateOnly) != 0;
                        put_opts.return_wasm = (flags & kPutReturnWasm) != 0;
                        if ((flags & kPutCheckVersion) != 0) {
                            int64_t exp_ver = 0;
                            if (!r.ReadI64(exp_ver)) {
                                valid_put_tail = false;
                            } else {
                                put_opts.expected_version = exp_ver;
                            }
                        }
                    }
                }
                if (valid_put_tail) {
                    const uint32_t req_id = req.req_id;
                    const auto t0 = std::chrono::steady_clock::now();
                    std::string name_copy(mname);
                    std::vector<uint8_t> wasm_copy(wbytes.begin(), wbytes.end());
                    asio::post(*compile_pool_, [this,
                                                session_id,
                                                weak_session = std::move(session),
                                                req_id,
                                                t0,
                                                is_put,
                                                put_opts,
                                                name = std::move(name_copy),
                                                wasm = std::move(wasm_copy)]() mutable {
                        if (!running_.load(std::memory_order_acquire)) return;
                        auto prep = engine_.PreparePublishOffActor(name, wasm);
                        if (!running_.load(std::memory_order_acquire)) return;
                        ActorTask task;
                        task.kind = is_put ? ActorTask::Kind::PutModule : ActorTask::Kind::InstallModule;
                        task.session_id = session_id;
                        task.session = std::move(weak_session);
                        task.req_id = req_id;
                        task.started_at = t0;
                        task.put_options = put_opts;
                        task.prepared_module.emplace(std::move(prep));
                        EnqueueActorTask(std::move(task));
                    });
                    return;
                }
            }
        }
    }

    ActorTask task;
    task.kind = ActorTask::Kind::Request;
    task.session_id = session_id;
    task.session = std::move(session);
    task.request = std::move(req);
    EnqueueActorTask(std::move(task));
}

void Server::EnqueueActorTask(ActorTask task) {
    {
        std::lock_guard<std::mutex> lk(actor_mu_);
        actor_queue_.push_back(std::move(task));
    }
    actor_cv_.notify_one();
}

void Server::ActorLoop() {
    std::deque<ActorTask> local_batch;
    while (true) {
        {
            std::unique_lock<std::mutex> lk(actor_mu_);
            actor_cv_.wait(lk, [&]() { return !actor_queue_.empty() || actor_stop_; });
            if (actor_queue_.empty() && actor_stop_) break;
            local_batch.swap(actor_queue_);
        }

        while (!local_batch.empty()) {
            ActorTask task = std::move(local_batch.front());
            local_batch.pop_front();

            if (task.kind == ActorTask::Kind::SessionOpened) {
                HandledResult res = engine_.HandleSessionOpened(task.session_id);
                if (!res.pending_pushes.empty() || res.wait_lsn > 0) {
                    DeliverOrHold({}, std::move(res));
                }
                continue;
            }

            if (task.kind == ActorTask::Kind::SessionClosed) {
                HandledResult res = engine_.HandleSessionClosed(task.session_id);
                if (!res.pending_pushes.empty() || res.wait_lsn > 0) {
                    DeliverOrHold({}, std::move(res));
                }
                continue;
            }

            if (task.kind == ActorTask::Kind::ModuleTick) {
                HandledResult res = engine_.HandleScheduledTick(task.module_name, task.tick_dt_ms);
                if (!res.pending_pushes.empty() || res.wait_lsn > 0) {
                    DeliverOrHold({}, std::move(res));
                }
                if (running_.load(std::memory_order_acquire)) {
                    asio::post(io_context_, [this, mod = std::move(task.module_name)]() {
                        if (!running_.load(std::memory_order_acquire)) return;
                        auto it = tick_schedules_.find(mod);
                        if (it != tick_schedules_.end()) {
                            it->second.in_flight = false;
                            if (it->second.interval_ms > 0) {
                                it->second.next_fire =
                                    std::chrono::steady_clock::now() +
                                    std::chrono::milliseconds(it->second.interval_ms);
                            }
                        }
                        ArmTickTimerOnIo();
                    });
                }
                continue;
            }

            if (task.kind == ActorTask::Kind::InstallModule) {
                if (task.prepared_module.has_value()) {
                    HandledResult res = engine_.HandleInstallPreparedModule(
                        task.session_id, task.req_id, std::move(*task.prepared_module), task.started_at);
                    DeliverOrHold(std::move(task.session), std::move(res));
                }
                continue;
            }

            if (task.kind == ActorTask::Kind::PutModule) {
                if (task.prepared_module.has_value()) {
                    HandledResult res = engine_.HandlePutPreparedModule(
                        task.session_id, task.req_id, std::move(*task.prepared_module),
                        task.put_options, task.started_at);
                    DeliverOrHold(std::move(task.session), std::move(res));
                }
                continue;
            }

            if (task.kind == ActorTask::Kind::HttpHealth) {
                if (auto s = task.session.lock()) {
                    const EngineStats st = engine_.Stats();
                    const std::string body = std::format(
                        R"({{"status":"ok","version":"{}","durability":"{}","tables":{},"modules":{},"active_subscriptions":{},"current_lsn":{}}})",
                        WHISKDB_VERSION, ToString(st.durability), st.table_count,
                        st.module_count, st.active_subscriptions, st.current_lsn);
                    const std::string resp = std::format(
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: application/json\r\n"
                        "Connection: close\r\n"
                        "Content-Length: {}\r\n"
                        "\r\n"
                        "{}",
                        body.size(), body);
                    s->SendRawBytesAndClose(std::move(resp));
                }
                continue;
            }

            std::weak_ptr<ClientSession> weak_sess = task.session;
            PushSink sink = [weak_sess](SharedPayload push_body) {
                if (auto s = weak_sess.lock()) {
                    s->SendBody(std::move(push_body));
                }
            };

            HandledResult res = engine_.HandleRequest(task.session_id, task.request, sink);
            DeliverOrHold(std::move(weak_sess), std::move(res));
        }
    }
}

void Server::DeliverItem(HeldDurableItem& item) {
    // Strict delivery order:
    //   1. reply_body to reply_session
    //   2. post_reply_pushes (e.g. TableSnapshot right after Subscribe reply)
    //   3. pending_pushes (commit TableDelta fan-out to all subscribers)
    if (auto s = item.reply_session.lock()) {
        s->SendBody(std::move(item.reply_body));
    }
    for (auto& p : item.post_reply_pushes) {
        if (p.sink) p.sink(std::move(p.body));
    }
    for (auto& p : item.pending_pushes) {
        if (p.sink) p.sink(std::move(p.body));
    }
}

void Server::FlushHeldDurableLocked(lsn_t durable_lsn) {
    while (!held_items_.empty() && held_items_.front().lsn <= durable_lsn) {
        DeliverItem(held_items_.front());
        held_items_.pop_front();
    }
}

void Server::DeliverOrHold(std::weak_ptr<ClientSession> session, HandledResult res) {
    SharedPayload reply_body;
    if (!session.expired()) {
        auto buf = std::make_shared<std::vector<uint8_t>>();
        Protocol::EncodeResponseBody(*buf, res.response);
        reply_body = std::move(buf);
    }

    HeldDurableItem item{
        .lsn = res.wait_lsn,
        .reply_session = std::move(session),
        .reply_body = std::move(reply_body),
        .post_reply_pushes = std::move(res.post_reply_pushes),
        .pending_pushes = std::move(res.pending_pushes),
    };

    if (engine_.Durability() != DurabilityMode::Strict || engine_.Wal() == nullptr) {
        DeliverItem(item);
        return;
    }

    std::lock_guard<std::mutex> lk(hold_mu_);
    const lsn_t cur_durable = engine_.Wal()->DurableLsn();
    FlushHeldDurableLocked(cur_durable);

    if (!held_items_.empty()) {
        // Preserve strict FIFO ordering so pipelined client replies/pushes never overtake held items.
        if (item.lsn < held_items_.back().lsn) {
            item.lsn = held_items_.back().lsn;
        }
        held_items_.push_back(std::move(item));
        return;
    }

    if (item.lsn > cur_durable) {
        held_items_.push_back(std::move(item));
        return;
    }

    DeliverItem(item);
}

void Server::OnDurableLsnAdvanced(lsn_t new_durable_lsn) {
    std::lock_guard<std::mutex> lk(hold_mu_);
    FlushHeldDurableLocked(new_durable_lsn);
}

void Server::OnTickScheduleUpdated(std::string module_name, uint64_t interval_ms) {
    asio::post(io_context_, [this, mod = std::move(module_name), interval_ms]() mutable {
        if (!running_.load(std::memory_order_acquire)) return;
        if (interval_ms == 0) {
            tick_schedules_.erase(mod);
        } else {
            const auto now = std::chrono::steady_clock::now();
            auto& entry = tick_schedules_[std::move(mod)];
            entry.interval_ms = interval_ms;
            if (entry.last_fired.time_since_epoch().count() == 0) {
                entry.last_fired = now;
            }
            entry.next_fire = now + std::chrono::milliseconds(interval_ms);
        }
        ArmTickTimerOnIo();
    });
}

void Server::ArmTickTimerOnIo() {
    ++tick_timer_gen_;
    const uint64_t gen = tick_timer_gen_;

    bool has_next = false;
    std::chrono::steady_clock::time_point earliest{};
    for (const auto& [_, entry] : tick_schedules_) {
        if (entry.interval_ms == 0 || entry.in_flight) continue;
        if (!has_next || entry.next_fire < earliest) {
            earliest = entry.next_fire;
            has_next = true;
        }
    }

    if (!has_next) {
        tick_timer_.cancel();
        return;
    }

    tick_timer_.expires_at(earliest);
    tick_timer_.async_wait([this, gen](const asio::error_code& ec) {
        if (ec || gen != tick_timer_gen_ || !running_.load(std::memory_order_acquire)) {
            return;
        }
        OnTickTimerFiredOnIo();
    });
}

void Server::OnTickTimerFiredOnIo() {
    const auto now = std::chrono::steady_clock::now();
    for (auto& [mod, entry] : tick_schedules_) {
        if (entry.in_flight || entry.interval_ms == 0 || entry.next_fire > now) continue;
        const int64_t elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - entry.last_fired).count();
        const uint64_t dt_ms = static_cast<uint64_t>(elapsed > 0 ? elapsed : 1);
        entry.in_flight = true;
        entry.last_fired = now;

        ActorTask task;
        task.kind = ActorTask::Kind::ModuleTick;
        task.module_name = mod;
        task.tick_dt_ms = dt_ms;
        EnqueueActorTask(std::move(task));
    }
    ArmTickTimerOnIo();
}

} // namespace database
