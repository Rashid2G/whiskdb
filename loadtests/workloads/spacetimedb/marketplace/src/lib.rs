use spacetimedb::{procedure, reducer, table, ProcedureContext, ReducerContext, Table};
use std::fmt::Write as _;

const POOL_LEN: usize = 262_144;
const BASE62: &[u8; 62] = b"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
const BID_META_PAD: &str = "{\"t\":\"bid\",\"h\":\"b1A2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0e1F2g3H4i5J6k7L8m9N0o1P2q3R4s5T6u7V8w9X0y1Z2a3B4c5D6e7F8g9H0i1J2k3L4\"}";

fn build_pool() -> Vec<u8> {
    let mut pool = Vec::with_capacity(POOL_LEN);
    let mut x: u64 = 0x9E37_79B9_7F4A_7C15;
    for _ in 0..POOL_LEN {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        pool.push(BASE62[(x % 62) as usize]);
    }
    pool
}

fn make_payload(pool: &[u8], table_id: i64, row_id: i64, target_len: usize) -> String {
    let prefix = format!("{{\"t\":{},\"id\":{},\"d\":\"", table_id, row_id);
    let suffix = "\"}";
    let fixed_len = prefix.len() + suffix.len();
    let rem = target_len.saturating_sub(fixed_len).min(POOL_LEN - 1);
    let off = ((row_id as usize)
        .wrapping_mul(7919)
        .wrapping_add((table_id as usize).wrapping_mul(1_000_003)))
        % (POOL_LEN - rem);
    let mut out = String::with_capacity(fixed_len + rem);
    out.push_str(&prefix);
    out.push_str(std::str::from_utf8(&pool[off..off + rem]).unwrap_or(""));
    out.push_str(suffix);
    out
}

fn push_json_str(out: &mut String, s: &str) {
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out.push('"');
}

#[table(accessor = users, public, cache_policy = required_on_disk)]
pub struct User {
    #[primary_key]
    pub id: i64,
    pub handle: String,
    pub balance_cents: i64,
    pub rating_bps: i64,
    pub profile_json: String,
}

#[table(
    accessor = listings,
    public,
    index(accessor = category_id_status, btree(columns = [category_id, status]))
)]
pub struct Listing {
    #[primary_key]
    pub id: i64,
    pub seller_id: i64,
    pub category_id: i64,
    pub status: i64,
    pub current_bid_cents: i64,
    pub bid_count: i64,
    pub ends_at: i64,
    pub specs_json: String,
}

#[table(accessor = bid_history, public, cache_policy = required_on_disk)]
pub struct BidHistory {
    #[primary_key]
    #[auto_inc]
    pub id: i64,
    #[index(btree)]
    pub listing_id: i64,
    #[index(btree)]
    pub user_id: i64,
    pub amount_cents: i64,
    pub created_at: i64,
    pub meta_json: String,
}

#[table(accessor = rooms, public)]
pub struct Room {
    #[primary_key]
    pub id: i64,
    pub title: String,
    pub msg_count: i64,
    pub last_msg_at: i64,
    pub config_json: String,
}

#[table(accessor = messages, public, cache_policy = required_on_disk)]
pub struct Message {
    #[primary_key]
    #[auto_inc]
    pub id: i64,
    #[index(btree)]
    pub room_id: i64,
    pub user_id: i64,
    pub created_at: i64,
    pub body_json: String,
}

#[reducer(init)]
pub fn init(_ctx: &ReducerContext) {}

#[reducer]
pub fn seed_chunk(ctx: &ReducerContext, table_id: i64, start_id: i64, count: i64) -> Result<(), String> {
    if count <= 0 {
        return Ok(());
    }
    let pool = build_pool();
    let end_id = start_id + count - 1;
    match table_id {
        1 => {
            for id in start_id..=end_id {
                ctx.db.users().insert(User {
                    id,
                    handle: format!("trader_{}", id),
                    balance_cents: 10_000_000_000,
                    rating_bps: 4800 + (id % 200),
                    profile_json: make_payload(&pool, 1, id, 560),
                });
            }
        }
        2 => {
            for id in start_id..=end_id {
                ctx.db.listings().insert(Listing {
                    id,
                    seller_id: ((id - 1) % 1_000_000) + 1,
                    category_id: ((id - 1) % 200) + 1,
                    status: 1,
                    current_bid_cents: 1000 + (id % 100) * 100,
                    bid_count: 14,
                    ends_at: 1_800_000_000_000 + id * 1000,
                    specs_json: make_payload(&pool, 2, id, 980),
                });
            }
        }
        3 => {
            for id in start_id..=end_id {
                ctx.db.bid_history().insert(BidHistory {
                    id: 0,
                    listing_id: ((id - 1) % 250_000) + 1,
                    user_id: ((id - 1) % 1_000_000) + 1,
                    amount_cents: 1000 + (id % 500) * 10,
                    created_at: 1_700_000_000_000 + id * 1000,
                    meta_json: make_payload(&pool, 3, id, 310),
                });
            }
        }
        4 => {
            for id in start_id..=end_id {
                ctx.db.rooms().insert(Room {
                    id,
                    title: format!("Room {}", id),
                    msg_count: 180,
                    last_msg_at: 1_700_000_000_000 + id * 1000,
                    config_json: make_payload(&pool, 4, id, 440),
                });
            }
        }
        5 => {
            for id in start_id..=end_id {
                ctx.db.messages().insert(Message {
                    id: 0,
                    room_id: ((id - 1) % 10_000) + 1,
                    user_id: ((id - 1) % 1_000_000) + 1,
                    created_at: 1_700_000_000_000 + id * 1000,
                    body_json: make_payload(&pool, 5, id, 530),
                });
            }
        }
        _ => return Err(format!("unknown marketplace table_id: {}", table_id)),
    }
    Ok(())
}

#[procedure]
pub fn get_listing_feed(ctx: &mut ProcedureContext, listing_id: i64) -> String {
    ctx.with_tx(|tx| {
        let Some(lst) = tx.db.listings().id().find(listing_id) else {
            return "{\"error\":\"listing not found\"}".to_string();
        };
        let mut bids: Vec<BidHistory> = tx
            .db
            .bid_history()
            .listing_id()
            .filter(listing_id)
            .collect();
        bids.sort_unstable_by(|a, b| b.id.cmp(&a.id));
        bids.truncate(10);

        let mut out = String::with_capacity(2048);
        let _ = write!(
            out,
            "{{\"listing_id\":{},\"seller_id\":{},\"current_bid_cents\":{},\"bid_count\":{},\"status\":{},\"recent_bids\":[",
            lst.id, lst.seller_id, lst.current_bid_cents, lst.bid_count, lst.status
        );
        for (i, b) in bids.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let _ = write!(
                out,
                "{{\"id\":{},\"user_id\":{},\"amount_cents\":{},\"created_at\":{}}}",
                b.id, b.user_id, b.amount_cents, b.created_at
            );
        }
        out.push_str("]}");
        out
    })
}

#[procedure]
pub fn get_user_activity(ctx: &mut ProcedureContext, user_id: i64) -> String {
    ctx.with_tx(|tx| {
        let Some(u) = tx.db.users().id().find(user_id) else {
            return "{\"error\":\"user not found\"}".to_string();
        };
        let mut bids: Vec<i64> = tx
            .db
            .bid_history()
            .user_id()
            .filter(user_id)
            .map(|b| b.id)
            .collect();
        bids.sort_unstable_by(|a, b| b.cmp(a));
        let bid_count = bids.len().min(10);

        let mut out = String::with_capacity(512);
        let _ = write!(out, "{{\"user_id\":{},\"handle\":", u.id);
        push_json_str(&mut out, &u.handle);
        let _ = write!(
            out,
            ",\"balance_cents\":{},\"rating_bps\":{},\"bid_count\":{}}}",
            u.balance_cents, u.rating_bps, bid_count
        );
        out
    })
}

#[procedure]
pub fn browse_category(ctx: &mut ProcedureContext, category_id: i64) -> String {
    ctx.with_tx(|tx| {
        let rows: Vec<Listing> = tx
            .db
            .listings()
            .category_id_status()
            .filter((category_id, 1i64))
            .take(15)
            .collect();

        let mut out = String::with_capacity(2048);
        let _ = write!(out, "{{\"category_id\":{},\"count\":{},\"listings\":[", category_id, rows.len());
        for (i, l) in rows.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let _ = write!(
                out,
                "{{\"id\":{},\"seller_id\":{},\"current_bid_cents\":{},\"bid_count\":{},\"ends_at\":{}}}",
                l.id, l.seller_id, l.current_bid_cents, l.bid_count, l.ends_at
            );
        }
        out.push_str("]}");
        out
    })
}

#[reducer]
pub fn place_bid(
    ctx: &ReducerContext,
    listing_id: i64,
    user_id: i64,
    bid_increment: i64,
) -> Result<(), String> {
    let inc = if bid_increment <= 0 { 100 } else { bid_increment };
    let mut lst = ctx
        .db
        .listings()
        .id()
        .find(listing_id)
        .ok_or_else(|| "listing not found".to_string())?;
    if lst.status != 1 {
        return Err("listing inactive".to_string());
    }
    let new_bid = lst.current_bid_cents + inc;

    let user = ctx
        .db
        .users()
        .id()
        .find(user_id)
        .ok_or_else(|| "user not found".to_string())?;
    if user.balance_cents < new_bid {
        return Err("insufficient balance".to_string());
    }

    lst.current_bid_cents = new_bid;
    lst.bid_count += 1;
    ctx.db.listings().id().update(lst);

    let now_ms = ctx.timestamp.to_micros_since_unix_epoch() / 1000;
    ctx.db.bid_history().insert(BidHistory {
        id: 0,
        listing_id,
        user_id,
        amount_cents: new_bid,
        created_at: now_ms,
        meta_json: BID_META_PAD.to_string(),
    });
    Ok(())
}

#[reducer]
pub fn post_message(
    ctx: &ReducerContext,
    room_id: i64,
    user_id: i64,
    body_json: String,
) -> Result<(), String> {
    let mut room = ctx
        .db
        .rooms()
        .id()
        .find(room_id)
        .ok_or_else(|| "room not found".to_string())?;
    let now_ms = ctx.timestamp.to_micros_since_unix_epoch() / 1000;
    room.msg_count += 1;
    room.last_msg_at = now_ms;
    ctx.db.rooms().id().update(room);

    ctx.db.messages().insert(Message {
        id: 0,
        room_id,
        user_id,
        created_at: now_ms,
        body_json,
    });
    Ok(())
}
