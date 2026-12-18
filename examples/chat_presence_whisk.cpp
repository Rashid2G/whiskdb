#include "whisk_guest.hpp"

struct Session {
    uint64_t session_id;
    whisk::Str nickname;
    int64_t joined_ms;
};

struct ChatMessage {
    uint64_t id;
    uint64_t sender_id;
    whisk::Str sender;
    whisk::Str body;
    int64_t sent_ms;
};

WHISK_TABLE(g_sessions, "sessions", Session,
            WHISK_PK(Session, session_id),
            WHISK_COL(Session, nickname),
            WHISK_COL(Session, joined_ms));

WHISK_TABLE(g_messages, "messages", ChatMessage,
            WHISK_PK_AUTO(ChatMessage, id),
            WHISK_COL(ChatMessage, sender_id),
            WHISK_COL(ChatMessage, sender),
            WHISK_COL(ChatMessage, body),
            WHISK_COL(ChatMessage, sent_ms));

WHISK_INIT() {
    if (g_sessions.ensure_exists() < 0) {
        return whisk::err("failed to create sessions table");
    }
    if (g_messages.ensure_exists(
            WHISK_INDEX("idx_messages_sender", "sender_id", whisk::IndexKind::BTree)) < 0) {
        return whisk::err("failed to create messages table");
    }
    whisk::LogInfo("chat presence module initialized");
    return whisk::ok();
}

WHISK_ON_CONNECT() {
    const uint64_t sid = whisk::CallerId();
    Session s{sid, whisk::Str("anon"), whisk::NowMs()};
    if (g_sessions.upsert(s) < 0) {
        return whisk::err("failed to record session connect");
    }
    whisk::FmtBuf<128> log;
    log.str("session connected: id=").u64(sid);
    whisk::LogInfo(log.view());
    return whisk::ok();
}

WHISK_ON_DISCONNECT() {
    const uint64_t sid = whisk::CallerId();
    (void)g_sessions.erase(sid);
    whisk::FmtBuf<128> log;
    log.str("session disconnected: id=").u64(sid);
    whisk::LogInfo(log.view());
    return whisk::ok();
}

WHISK_FUNC(set_nick) {
    whisk::Reader args(_args_ptr, _args_len);
    whisk::Str nick;
    if (!args.Read(nick) || nick.empty()) {
        return whisk::err("expected non-empty string 'nick'");
    }
    const uint64_t sid = whisk::CallerId();
    Session s{sid, nick, whisk::NowMs()};
    if (g_sessions.upsert(s) < 0) {
        return whisk::err("failed to update nickname");
    }
    return whisk::ok(sid);
}

WHISK_FUNC(send_message) {
    whisk::Reader args(_args_ptr, _args_len);
    whisk::Str body;
    if (!args.Read(body) || body.empty()) {
        return whisk::err("expected non-empty string 'body'");
    }
    const uint64_t sid = whisk::CallerId();
    whisk::Str sender("anon");
    if (auto sess = g_sessions.find(sid)) {
        sender = sess->nickname;
    }
    ChatMessage msg{0, sid, sender, body, whisk::NowMs()};
    if (g_messages.insert(msg) < 0) {
        return whisk::err("failed to insert chat message");
    }
    whisk::FmtBuf<160> log;
    log.str("msg #").u64(msg.id).str(" from ").str(sender);
    whisk::LogInfo(log.view());
    return whisk::ok(msg.id);
}

WHISK_FUNC(online_count) {
    return whisk::ok(static_cast<uint64_t>(g_sessions.count()));
}

WHISK_EXPORT_META(
    whisk::fn_meta<uint64_t>("set_nick", whisk::args(
        whisk::arg<whisk::Str>("nick"))),
    whisk::fn_meta<uint64_t>("send_message", whisk::args(
        whisk::arg<whisk::Str>("body"))),
    whisk::fn_meta<uint64_t>("online_count")
)

WHISK_TEST(presence_and_messages) {
    WHISK_ASSERT_EQ(whisk::test::call(__on_connect__), 0);
    WHISK_ASSERT_EQ(whisk::test::call(online_count), 0);
    WHISK_ASSERT_EQ(whisk::test::result<uint64_t>(), uint64_t{1});

    WHISK_ASSERT_EQ(whisk::test::call(set_nick, "alice"), 0);
    WHISK_ASSERT_EQ(whisk::test::call(send_message, "hello whiskdb"), 0);
    const uint64_t msg_id = whisk::test::result<uint64_t>();
    WHISK_ASSERT(msg_id >= uint64_t{1});

    auto stored = g_messages.find(msg_id);
    WHISK_ASSERT(stored.has_value());
    WHISK_ASSERT(stored->sender == "alice");
    WHISK_ASSERT(stored->body == "hello whiskdb");

    WHISK_ASSERT_EQ(whisk::test::call(__on_disconnect__), 0);
    WHISK_ASSERT_EQ(whisk::test::call(online_count), 0);
    WHISK_ASSERT_EQ(whisk::test::result<uint64_t>(), uint64_t{0});
    return whisk::ok();
}
