use spacetimedb::{reducer, table, ReducerContext, Table};

#[table(accessor = auction_item, public)]
pub struct AuctionItem {
    #[primary_key]
    pub id: u64,
    pub current_bid: u64,
    pub highest_bidder: u64,
    pub bid_count: u64,
    pub updated_at_us: u64,
}

#[reducer(init)]
pub fn init(_ctx: &ReducerContext) {}

#[reducer]
pub fn init_auction(
    ctx: &ReducerContext,
    num_items: u32,
    start_price: u64,
) -> Result<(), String> {
    if num_items == 0 {
        return Err("num_items must be > 0".to_string());
    }
    let ids: Vec<u64> = ctx.db.auction_item().iter().map(|item| item.id).collect();
    for id in ids {
        ctx.db.auction_item().id().delete(id);
    }
    for i in 1..=(num_items as u64) {
        ctx.db.auction_item().insert(AuctionItem {
            id: i,
            current_bid: start_price,
            highest_bidder: 0,
            bid_count: 0,
            updated_at_us: 0,
        });
    }
    Ok(())
}

#[reducer]
pub fn place_bid(
    ctx: &ReducerContext,
    item_id: u64,
    bidder_id: u64,
    amount: u64,
    client_ts_us: u64,
) -> Result<(), String> {
    let mut item = ctx
        .db
        .auction_item()
        .id()
        .find(item_id)
        .ok_or_else(|| format!("item {} not found", item_id))?;

    if amount <= item.current_bid {
        return Err("bid too low".to_string());
    }

    item.current_bid = amount;
    item.highest_bidder = bidder_id;
    item.bid_count += 1;
    item.updated_at_us = client_ts_us;
    ctx.db.auction_item().id().update(item);
    Ok(())
}

#[reducer]
pub fn place_bid_auto(
    ctx: &ReducerContext,
    item_id: u64,
    bidder_id: u64,
    increment: u64,
    client_ts_us: u64,
) -> Result<(), String> {
    let mut item = ctx
        .db
        .auction_item()
        .id()
        .find(item_id)
        .ok_or_else(|| format!("item {} not found", item_id))?;

    item.current_bid += increment;
    item.highest_bidder = bidder_id;
    item.bid_count += 1;
    item.updated_at_us = client_ts_us;
    ctx.db.auction_item().id().update(item);
    Ok(())
}
