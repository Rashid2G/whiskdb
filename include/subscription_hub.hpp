#ifndef WHISKDB_SUBSCRIPTION_HUB_HPP
#define WHISKDB_SUBSCRIPTION_HUB_HPP

#include "common/types.hpp"
#include "network/protocol.hpp"
#include "store/datastore.hpp"
#include "store/types.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

namespace database {

using SessionId = uint64_t;
using SharedPayload = std::shared_ptr<const std::vector<uint8_t>>;
using PushSink = std::function<void(SharedPayload push_body)>;

/**
 * @brief Table-level real-time subscription hub (zero-copy pre-serialized fan-out).
 *
 * Lives exclusively on the single-writer Engine Actor thread:
 *  - `HasSubscribers(table_id)` is an O(1) array check (~0 ns when unsubscribed).
 *  - On commit, each modified subscribed table encodes its PushFrame body ONCE into a
 *    ref-counted `SharedPayload`, then delivers that shared buffer to all N subscribers.
 */
class SubscriptionHub {
public:
    SubscriptionHub() = default;

    /// O(1) check whether any client is subscribed to `table_id`.
    bool HasSubscribers(TableId table_id) const noexcept {
        if (table_id < table_subs_.size()) {
            return !table_subs_[table_id].empty();
        }
        if (IsSystemTableId(table_id) && !sys_table_subs_.empty()) {
            auto it = sys_table_subs_.find(table_id);
            return it != sys_table_subs_.end() && !it->second.empty();
        }
        return false;
    }

    bool HasAnySubscribers() const noexcept { return total_subscriptions_ > 0; }
    size_t TotalSubscriptions() const noexcept { return total_subscriptions_; }

    /// Registers `session_id` to receive deltas for `table_id` (idempotent).
    void Subscribe(SessionId session_id, TableId table_id, PushSink sink);

    /// Removes `session_id` from `table_id`.
    bool Unsubscribe(SessionId session_id, TableId table_id);

    /// Removes `session_id` from all subscribed tables (called on client disconnect).
    void UnsubscribeSession(SessionId session_id);

    /// Removes all subscriptions for `table_id` (called when a table is dropped).
    void RemoveTable(TableId table_id) noexcept;

    /// Encodes an atomic initial table snapshot PushFrame body and sends it to `sink`.
    static SharedPayload BuildSnapshotPushBody(lsn_t lsn, TableId table_id,
                                               uint32_t row_count,
                                               std::span<const uint8_t> packed_rows);

    /// Encodes a TableDelta PushFrame body once.
    static SharedPayload BuildDeltaPushBody(lsn_t lsn, const TableDelta& delta);

    /// Fans out all modified subscribed tables in `diff` to their subscribers (1 encode per table).
    void BroadcastDiff(const TxDiff& diff) const;

    /// Fans out a single `TableDelta` to subscribers of `delta.table_id`.
    void BroadcastTableDelta(lsn_t lsn, const TableDelta& delta) const;

    /// Collects `(sink, push_body)` pairs without sending immediately (for `strict` confirmed reads).
    struct PendingPush {
        PushSink sink;
        SharedPayload body;
    };
    void CollectDiffPushes(const TxDiff& diff, std::vector<PendingPush>& out) const;

    /// Collects `(sink, push_body)` pairs for a single `TableDelta`.
    void CollectTableDeltaPushes(lsn_t lsn, const TableDelta& delta, std::vector<PendingPush>& out) const;

private:
    struct Entry {
        SessionId session_id{0};
        PushSink sink;
    };

    const std::vector<Entry>* FindSubscribers(TableId table_id) const noexcept;

    std::vector<std::vector<Entry>> table_subs_;
    std::unordered_map<TableId, std::vector<Entry>> sys_table_subs_;
    size_t total_subscriptions_{0};
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_SUBSCRIPTION_HUB_HPP
