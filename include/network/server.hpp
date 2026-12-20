#ifndef WHISKDB_NETWORK_SERVER_HPP
#define WHISKDB_NETWORK_SERVER_HPP

#include "common/types.hpp"
#include "engine.hpp"
#include "errors.hpp"
#include "network/protocol.hpp"

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace database {

class ClientSession;

/**
 * @brief Lean WhiskDB v2 Server (1 Asio I/O loop + 1 single-writer Engine Actor + off-actor WASM compile pool).
 *
 * Single-port multi-protocol transport:
 *  - Raw Binary TCP for C++/CLI/native clients (`[u32 BE len][body]`)
 *  - Binary WebSocket (`ws://`) and plain HTTP GET /health (auto-detected via "GET " prefix,
 *    RFC 6455 handshake + fragmentation carrying identical `body` bytes, or JSON health response).
 *
 * Non-blocking `Strict` durability:
 *  - Engine Actor never stalls on fdatasync; responses and subscriber pushes with `wait_lsn > durable_lsn`
 *    are held in an ordered pending queue and flushed immediately when WalManager advances `durable_lsn`.
 */
class Server {
public:
    Server(std::string host, uint16_t port, Engine& engine);
    ~Server();

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    Result<void> Start();
    void Stop();

    uint16_t Port() const noexcept { return bound_port_; }
    idx_t ActiveConnections() const noexcept { return active_connections_.load(std::memory_order_relaxed); }

private:
    struct ActorTask {
        enum class Kind : uint8_t { Request, InstallModule, PutModule, SessionOpened, SessionClosed, ModuleTick, HttpHealth };
        Kind kind{Kind::Request};
        SessionId session_id{0};
        std::weak_ptr<ClientSession> session;
        Request request;
        uint32_t req_id{0};
        std::chrono::steady_clock::time_point started_at{};
        std::optional<Result<PreparedModule>> prepared_module;
        ModulePutOptions put_options{};
        std::string module_name;
        uint64_t tick_dt_ms{0};
    };

    struct TickScheduleEntry {
        uint64_t interval_ms{0};
        std::chrono::steady_clock::time_point last_fired{};
        std::chrono::steady_clock::time_point next_fire{};
        bool in_flight{false};
    };

    struct HeldDurableItem {
        lsn_t lsn{0};
        std::weak_ptr<ClientSession> reply_session;
        SharedPayload reply_body;
        std::vector<SubscriptionHub::PendingPush> post_reply_pushes;
        std::vector<SubscriptionHub::PendingPush> pending_pushes;
    };

    void DoAccept();
    void ActorLoop();
    void DispatchClientRequest(SessionId session_id, std::weak_ptr<ClientSession> session, Request req);
    void EnqueueActorTask(ActorTask task);
    void DeliverOrHold(std::weak_ptr<ClientSession> session, HandledResult res);
    static void DeliverItem(HeldDurableItem& item);
    void OnDurableLsnAdvanced(lsn_t new_durable_lsn);
    void FlushHeldDurableLocked(lsn_t durable_lsn);
    void UnregisterSession(SessionId id);
    void OnTickScheduleUpdated(std::string module_name, uint64_t interval_ms);
    void ArmTickTimerOnIo();
    void OnTickTimerFiredOnIo();

    friend class ClientSession;

    std::string host_;
    uint16_t port_{0};
    uint16_t bound_port_{0};
    Engine& engine_;

    asio::io_context io_context_{1}; // single-threaded lock-free epoll!
    asio::steady_timer tick_timer_{io_context_};
    std::unordered_map<std::string, TickScheduleEntry> tick_schedules_;
    uint64_t tick_timer_gen_{0};
    std::unique_ptr<asio::ip::tcp::acceptor> acceptor_;
    std::unique_ptr<asio::thread_pool> compile_pool_; // off-actor Cranelift JIT thread
    std::thread io_thread_;
    std::thread actor_thread_;

    std::atomic<bool> running_{false};
    std::atomic<SessionId> next_session_id_{1};
    std::atomic<idx_t> active_connections_{0};

    // Actor MPSC queue
    std::mutex actor_mu_;
    std::condition_variable actor_cv_;
    std::deque<ActorTask> actor_queue_;
    bool actor_stop_{false};

    // Strict-mode non-blocking durability hold queue
    std::mutex hold_mu_;
    std::deque<HeldDurableItem> held_items_;

    // Active sessions (I/O thread)
    std::mutex sessions_mu_;
    std::unordered_map<SessionId, std::shared_ptr<ClientSession>> sessions_;
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_NETWORK_SERVER_HPP
