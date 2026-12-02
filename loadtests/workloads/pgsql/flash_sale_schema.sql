DROP TABLE IF EXISTS ledger_entries CASCADE;
DROP TABLE IF EXISTS merchant_wallets CASCADE;
DROP TABLE IF EXISTS promo_buckets CASCADE;
DROP TABLE IF EXISTS skus CASCADE;
DROP TABLE IF EXISTS accounts CASCADE;

CREATE TABLE accounts (
    id BIGINT PRIMARY KEY,
    username TEXT NOT NULL,
    email TEXT NOT NULL,
    kyc_tier BIGINT NOT NULL,
    daily_limit_cents BIGINT NOT NULL,
    daily_spent_cents BIGINT NOT NULL,
    balance_cents BIGINT NOT NULL,
    profile_json TEXT NOT NULL
);

CREATE TABLE skus (
    id BIGINT PRIMARY KEY,
    category_id BIGINT NOT NULL,
    merchant_id BIGINT NOT NULL,
    name TEXT NOT NULL,
    base_price_cents BIGINT NOT NULL,
    stock BIGINT NOT NULL,
    surge_bps BIGINT NOT NULL,
    specs_json TEXT NOT NULL
);
CREATE INDEX idx_skus_category ON skus (category_id);

CREATE TABLE promo_buckets (
    id BIGINT PRIMARY KEY,
    code TEXT NOT NULL,
    discount_bps BIGINT NOT NULL,
    cap BIGINT NOT NULL,
    claimed BIGINT NOT NULL,
    rules_json TEXT NOT NULL
);

CREATE TABLE merchant_wallets (
    id BIGINT PRIMARY KEY,
    name TEXT NOT NULL,
    fee_bps BIGINT NOT NULL,
    balance_cents BIGINT NOT NULL,
    pending_cents BIGINT NOT NULL,
    meta_json TEXT NOT NULL
);

CREATE TABLE ledger_entries (
    id BIGSERIAL PRIMARY KEY,
    account_id BIGINT NOT NULL,
    sku_id BIGINT NOT NULL,
    merchant_id BIGINT NOT NULL,
    promo_id BIGINT NOT NULL,
    qty BIGINT NOT NULL,
    final_cents BIGINT NOT NULL,
    entry_type TEXT NOT NULL,
    created_at BIGINT NOT NULL,
    audit_json TEXT NOT NULL
);
CREATE INDEX idx_ledger_acct_ts ON ledger_entries (account_id, created_at DESC);
CREATE INDEX idx_ledger_sku ON ledger_entries (sku_id);

-- Co-located 1-RTT PL/pgSQL functions for pgsql_plpgsql mode

CREATE OR REPLACE FUNCTION fn_execute_flash_order(
    p_account_id BIGINT,
    p_sku_id BIGINT,
    p_promo_id BIGINT,
    p_qty BIGINT
) RETURNS TEXT
LANGUAGE plpgsql
AS $$
DECLARE
    v_merchant_id BIGINT;
    v_base_price BIGINT;
    v_stock BIGINT;
    v_surge_bps BIGINT;
    v_discount_bps BIGINT := 0;
    v_cap BIGINT;
    v_claimed BIGINT;
    v_apply_promo BOOLEAN := FALSE;
    v_kyc_tier BIGINT;
    v_daily_limit BIGINT;
    v_daily_spent BIGINT;
    v_balance BIGINT;
    v_fee_bps BIGINT;
    v_unit_cents BIGINT;
    v_gross_cents BIGINT;
    v_discount_cents BIGINT;
    v_final_cents BIGINT;
    v_fee_cents BIGINT;
    v_net_merchant BIGINT;
    v_now_ms BIGINT := (EXTRACT(EPOCH FROM clock_timestamp()) * 1000)::BIGINT;
    v_audit TEXT := '{"t":"ord","h":"a1B2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0e1F2g3H4i5J6k7L8m9N0o1P2q3R4s5T6u7V8w9X0y1Z2a3B4c5D6e7F8g9H0i1J2k3L4m5N6o7P8q9R0s1T2u3V4w5X6y7Z8a9B0c1D2e3F4g5H6i7J8k9L0m1N2o3P4q5R6s7T8u9V0w1X2y3Z4a5B6c7D8e9F0g1H2i3J4k5L6m7N8o9P0q1R2s3T4u5V6w7X8y9Z0a1B2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0"}';
BEGIN
    IF p_qty <= 0 THEN
        RAISE EXCEPTION 'qty must be positive';
    END IF;

    -- Lock in canonical table order: skus -> promo_buckets -> accounts -> merchant_wallets
    SELECT merchant_id, base_price_cents, stock, surge_bps
      INTO v_merchant_id, v_base_price, v_stock, v_surge_bps
      FROM skus WHERE id = p_sku_id FOR UPDATE;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'sku not found';
    END IF;
    IF v_stock < p_qty THEN
        RAISE EXCEPTION 'insufficient stock';
    END IF;

    IF p_promo_id > 0 THEN
        SELECT discount_bps, cap, claimed
          INTO v_discount_bps, v_cap, v_claimed
          FROM promo_buckets WHERE id = p_promo_id FOR UPDATE;
        IF NOT FOUND THEN
            RAISE EXCEPTION 'promo not found';
        END IF;
        IF v_claimed < v_cap THEN
            v_apply_promo := TRUE;
        ELSE
            v_discount_bps := 0;
        END IF;
    END IF;

    SELECT kyc_tier, daily_limit_cents, daily_spent_cents, balance_cents
      INTO v_kyc_tier, v_daily_limit, v_daily_spent, v_balance
      FROM accounts WHERE id = p_account_id FOR UPDATE;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'account not found';
    END IF;

    SELECT fee_bps INTO v_fee_bps
      FROM merchant_wallets WHERE id = v_merchant_id FOR UPDATE;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'merchant not found';
    END IF;

    v_unit_cents := v_base_price + (v_base_price * v_surge_bps) / 10000;
    v_gross_cents := v_unit_cents * p_qty;
    v_discount_cents := (v_gross_cents * v_discount_bps) / 10000;
    v_final_cents := v_gross_cents - v_discount_cents;
    v_fee_cents := (v_final_cents * v_fee_bps) / 10000;
    v_net_merchant := v_final_cents - v_fee_cents;

    IF v_kyc_tier < 1 OR v_balance < v_final_cents OR v_daily_spent + v_final_cents > v_daily_limit THEN
        RAISE EXCEPTION 'risk or balance check failed';
    END IF;

    UPDATE skus SET stock = stock - p_qty WHERE id = p_sku_id;
    IF v_apply_promo THEN
        UPDATE promo_buckets SET claimed = claimed + 1 WHERE id = p_promo_id;
    END IF;
    UPDATE accounts
       SET balance_cents = balance_cents - v_final_cents,
           daily_spent_cents = daily_spent_cents + v_final_cents
     WHERE id = p_account_id;
    UPDATE merchant_wallets
       SET balance_cents = balance_cents + v_net_merchant,
           pending_cents = pending_cents + v_fee_cents
     WHERE id = v_merchant_id;

    INSERT INTO ledger_entries (account_id, sku_id, merchant_id, promo_id, qty, final_cents, entry_type, created_at, audit_json)
    VALUES (p_account_id, p_sku_id, v_merchant_id, p_promo_id, p_qty, v_final_cents, 'order', v_now_ms, v_audit);

    RETURN json_build_object(
        'status', 'ordered',
        'account_id', p_account_id,
        'sku_id', p_sku_id,
        'merchant_id', v_merchant_id,
        'final_cents', v_final_cents,
        'remaining_stock', v_stock - p_qty,
        'remaining_balance', v_balance - v_final_cents
    )::TEXT;
END;
$$;

CREATE OR REPLACE FUNCTION fn_settle_refund_or_restock(
    p_account_id BIGINT,
    p_sku_id BIGINT,
    p_qty BIGINT,
    p_refund_cents BIGINT
) RETURNS TEXT
LANGUAGE plpgsql
AS $$
DECLARE
    v_merchant_id BIGINT;
    v_new_stock BIGINT;
    v_now_ms BIGINT := (EXTRACT(EPOCH FROM clock_timestamp()) * 1000)::BIGINT;
    v_audit TEXT := '{"t":"ref","h":"a1B2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0e1F2g3H4i5J6k7L8m9N0o1P2q3R4s5T6u7V8w9X0y1Z2a3B4c5D6e7F8g9H0i1J2k3L4m5N6o7P8q9R0s1T2u3V4w5X6y7Z8a9B0c1D2e3F4g5H6i7J8k9L0m1N2o3P4q5R6s7T8u9V0w1X2y3Z4a5B6c7D8e9F0g1H2i3J4k5L6m7N8o9P0q1R2s3T4u5V6w7X8y9Z0a1B2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0"}';
BEGIN
    UPDATE skus SET stock = stock + p_qty WHERE id = p_sku_id
    RETURNING merchant_id, stock INTO v_merchant_id, v_new_stock;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'sku not found';
    END IF;

    UPDATE accounts SET balance_cents = balance_cents + p_refund_cents WHERE id = p_account_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'account not found';
    END IF;

    UPDATE merchant_wallets
       SET pending_cents = GREATEST(0, pending_cents - 10),
           balance_cents = balance_cents + 10
     WHERE id = v_merchant_id;

    INSERT INTO ledger_entries (account_id, sku_id, merchant_id, promo_id, qty, final_cents, entry_type, created_at, audit_json)
    VALUES (p_account_id, p_sku_id, v_merchant_id, 0, p_qty, p_refund_cents, 'refund', v_now_ms, v_audit);

    RETURN json_build_object(
        'status', 'settled',
        'account_id', p_account_id,
        'sku_id', p_sku_id,
        'new_stock', v_new_stock
    )::TEXT;
END;
$$;

CREATE OR REPLACE FUNCTION fn_account_risk_snapshot(
    p_account_id BIGINT,
    p_featured_sku_id BIGINT
) RETURNS TEXT
LANGUAGE plpgsql
STABLE
AS $$
DECLARE
    v_balance BIGINT;
    v_daily_spent BIGINT;
    v_kyc BIGINT;
    v_recent_count BIGINT;
    v_sku_price BIGINT;
    v_sku_stock BIGINT;
    v_surge_bps BIGINT;
BEGIN
    SELECT balance_cents, daily_spent_cents, kyc_tier
      INTO v_balance, v_daily_spent, v_kyc
      FROM accounts WHERE id = p_account_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'account not found';
    END IF;

    SELECT COUNT(*) INTO v_recent_count FROM (
        SELECT id FROM ledger_entries
         WHERE account_id = p_account_id
         ORDER BY created_at DESC LIMIT 5
    ) sub;

    SELECT base_price_cents, stock, surge_bps
      INTO v_sku_price, v_sku_stock, v_surge_bps
      FROM skus WHERE id = p_featured_sku_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'featured sku not found';
    END IF;

    RETURN json_build_object(
        'account_id', p_account_id,
        'balance_cents', v_balance,
        'daily_spent_cents', v_daily_spent,
        'kyc_tier', v_kyc,
        'recent_count', v_recent_count,
        'sku_price_cents', v_sku_price,
        'sku_stock', v_sku_stock,
        'surge_bps', v_surge_bps
    )::TEXT;
END;
$$;
