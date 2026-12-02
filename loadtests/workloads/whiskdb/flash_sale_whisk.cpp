#include "whisk_guest.hpp"

namespace {

constexpr const char* kAuditPad =
    "\"{\\\"t\\\":\\\"ord\\\",\\\"h\\\":\\\"a1B2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0e1F2"
    "g3H4i5J6k7L8m9N0o1P2q3R4s5T6u7V8w9X0y1Z2a3B4c5D6e7F8g9H0i1J2k3L4"
    "m5N6o7P8q9R0s1T2u3V4w5X6y7Z8a9B0c1D2e3F4g5H6i7J8k9L0m1N2o3P4q5R6"
    "s7T8u9V0w1X2y3Z4a5B6c7D8e9F0g1H2i3J4k5L6m7N8o9P0q1R2s3T4u5V6w7X8"
    "y9Z0a1B2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0\\\"}\"";

} // namespace

WHISK_INIT() {
    if (whisk::Exec(
            "CREATE TABLE IF NOT EXISTS accounts ("
            "id INTEGER PRIMARY KEY, "
            "username TEXT NOT NULL, "
            "email TEXT NOT NULL, "
            "kyc_tier INTEGER NOT NULL, "
            "daily_limit_cents INTEGER NOT NULL, "
            "daily_spent_cents INTEGER NOT NULL, "
            "balance_cents INTEGER NOT NULL, "
            "profile_json TEXT NOT NULL"
            ");") < 0) {
        return whisk::Error("failed to create accounts");
    }

    if (whisk::Exec(
            "CREATE TABLE IF NOT EXISTS skus ("
            "id INTEGER PRIMARY KEY, "
            "category_id INTEGER NOT NULL, "
            "merchant_id INTEGER NOT NULL, "
            "name TEXT NOT NULL, "
            "base_price_cents INTEGER NOT NULL, "
            "stock INTEGER NOT NULL, "
            "surge_bps INTEGER NOT NULL, "
            "specs_json TEXT NOT NULL"
            ");") < 0) {
        return whisk::Error("failed to create skus");
    }
    if (whisk::Exec("CREATE INDEX IF NOT EXISTS idx_skus_category ON skus(category_id);") < 0) {
        return whisk::Error("failed to create idx_skus_category");
    }

    if (whisk::Exec(
            "CREATE TABLE IF NOT EXISTS promo_buckets ("
            "id INTEGER PRIMARY KEY, "
            "code TEXT NOT NULL, "
            "discount_bps INTEGER NOT NULL, "
            "cap INTEGER NOT NULL, "
            "claimed INTEGER NOT NULL, "
            "rules_json TEXT NOT NULL"
            ");") < 0) {
        return whisk::Error("failed to create promo_buckets");
    }

    if (whisk::Exec(
            "CREATE TABLE IF NOT EXISTS merchant_wallets ("
            "id INTEGER PRIMARY KEY, "
            "name TEXT NOT NULL, "
            "fee_bps INTEGER NOT NULL, "
            "balance_cents INTEGER NOT NULL, "
            "pending_cents INTEGER NOT NULL, "
            "meta_json TEXT NOT NULL"
            ");") < 0) {
        return whisk::Error("failed to create merchant_wallets");
    }

    if (whisk::Exec(
            "CREATE TABLE IF NOT EXISTS ledger_entries ("
            "id INTEGER PRIMARY KEY AUTOINCREMENT, "
            "account_id INTEGER NOT NULL, "
            "sku_id INTEGER NOT NULL, "
            "merchant_id INTEGER NOT NULL, "
            "promo_id INTEGER NOT NULL, "
            "qty INTEGER NOT NULL, "
            "final_cents INTEGER NOT NULL, "
            "entry_type TEXT NOT NULL, "
            "created_at INTEGER NOT NULL, "
            "audit_json TEXT NOT NULL"
            ");") < 0) {
        return whisk::Error("failed to create ledger_entries");
    }
    if (whisk::Exec("CREATE INDEX IF NOT EXISTS idx_ledger_acct_ts ON ledger_entries(account_id, created_at);") < 0) {
        return whisk::Error("failed to create idx_ledger_acct_ts");
    }
    if (whisk::Exec("CREATE INDEX IF NOT EXISTS idx_ledger_sku ON ledger_entries(sku_id);") < 0) {
        return whisk::Error("failed to create idx_ledger_sku");
    }

    return whisk::Ok("{\"status\":\"ok\"}");
}

WHISK_FUNC(execute_flash_order) {
    whisk::StrView args = WHISK_ARGS();
    int64_t account_id = 0;
    int64_t sku_id = 0;
    int64_t promo_id = 0;
    int64_t qty = 1;
    if (!whisk::JsonGetInt(args, "account_id", account_id) ||
        !whisk::JsonGetInt(args, "sku_id", sku_id) ||
        !whisk::JsonGetInt(args, "qty", qty) || qty <= 0) {
        return whisk::Error("invalid execute_flash_order args");
    }
    whisk::JsonGetInt(args, "promo_id", promo_id);

    // 1. Read SKU
    whisk::Buf<64> s_p;
    s_p.append_char('[');
    s_p.append_int(sku_id);
    s_p.append_char(']');
    whisk::StrView s_res = whisk::Query(
        "SELECT merchant_id, base_price_cents, stock, surge_bps FROM skus WHERE id = ?1;",
        s_p.view());
    int64_t merchant_id = 0, base_price = 0, stock = 0, surge_bps = 0;
    if (s_res.empty() || !whisk::QueryRowInt(s_res, 0, merchant_id) ||
        !whisk::QueryRowInt(s_res, 1, base_price) ||
        !whisk::QueryRowInt(s_res, 2, stock) ||
        !whisk::QueryRowInt(s_res, 3, surge_bps)) {
        return whisk::Error("sku not found");
    }
    if (stock < qty) {
        return whisk::Error("insufficient stock");
    }

    // 2. Read promo bucket
    int64_t discount_bps = 0;
    bool apply_promo = false;
    if (promo_id > 0) {
        whisk::Buf<64> pr_p;
        pr_p.append_char('[');
        pr_p.append_int(promo_id);
        pr_p.append_char(']');
        whisk::StrView pr_res = whisk::Query(
            "SELECT discount_bps, cap, claimed FROM promo_buckets WHERE id = ?1;",
            pr_p.view());
        int64_t d_bps = 0, cap = 0, claimed = 0;
        if (pr_res.empty() || !whisk::QueryRowInt(pr_res, 0, d_bps) ||
            !whisk::QueryRowInt(pr_res, 1, cap) ||
            !whisk::QueryRowInt(pr_res, 2, claimed)) {
            return whisk::Error("promo not found");
        }
        if (claimed < cap) {
            discount_bps = d_bps;
            apply_promo = true;
        }
    }

    // 3. Read account
    whisk::Buf<64> a_p;
    a_p.append_char('[');
    a_p.append_int(account_id);
    a_p.append_char(']');
    whisk::StrView a_res = whisk::Query(
        "SELECT kyc_tier, daily_limit_cents, daily_spent_cents, balance_cents FROM accounts WHERE id = ?1;",
        a_p.view());
    int64_t kyc_tier = 0, daily_limit = 0, daily_spent = 0, balance = 0;
    if (a_res.empty() || !whisk::QueryRowInt(a_res, 0, kyc_tier) ||
        !whisk::QueryRowInt(a_res, 1, daily_limit) ||
        !whisk::QueryRowInt(a_res, 2, daily_spent) ||
        !whisk::QueryRowInt(a_res, 3, balance)) {
        return whisk::Error("account not found");
    }

    // 4. Read merchant wallet
    whisk::Buf<64> m_p;
    m_p.append_char('[');
    m_p.append_int(merchant_id);
    m_p.append_char(']');
    whisk::StrView m_res = whisk::Query(
        "SELECT fee_bps FROM merchant_wallets WHERE id = ?1;", m_p.view());
    int64_t fee_bps = 0;
    if (m_res.empty() || !whisk::QueryFirstInt(m_res, fee_bps)) {
        return whisk::Error("merchant not found");
    }

    int64_t unit_cents = base_price + (base_price * surge_bps) / 10000;
    int64_t gross_cents = unit_cents * qty;
    int64_t discount_cents = (gross_cents * discount_bps) / 10000;
    int64_t final_cents = gross_cents - discount_cents;
    int64_t fee_cents = (final_cents * fee_bps) / 10000;
    int64_t net_merchant = final_cents - fee_cents;

    if (kyc_tier < 1 || balance < final_cents || daily_spent + final_cents > daily_limit) {
        return whisk::Error("risk or balance check failed");
    }

    // 5. Update SKU stock
    whisk::Buf<64> u_sku;
    u_sku.append_char('[');
    u_sku.append_int(qty);
    u_sku.append_char(',');
    u_sku.append_int(sku_id);
    u_sku.append_char(']');
    if (whisk::Exec("UPDATE skus SET stock = stock - ?1 WHERE id = ?2;", u_sku.view()) != 1) {
        return whisk::Error("sku update failed");
    }

    // 6. Update promo claimed
    if (apply_promo) {
        whisk::Buf<64> u_pr;
        u_pr.append_char('[');
        u_pr.append_int(promo_id);
        u_pr.append_char(']');
        whisk::Exec("UPDATE promo_buckets SET claimed = claimed + 1 WHERE id = ?1;", u_pr.view());
    }

    // 7. Debit account
    whisk::Buf<96> u_acct;
    u_acct.append_char('[');
    u_acct.append_int(final_cents);
    u_acct.append_char(',');
    u_acct.append_int(final_cents);
    u_acct.append_char(',');
    u_acct.append_int(account_id);
    u_acct.append_char(']');
    if (whisk::Exec(
            "UPDATE accounts SET balance_cents = balance_cents - ?1, daily_spent_cents = daily_spent_cents + ?2 WHERE id = ?3;",
            u_acct.view()) != 1) {
        return whisk::Error("account update failed");
    }

    // 8. Credit merchant wallet
    whisk::Buf<96> u_merch;
    u_merch.append_char('[');
    u_merch.append_int(net_merchant);
    u_merch.append_char(',');
    u_merch.append_int(fee_cents);
    u_merch.append_char(',');
    u_merch.append_int(merchant_id);
    u_merch.append_char(']');
    if (whisk::Exec(
            "UPDATE merchant_wallets SET balance_cents = balance_cents + ?1, pending_cents = pending_cents + ?2 WHERE id = ?3;",
            u_merch.view()) != 1) {
        return whisk::Error("merchant update failed");
    }

    // 9. Insert ledger entry
    int64_t now_ms = whisk::NowMs();
    whisk::Buf<1024> ins_l;
    ins_l.append_char('[');
    ins_l.append_int(account_id);
    ins_l.append_char(',');
    ins_l.append_int(sku_id);
    ins_l.append_char(',');
    ins_l.append_int(merchant_id);
    ins_l.append_char(',');
    ins_l.append_int(promo_id);
    ins_l.append_char(',');
    ins_l.append_int(qty);
    ins_l.append_char(',');
    ins_l.append_int(final_cents);
    ins_l.append(",\"order\",");
    ins_l.append_int(now_ms);
    ins_l.append_char(',');
    ins_l.append(kAuditPad);
    ins_l.append_char(']');
    if (whisk::Exec(
            "INSERT INTO ledger_entries (account_id, sku_id, merchant_id, promo_id, qty, final_cents, entry_type, created_at, audit_json) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);",
            ins_l.view()) != 1) {
        return whisk::Error("ledger insert failed");
    }

    whisk::Buf<256> resp;
    resp.append("{\"status\":\"ordered\",\"account_id\":");
    resp.append_int(account_id);
    resp.append(",\"sku_id\":");
    resp.append_int(sku_id);
    resp.append(",\"merchant_id\":");
    resp.append_int(merchant_id);
    resp.append(",\"final_cents\":");
    resp.append_int(final_cents);
    resp.append(",\"remaining_stock\":");
    resp.append_int(stock - qty);
    resp.append(",\"remaining_balance\":");
    resp.append_int(balance - final_cents);
    resp.append_char('}');
    return whisk::Ok(resp.view());
}

WHISK_FUNC(settle_refund_or_restock) {
    whisk::StrView args = WHISK_ARGS();
    int64_t account_id = 0;
    int64_t sku_id = 0;
    int64_t qty = 10;
    int64_t refund_cents = 25000;
    if (!whisk::JsonGetInt(args, "account_id", account_id) ||
        !whisk::JsonGetInt(args, "sku_id", sku_id)) {
        return whisk::Error("missing settle args");
    }
    whisk::JsonGetInt(args, "qty", qty);
    whisk::JsonGetInt(args, "refund_cents", refund_cents);

    whisk::Buf<64> s_p;
    s_p.append_char('[');
    s_p.append_int(sku_id);
    s_p.append_char(']');
    whisk::StrView s_res = whisk::Query(
        "SELECT merchant_id, stock FROM skus WHERE id = ?1;", s_p.view());
    int64_t merchant_id = 0, stock = 0;
    if (s_res.empty() || !whisk::QueryRowInt(s_res, 0, merchant_id) ||
        !whisk::QueryRowInt(s_res, 1, stock)) {
        return whisk::Error("sku not found");
    }

    whisk::Buf<64> u_s;
    u_s.append_char('[');
    u_s.append_int(qty);
    u_s.append_char(',');
    u_s.append_int(sku_id);
    u_s.append_char(']');
    if (whisk::Exec("UPDATE skus SET stock = stock + ?1 WHERE id = ?2;", u_s.view()) != 1) {
        return whisk::Error("sku restock failed");
    }

    whisk::Buf<64> u_a;
    u_a.append_char('[');
    u_a.append_int(refund_cents);
    u_a.append_char(',');
    u_a.append_int(account_id);
    u_a.append_char(']');
    if (whisk::Exec("UPDATE accounts SET balance_cents = balance_cents + ?1 WHERE id = ?2;", u_a.view()) != 1) {
        return whisk::Error("account refund failed");
    }

    whisk::Buf<64> u_m;
    u_m.append_char('[');
    u_m.append_int(merchant_id);
    u_m.append_char(']');
    if (whisk::Exec(
            "UPDATE merchant_wallets SET pending_cents = MAX(0, pending_cents - 10), balance_cents = balance_cents + 10 WHERE id = ?1;",
            u_m.view()) != 1) {
        return whisk::Error("merchant settle failed");
    }

    int64_t now_ms = whisk::NowMs();
    whisk::Buf<1024> ins_l;
    ins_l.append_char('[');
    ins_l.append_int(account_id);
    ins_l.append_char(',');
    ins_l.append_int(sku_id);
    ins_l.append_char(',');
    ins_l.append_int(merchant_id);
    ins_l.append(",0,");
    ins_l.append_int(qty);
    ins_l.append_char(',');
    ins_l.append_int(refund_cents);
    ins_l.append(",\"refund\",");
    ins_l.append_int(now_ms);
    ins_l.append_char(',');
    ins_l.append(kAuditPad);
    ins_l.append_char(']');
    whisk::Exec(
        "INSERT INTO ledger_entries (account_id, sku_id, merchant_id, promo_id, qty, final_cents, entry_type, created_at, audit_json) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);",
        ins_l.view());

    whisk::Buf<256> resp;
    resp.append("{\"status\":\"settled\",\"account_id\":");
    resp.append_int(account_id);
    resp.append(",\"sku_id\":");
    resp.append_int(sku_id);
    resp.append(",\"new_stock\":");
    resp.append_int(stock + qty);
    resp.append_char('}');
    return whisk::Ok(resp.view());
}

WHISK_FUNC(account_risk_snapshot) {
    whisk::StrView args = WHISK_ARGS();
    int64_t account_id = 0;
    int64_t featured_sku_id = 1;
    if (!whisk::JsonGetInt(args, "account_id", account_id)) {
        return whisk::Error("missing account_id");
    }
    whisk::JsonGetInt(args, "featured_sku_id", featured_sku_id);

    whisk::Buf<64> a_p;
    a_p.append_char('[');
    a_p.append_int(account_id);
    a_p.append_char(']');
    whisk::StrView a_res = whisk::Query(
        "SELECT balance_cents, daily_spent_cents, kyc_tier FROM accounts WHERE id = ?1;",
        a_p.view());
    int64_t balance = 0, daily_spent = 0, kyc = 0;
    if (a_res.empty() || !whisk::QueryRowInt(a_res, 0, balance) ||
        !whisk::QueryRowInt(a_res, 1, daily_spent) ||
        !whisk::QueryRowInt(a_res, 2, kyc)) {
        return whisk::Error("account not found");
    }

    whisk::StrView l_res = whisk::Query(
        "SELECT id, sku_id, final_cents, created_at FROM ledger_entries WHERE account_id = ?1 ORDER BY created_at DESC LIMIT 5;",
        a_p.view());
    whisk::QueryCursor l_cur(l_res);

    whisk::Buf<64> s_p;
    s_p.append_char('[');
    s_p.append_int(featured_sku_id);
    s_p.append_char(']');
    whisk::StrView s_res = whisk::Query(
        "SELECT base_price_cents, stock, surge_bps FROM skus WHERE id = ?1;", s_p.view());
    int64_t sku_price = 0, sku_stock = 0, surge_bps = 0;
    if (s_res.empty() || !whisk::QueryRowInt(s_res, 0, sku_price) ||
        !whisk::QueryRowInt(s_res, 1, sku_stock) ||
        !whisk::QueryRowInt(s_res, 2, surge_bps)) {
        return whisk::Error("featured sku not found");
    }

    whisk::Buf<512> resp;
    resp.append("{\"account_id\":");
    resp.append_int(account_id);
    resp.append(",\"balance_cents\":");
    resp.append_int(balance);
    resp.append(",\"daily_spent_cents\":");
    resp.append_int(daily_spent);
    resp.append(",\"kyc_tier\":");
    resp.append_int(kyc);
    resp.append(",\"recent_count\":");
    resp.append_int(static_cast<int64_t>(l_cur.RowCount()));
    resp.append(",\"sku_price_cents\":");
    resp.append_int(sku_price);
    resp.append(",\"sku_stock\":");
    resp.append_int(sku_stock);
    resp.append(",\"surge_bps\":");
    resp.append_int(surge_bps);
    resp.append_char('}');
    return whisk::Ok(resp.view());
}
