#include "subscription_hub.hpp"
#include "store/wbin.hpp"

#include <algorithm>

namespace database {

const std::vector<SubscriptionHub::Entry>* SubscriptionHub::FindSubscribers(TableId table_id) const noexcept {
    if (table_id < table_subs_.size()) {
        return table_subs_[table_id].empty() ? nullptr : &table_subs_[table_id];
    }
    if (IsSystemTableId(table_id) && !sys_table_subs_.empty()) {
        auto it = sys_table_subs_.find(table_id);
        if (it != sys_table_subs_.end() && !it->second.empty()) {
            return &it->second;
        }
    }
    return nullptr;
}

void SubscriptionHub::Subscribe(SessionId session_id, TableId table_id, PushSink sink) {
    std::vector<Entry>* subs = nullptr;
    if (IsSystemTableId(table_id)) {
        subs = &sys_table_subs_[table_id];
    } else {
        if (table_id >= table_subs_.size()) {
            table_subs_.resize(table_id + 1);
        }
        subs = &table_subs_[table_id];
    }
    for (auto& e : *subs) {
        if (e.session_id == session_id) {
            e.sink = std::move(sink);
            return;
        }
    }
    subs->push_back(Entry{session_id, std::move(sink)});
    ++total_subscriptions_;
}

bool SubscriptionHub::Unsubscribe(SessionId session_id, TableId table_id) {
    std::vector<Entry>* subs = nullptr;
    if (IsSystemTableId(table_id)) {
        auto it = sys_table_subs_.find(table_id);
        if (it == sys_table_subs_.end()) return false;
        subs = &it->second;
    } else {
        if (table_id >= table_subs_.size()) return false;
        subs = &table_subs_[table_id];
    }
    for (size_t i = 0; i < subs->size(); ++i) {
        if ((*subs)[i].session_id == session_id) {
            (*subs)[i] = std::move(subs->back());
            subs->pop_back();
            --total_subscriptions_;
            return true;
        }
    }
    return false;
}

void SubscriptionHub::UnsubscribeSession(SessionId session_id) {
    auto erase_from = [&](std::vector<Entry>& subs) {
        for (size_t i = 0; i < subs.size();) {
            if (subs[i].session_id == session_id) {
                subs[i] = std::move(subs.back());
                subs.pop_back();
                --total_subscriptions_;
            } else {
                ++i;
            }
        }
    };
    for (auto& subs : table_subs_) erase_from(subs);
    for (auto& [_, subs] : sys_table_subs_) erase_from(subs);
}

void SubscriptionHub::RemoveTable(TableId table_id) noexcept {
    if (IsSystemTableId(table_id)) {
        auto it = sys_table_subs_.find(table_id);
        if (it != sys_table_subs_.end()) {
            total_subscriptions_ -= it->second.size();
            sys_table_subs_.erase(it);
        }
        return;
    }
    if (table_id >= table_subs_.size()) return;
    auto& subs = table_subs_[table_id];
    if (!subs.empty()) {
        total_subscriptions_ -= subs.size();
        subs.clear();
    }
}

SharedPayload SubscriptionHub::BuildSnapshotPushBody(lsn_t lsn, TableId table_id,
                                                     uint32_t row_count,
                                                     std::span<const uint8_t> packed_rows) {
    PushFrame push;
    push.event_type = PushEventType::TableSnapshot;
    push.lsn = lsn;
    push.table_id = table_id;
    push.flags = 0;
    push.payload.reserve(4 + packed_rows.size());
    WbinWriter w(push.payload);
    w.WriteU32(row_count);
    w.WriteRaw(packed_rows);

    auto body = std::make_shared<std::vector<uint8_t>>();
    Protocol::EncodePushBody(*body, push);
    return body;
}

SharedPayload SubscriptionHub::BuildDeltaPushBody(lsn_t lsn, const TableDelta& delta) {
    PushFrame push;
    push.event_type = PushEventType::TableDelta;
    push.lsn = lsn;
    push.table_id = delta.table_id;
    push.flags = 0;
    push.payload.reserve(1 + 4 + 4 + delta.inserted_rows.size() + 4 + 4 + delta.deleted_rows.size());
    WbinWriter w(push.payload);
    w.WriteBool(delta.truncated);
    w.WriteU32(delta.inserted_count);
    w.WriteBytes(delta.inserted_rows);
    w.WriteU32(delta.deleted_count);
    w.WriteBytes(delta.deleted_rows);

    auto body = std::make_shared<std::vector<uint8_t>>();
    Protocol::EncodePushBody(*body, push);
    return body;
}

void SubscriptionHub::BroadcastDiff(const TxDiff& diff) const {
    if (total_subscriptions_ == 0 || diff.tables.empty()) return;
    for (const auto& delta : diff.tables) {
        BroadcastTableDelta(diff.lsn, delta);
    }
}

void SubscriptionHub::BroadcastTableDelta(lsn_t lsn, const TableDelta& delta) const {
    const auto* subs = FindSubscribers(delta.table_id);
    if (!subs) return;
    SharedPayload body = BuildDeltaPushBody(lsn, delta);
    for (const auto& sub : *subs) {
        if (sub.sink) sub.sink(body);
    }
}

void SubscriptionHub::CollectDiffPushes(const TxDiff& diff, std::vector<PendingPush>& out) const {
    if (total_subscriptions_ == 0 || diff.tables.empty()) return;
    for (const auto& delta : diff.tables) {
        CollectTableDeltaPushes(diff.lsn, delta, out);
    }
}

void SubscriptionHub::CollectTableDeltaPushes(lsn_t lsn,
                                              const TableDelta& delta,
                                              std::vector<PendingPush>& out) const {
    const auto* subs = FindSubscribers(delta.table_id);
    if (!subs) return;
    SharedPayload body = BuildDeltaPushBody(lsn, delta);
    for (const auto& sub : *subs) {
        if (sub.sink) out.push_back(PendingPush{sub.sink, body});
    }
}

} // namespace database
