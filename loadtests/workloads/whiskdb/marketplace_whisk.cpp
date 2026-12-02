#include "whisk_guest.hpp"

namespace {

constexpr const char* kBidMetaPad =
    "\"b1A2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0e1F2"
    "g3H4i5J6k7L8m9N0o1P2q3R4s5T6u7V8w9X0y1Z2a3B4c5D6e7F8g9H0i1J2k3L4\"";

} // namespace

WHISK_INIT() {
    if (whisk::Exec(
            "CREATE TABLE IF NOT EXISTS users ("
            "id INTEGER PRIMARY KEY, "
            "handle TEXT NOT NULL, "
            "balance_cents INTEGER NOT NULL, "
            "rating_bps INTEGER NOT NULL, "
            "profile_json TEXT NOT NULL"
            ");") < 0) {
        return whisk::Error("failed to create users");
    }

    if (whisk::Exec(
            "CREATE TABLE IF NOT EXISTS listings ("
            "id INTEGER PRIMARY KEY, "
            "seller_id INTEGER NOT NULL, "
            "category_id INTEGER NOT NULL, "
            "status INTEGER NOT NULL, "
            "current_bid_cents INTEGER NOT NULL, "
            "bid_count INTEGER NOT NULL, "
            "ends_at INTEGER NOT NULL, "
            "specs_json TEXT NOT NULL"
            ");") < 0) {
        return whisk::Error("failed to create listings");
    }
    if (whisk::Exec("CREATE INDEX IF NOT EXISTS idx_listings_cat_status ON listings(category_id, status);") < 0) {
        return whisk::Error("failed to create idx_listings_cat_status");
    }

    if (whisk::Exec(
            "CREATE TABLE IF NOT EXISTS bid_history ("
            "id INTEGER PRIMARY KEY AUTOINCREMENT, "
            "listing_id INTEGER NOT NULL, "
            "user_id INTEGER NOT NULL, "
            "amount_cents INTEGER NOT NULL, "
            "created_at INTEGER NOT NULL, "
            "meta_json TEXT NOT NULL"
            ");") < 0) {
        return whisk::Error("failed to create bid_history");
    }
    if (whisk::Exec("CREATE INDEX IF NOT EXISTS idx_bids_listing_id ON bid_history(listing_id, id);") < 0) {
        return whisk::Error("failed to create idx_bids_listing_id");
    }
    if (whisk::Exec("CREATE INDEX IF NOT EXISTS idx_bids_user_id ON bid_history(user_id);") < 0) {
        return whisk::Error("failed to create idx_bids_user_id");
    }

    if (whisk::Exec(
            "CREATE TABLE IF NOT EXISTS rooms ("
            "id INTEGER PRIMARY KEY, "
            "title TEXT NOT NULL, "
            "msg_count INTEGER NOT NULL, "
            "last_msg_at INTEGER NOT NULL, "
            "config_json TEXT NOT NULL"
            ");") < 0) {
        return whisk::Error("failed to create rooms");
    }

    if (whisk::Exec(
            "CREATE TABLE IF NOT EXISTS messages ("
            "id INTEGER PRIMARY KEY AUTOINCREMENT, "
            "room_id INTEGER NOT NULL, "
            "user_id INTEGER NOT NULL, "
            "created_at INTEGER NOT NULL, "
            "body_json TEXT NOT NULL"
            ");") < 0) {
        return whisk::Error("failed to create messages");
    }
    if (whisk::Exec("CREATE INDEX IF NOT EXISTS idx_messages_room_id ON messages(room_id, id);") < 0) {
        return whisk::Error("failed to create idx_messages_room_id");
    }

    return whisk::Ok("{\"status\":\"ok\"}");
}

WHISK_FUNC(get_listing_feed) {
    whisk::StrView args = WHISK_ARGS();
    int64_t listing_id = 0;
    if (!whisk::JsonGetInt(args, "listing_id", listing_id)) {
        return whisk::Error("missing listing_id");
    }

    whisk::Buf<64> p;
    p.append_char('[');
    p.append_int(listing_id);
    p.append_char(']');

    whisk::StrView l_res = whisk::Query(
        "SELECT id, seller_id, current_bid_cents, bid_count, status FROM listings WHERE id = ?1;",
        p.view());
    int64_t id = 0, seller_id = 0, cur_bid = 0, bid_count = 0, status = 0;
    if (l_res.empty() || !whisk::QueryRowInt(l_res, 0, id) ||
        !whisk::QueryRowInt(l_res, 1, seller_id) ||
        !whisk::QueryRowInt(l_res, 2, cur_bid) ||
        !whisk::QueryRowInt(l_res, 3, bid_count) ||
        !whisk::QueryRowInt(l_res, 4, status)) {
        return whisk::Error("listing not found");
    }

    whisk::StrView b_res = whisk::Query(
        "SELECT id, user_id, amount_cents, created_at FROM bid_history WHERE listing_id = ?1 ORDER BY id DESC LIMIT 10;",
        p.view());
    whisk::QueryCursor b_cur(b_res);

    whisk::Buf<2048> resp;
    resp.append("{\"listing_id\":");
    resp.append_int(id);
    resp.append(",\"seller_id\":");
    resp.append_int(seller_id);
    resp.append(",\"current_bid_cents\":");
    resp.append_int(cur_bid);
    resp.append(",\"bid_count\":");
    resp.append_int(bid_count);
    resp.append(",\"status\":");
    resp.append_int(status);
    resp.append(",\"recent_bids\":[");
    for (size_t i = 0; i < b_cur.RowCount(); ++i) {
        int64_t bid = 0, uid = 0, amt = 0, ts = 0;
        b_cur.GetInt(i, 0, bid);
        b_cur.GetInt(i, 1, uid);
        b_cur.GetInt(i, 2, amt);
        b_cur.GetInt(i, 3, ts);
        if (i > 0) resp.append_char(',');
        resp.append("{\"id\":");
        resp.append_int(bid);
        resp.append(",\"user_id\":");
        resp.append_int(uid);
        resp.append(",\"amount_cents\":");
        resp.append_int(amt);
        resp.append(",\"created_at\":");
        resp.append_int(ts);
        resp.append_char('}');
    }
    resp.append("]}");
    return whisk::Ok(resp.view());
}

WHISK_FUNC(get_user_activity) {
    whisk::StrView args = WHISK_ARGS();
    int64_t user_id = 0;
    if (!whisk::JsonGetInt(args, "user_id", user_id)) {
        return whisk::Error("missing user_id");
    }

    whisk::Buf<64> p;
    p.append_char('[');
    p.append_int(user_id);
    p.append_char(']');

    whisk::StrView u_res = whisk::Query(
        "SELECT id, handle, balance_cents, rating_bps FROM users WHERE id = ?1;", p.view());
    whisk::QueryCursor u_cur(u_res);
    if (!u_cur.Valid() || u_cur.Empty()) {
        return whisk::Error("user not found");
    }

    int64_t uid = 0, bal = 0, rating = 0;
    char h_buf[64];
    whisk::StrView handle;
    u_cur.GetInt(0, 0, uid);
    u_cur.GetStrUnescaped(0, 1, h_buf, sizeof(h_buf), handle);
    u_cur.GetInt(0, 2, bal);
    u_cur.GetInt(0, 3, rating);

    whisk::StrView b_res = whisk::Query(
        "SELECT id, listing_id, amount_cents, created_at FROM bid_history WHERE user_id = ?1 ORDER BY id DESC LIMIT 10;",
        p.view());
    whisk::QueryCursor b_cur(b_res);

    whisk::Buf<2048> resp;
    resp.append("{\"user_id\":");
    resp.append_int(uid);
    resp.append(",\"handle\":");
    resp.append_json_str(handle);
    resp.append(",\"balance_cents\":");
    resp.append_int(bal);
    resp.append(",\"rating_bps\":");
    resp.append_int(rating);
    resp.append(",\"bid_count\":");
    resp.append_int(static_cast<int64_t>(b_cur.RowCount()));
    resp.append_char('}');
    return whisk::Ok(resp.view());
}

WHISK_FUNC(browse_category) {
    whisk::StrView args = WHISK_ARGS();
    int64_t category_id = 1;
    if (!whisk::JsonGetInt(args, "category_id", category_id)) {
        return whisk::Error("missing category_id");
    }

    whisk::Buf<64> p;
    p.append_char('[');
    p.append_int(category_id);
    p.append_char(']');

    whisk::StrView res = whisk::Query(
        "SELECT id, seller_id, current_bid_cents, bid_count, ends_at "
        "FROM listings WHERE category_id = ?1 AND status = 1 LIMIT 15;",
        p.view());
    whisk::QueryCursor cur(res);
    if (!cur.Valid()) {
        return whisk::Error("browse_category query failed");
    }

    whisk::Buf<2048> resp;
    resp.append("{\"category_id\":");
    resp.append_int(category_id);
    resp.append(",\"count\":");
    resp.append_int(static_cast<int64_t>(cur.RowCount()));
    resp.append(",\"listings\":[");
    for (size_t i = 0; i < cur.RowCount(); ++i) {
        int64_t id = 0, sid = 0, bid = 0, cnt = 0, ends = 0;
        cur.GetInt(i, 0, id);
        cur.GetInt(i, 1, sid);
        cur.GetInt(i, 2, bid);
        cur.GetInt(i, 3, cnt);
        cur.GetInt(i, 4, ends);
        if (i > 0) resp.append_char(',');
        resp.append("{\"id\":");
        resp.append_int(id);
        resp.append(",\"seller_id\":");
        resp.append_int(sid);
        resp.append(",\"current_bid_cents\":");
        resp.append_int(bid);
        resp.append(",\"bid_count\":");
        resp.append_int(cnt);
        resp.append(",\"ends_at\":");
        resp.append_int(ends);
        resp.append_char('}');
    }
    resp.append("]}");
    return whisk::Ok(resp.view());
}

WHISK_FUNC(place_bid) {
    whisk::StrView args = WHISK_ARGS();
    int64_t listing_id = 0;
    int64_t user_id = 0;
    int64_t bid_increment = 100;
    if (!whisk::JsonGetInt(args, "listing_id", listing_id) ||
        !whisk::JsonGetInt(args, "user_id", user_id)) {
        return whisk::Error("missing place_bid args");
    }
    whisk::JsonGetInt(args, "bid_increment", bid_increment);
    if (bid_increment <= 0) bid_increment = 100;

    whisk::Buf<64> lp;
    lp.append_char('[');
    lp.append_int(listing_id);
    lp.append_char(']');
    whisk::StrView l_res = whisk::Query(
        "SELECT status, current_bid_cents FROM listings WHERE id = ?1;", lp.view());
    int64_t status = 0, cur_bid = 0;
    if (l_res.empty() || !whisk::QueryRowInt(l_res, 0, status) ||
        !whisk::QueryRowInt(l_res, 1, cur_bid)) {
        return whisk::Error("listing not found");
    }
    if (status != 1) {
        return whisk::Error("listing inactive");
    }
    int64_t new_bid = cur_bid + bid_increment;

    whisk::Buf<64> up;
    up.append_char('[');
    up.append_int(user_id);
    up.append_char(']');
    whisk::StrView u_res = whisk::Query(
        "SELECT balance_cents FROM users WHERE id = ?1;", up.view());
    int64_t bal = 0;
    if (u_res.empty() || !whisk::QueryFirstInt(u_res, bal)) {
        return whisk::Error("user not found");
    }
    if (bal < new_bid) {
        return whisk::Error("insufficient balance");
    }

    whisk::Buf<64> ul;
    ul.append_char('[');
    ul.append_int(bid_increment);
    ul.append_char(',');
    ul.append_int(listing_id);
    ul.append_char(']');
    if (whisk::Exec(
            "UPDATE listings SET current_bid_cents = current_bid_cents + ?1, bid_count = bid_count + 1 WHERE id = ?2;",
            ul.view()) != 1) {
        return whisk::Error("listing update failed");
    }

    int64_t now_ms = whisk::NowMs();
    whisk::Buf<512> ins;
    ins.append_char('[');
    ins.append_int(listing_id);
    ins.append_char(',');
    ins.append_int(user_id);
    ins.append_char(',');
    ins.append_int(new_bid);
    ins.append_char(',');
    ins.append_int(now_ms);
    ins.append_char(',');
    ins.append(kBidMetaPad);
    ins.append_char(']');
    if (whisk::Exec(
            "INSERT INTO bid_history (listing_id, user_id, amount_cents, created_at, meta_json) "
            "VALUES (?1, ?2, ?3, ?4, ?5);",
            ins.view()) != 1) {
        return whisk::Error("bid insert failed");
    }

    whisk::Buf<160> resp;
    resp.append("{\"status\":\"bid_placed\",\"listing_id\":");
    resp.append_int(listing_id);
    resp.append(",\"user_id\":");
    resp.append_int(user_id);
    resp.append(",\"amount_cents\":");
    resp.append_int(new_bid);
    resp.append_char('}');
    return whisk::Ok(resp.view());
}

WHISK_FUNC(post_message) {
    whisk::StrView args = WHISK_ARGS();
    int64_t room_id = 0;
    int64_t user_id = 0;
    char body_buf[1024];
    whisk::StrView body_json;
    if (!whisk::JsonGetInt(args, "room_id", room_id) ||
        !whisk::JsonGetInt(args, "user_id", user_id) ||
        !whisk::JsonGetStrUnescaped(args, "body_json", body_buf, sizeof(body_buf), body_json)) {
        return whisk::Error("missing post_message args");
    }

    int64_t now_ms = whisk::NowMs();

    whisk::Buf<64> ur;
    ur.append_char('[');
    ur.append_int(now_ms);
    ur.append_char(',');
    ur.append_int(room_id);
    ur.append_char(']');
    if (whisk::Exec(
            "UPDATE rooms SET msg_count = msg_count + 1, last_msg_at = ?1 WHERE id = ?2;",
            ur.view()) != 1) {
        return whisk::Error("room not found");
    }

    whisk::Buf<2048> ins;
    ins.append_char('[');
    ins.append_int(room_id);
    ins.append_char(',');
    ins.append_int(user_id);
    ins.append_char(',');
    ins.append_int(now_ms);
    ins.append_char(',');
    ins.append_json_str(body_json);
    ins.append_char(']');
    if (whisk::Exec(
            "INSERT INTO messages (room_id, user_id, created_at, body_json) VALUES (?1, ?2, ?3, ?4);",
            ins.view()) != 1) {
        return whisk::Error("message insert failed");
    }

    whisk::Buf<128> resp;
    resp.append("{\"status\":\"posted\",\"room_id\":");
    resp.append_int(room_id);
    resp.append(",\"created_at\":");
    resp.append_int(now_ms);
    resp.append_char('}');
    return whisk::Ok(resp.view());
}
