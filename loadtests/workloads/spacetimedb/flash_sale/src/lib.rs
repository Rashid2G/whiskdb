use spacetimedb::{procedure, reducer, table, ProcedureContext, ReducerContext, Table};
use std::fmt::Write as _;

const POOL_LEN: usize = 262_144;
const BASE62: &[u8; 62] = b"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
const AUDIT_PAD: &str = "{\"t\":\"ord\",\"h\":\"a1B2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0e1F2g3H4i5J6k7L8m9N0o1P2q3R4s5T6u7V8w9X0y1Z2a3B4c5D6e7F8g9H0i1J2k3L4m5N6o7P8q9R0s1T2u3V4w5X6y7Z8a9B0c1D2e3F4g5H6i7J8k9L0m1N2o3P4q5R6s7T8u9V0w1X2y3Z4a5B6c7D8e9F0g1H2i3J4k5L6m7N8o9P0q1R2s3T4u5V6w7X8y9Z0a1B2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0\"}";
const REFUND_PAD: &str = "{\"t\":\"ref\",\"h\":\"a1B2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0e1F2g3H4i5J6k7L8m9N0o1P2q3R4s5T6u7V8w9X0y1Z2a3B4c5D6e7F8g9H0i1J2k3L4m5N6o7P8q9R0s1T2u3V4w5X6y7Z8a9B0c1D2e3F4g5H6i7J8k9L0m1N2o3P4q5R6s7T8u9V0w1X2y3Z4a5B6c7D8e9F0g1H2i3J4k5L6m7N8o9P0q1R2s3T4u5V6w7X8y9Z0a1B2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0\"}";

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

#[table(accessor = accounts, public, cache_policy = required_on_disk)]
pub struct Account {
    #[primary_key]
    pub id: i64,
    pub username: String,
    pub email: String,
    pub kyc_tier: i64,
    pub daily_limit_cents: i64,
    pub daily_spent_cents: i64,
    pub balance_cents: i64,
    pub profile_json: String,
}

#[table(accessor = skus, public)]
pub struct Sku {
    #[primary_key]
    pub id: i64,
    #[index(btree)]
    pub category_id: i64,
    pub merchant_id: i64,
    pub name: String,
    pub base_price_cents: i64,
    pub stock: i64,
    pub surge_bps: i64,
    pub specs_json: String,
}

#[table(accessor = promo_buckets, public)]
pub struct PromoBucket {
    #[primary_key]
    pub id: i64,
    pub code: String,
    pub discount_bps: i64,
    pub cap: i64,
    pub claimed: i64,
    pub rules_json: String,
}

#[table(accessor = merchant_wallets, public)]
pub struct MerchantWallet {
    #[primary_key]
    pub id: i64,
    pub name: String,
    pub fee_bps: i64,
    pub balance_cents: i64,
    pub pending_cents: i64,
    pub meta_json: String,
}

#[table(accessor = ledger_entries, public, cache_policy = required_on_disk)]
pub struct LedgerEntry {
    #[primary_key]
    #[auto_inc]
    pub id: i64,
    #[index(btree)]
    pub account_id: i64,
    #[index(btree)]
    pub sku_id: i64,
    pub merchant_id: i64,
    pub promo_id: i64,
    pub qty: i64,
    pub final_cents: i64,
    pub entry_type: String,
    pub created_at: i64,
    pub audit_json: String,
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
                ctx.db.accounts().insert(Account {
                    id,
                    username: format!("user_{}", id),
                    email: format!("u{}@bench.local", id),
                    kyc_tier: 2,
                    daily_limit_cents: 10_000_000_000,
                    daily_spent_cents: 0,
                    balance_cents: 10_000_000_000,
                    profile_json: make_payload(&pool, 1, id, 860),
                });
            }
        }
        2 => {
            for id in start_id..=end_id {
                ctx.db.skus().insert(Sku {
                    id,
                    category_id: ((id - 1) % 50) + 1,
                    merchant_id: ((id - 1) % 2000) + 1,
                    name: format!("SKU Item {}", id),
                    base_price_cents: 1000 + (id % 500) * 10,
                    stock: 10_000_000,
                    surge_bps: (id % 5) * 100,
                    specs_json: make_payload(&pool, 2, id, 1120),
                });
            }
        }
        3 => {
            for id in start_id..=end_id {
                ctx.db.promo_buckets().insert(PromoBucket {
                    id,
                    code: format!("PROMO{}", id),
                    discount_bps: 100 + (id % 20) * 25,
                    cap: 10_000_000,
                    claimed: 0,
                    rules_json: make_payload(&pool, 3, id, 440),
                });
            }
        }
        4 => {
            for id in start_id..=end_id {
                ctx.db.merchant_wallets().insert(MerchantWallet {
                    id,
                    name: format!("Merchant {}", id),
                    fee_bps: 250,
                    balance_cents: 100_000_000,
                    pending_cents: 1_000_000,
                    meta_json: make_payload(&pool, 4, id, 440),
                });
            }
        }
        5 => {
            for id in start_id..=end_id {
                let sku_id = ((id - 1) % 100_000) + 1;
                ctx.db.ledger_entries().insert(LedgerEntry {
                    id: 0,
                    account_id: ((id - 1) % 1_400_000) + 1,
                    sku_id,
                    merchant_id: ((sku_id - 1) % 2000) + 1,
                    promo_id: if id % 3 == 0 { ((id - 1) % 5000) + 1 } else { 0 },
                    qty: 1,
                    final_cents: 1500,
                    entry_type: "order".to_string(),
                    created_at: 1_700_000_000_000 + id * 1000,
                    audit_json: make_payload(&pool, 5, id, 410),
                });
            }
        }
        _ => return Err(format!("unknown flash_sale table_id: {}", table_id)),
    }
    Ok(())
}

#[reducer]
pub fn execute_flash_order(
    ctx: &ReducerContext,
    account_id: i64,
    sku_id: i64,
    promo_id: i64,
    qty: i64,
) -> Result<(), String> {
    if qty <= 0 {
        return Err("qty must be positive".to_string());
    }
    let mut sku = ctx
        .db
        .skus()
        .id()
        .find(sku_id)
        .ok_or_else(|| "sku not found".to_string())?;
    if sku.stock < qty {
        return Err("insufficient stock".to_string());
    }

    let mut discount_bps = 0i64;
    let mut promo_opt = None;
    if promo_id > 0 {
        let p = ctx
            .db
            .promo_buckets()
            .id()
            .find(promo_id)
            .ok_or_else(|| "promo not found".to_string())?;
        if p.claimed < p.cap {
            discount_bps = p.discount_bps;
            promo_opt = Some(p);
        }
    }

    let mut account = ctx
        .db
        .accounts()
        .id()
        .find(account_id)
        .ok_or_else(|| "account not found".to_string())?;

    let mut merchant = ctx
        .db
        .merchant_wallets()
        .id()
        .find(sku.merchant_id)
        .ok_or_else(|| "merchant not found".to_string())?;

    let unit_cents = sku.base_price_cents + (sku.base_price_cents * sku.surge_bps) / 10_000;
    let gross_cents = unit_cents * qty;
    let discount_cents = (gross_cents * discount_bps) / 10_000;
    let final_cents = gross_cents - discount_cents;
    let fee_cents = (final_cents * merchant.fee_bps) / 10_000;
    let net_merchant = final_cents - fee_cents;

    if account.kyc_tier < 1
        || account.balance_cents < final_cents
        || account.daily_spent_cents + final_cents > account.daily_limit_cents
    {
        return Err("risk or balance check failed".to_string());
    }

    let merchant_id = sku.merchant_id;
    sku.stock -= qty;
    ctx.db.skus().id().update(sku);

    if let Some(mut p) = promo_opt {
        p.claimed += 1;
        ctx.db.promo_buckets().id().update(p);
    }

    account.balance_cents -= final_cents;
    account.daily_spent_cents += final_cents;
    ctx.db.accounts().id().update(account);

    merchant.balance_cents += net_merchant;
    merchant.pending_cents += fee_cents;
    ctx.db.merchant_wallets().id().update(merchant);

    let now_ms = ctx.timestamp.to_micros_since_unix_epoch() / 1000;
    ctx.db.ledger_entries().insert(LedgerEntry {
        id: 0,
        account_id,
        sku_id,
        merchant_id,
        promo_id,
        qty,
        final_cents,
        entry_type: "order".to_string(),
        created_at: now_ms,
        audit_json: AUDIT_PAD.to_string(),
    });
    Ok(())
}

#[reducer]
pub fn settle_refund_or_restock(
    ctx: &ReducerContext,
    account_id: i64,
    sku_id: i64,
    qty: i64,
    refund_cents: i64,
) -> Result<(), String> {
    let mut sku = ctx
        .db
        .skus()
        .id()
        .find(sku_id)
        .ok_or_else(|| "sku not found".to_string())?;
    let merchant_id = sku.merchant_id;
    sku.stock += qty;
    ctx.db.skus().id().update(sku);

    let mut account = ctx
        .db
        .accounts()
        .id()
        .find(account_id)
        .ok_or_else(|| "account not found".to_string())?;
    account.balance_cents += refund_cents;
    ctx.db.accounts().id().update(account);

    if let Some(mut merchant) = ctx.db.merchant_wallets().id().find(merchant_id) {
        merchant.pending_cents = (merchant.pending_cents - 10).max(0);
        merchant.balance_cents += 10;
        ctx.db.merchant_wallets().id().update(merchant);
    }

    let now_ms = ctx.timestamp.to_micros_since_unix_epoch() / 1000;
    ctx.db.ledger_entries().insert(LedgerEntry {
        id: 0,
        account_id,
        sku_id,
        merchant_id,
        promo_id: 0,
        qty,
        final_cents: refund_cents,
        entry_type: "refund".to_string(),
        created_at: now_ms,
        audit_json: REFUND_PAD.to_string(),
    });
    Ok(())
}

#[procedure]
pub fn account_risk_snapshot(
    ctx: &mut ProcedureContext,
    account_id: i64,
    featured_sku_id: i64,
) -> String {
    ctx.with_tx(|tx| {
        let Some(acct) = tx.db.accounts().id().find(account_id) else {
            return "{\"error\":\"account not found\"}".to_string();
        };
        let Some(sku) = tx.db.skus().id().find(featured_sku_id) else {
            return "{\"error\":\"featured sku not found\"}".to_string();
        };

        let mut recent: Vec<i64> = tx
            .db
            .ledger_entries()
            .account_id()
            .filter(account_id)
            .map(|e| e.created_at)
            .collect();
        recent.sort_unstable_by(|a, b| b.cmp(a));
        let recent_count = recent.len().min(5);

        let mut out = String::with_capacity(256);
        let _ = write!(
            out,
            "{{\"account_id\":{},\"balance_cents\":{},\"daily_spent_cents\":{},\"kyc_tier\":{},\"recent_count\":{},\"sku_price_cents\":{},\"sku_stock\":{},\"surge_bps\":{}}}",
            account_id,
            acct.balance_cents,
            acct.daily_spent_cents,
            acct.kyc_tier,
            recent_count,
            sku.base_price_cents,
            sku.stock,
            sku.surge_bps
        );
        out
    })
}
