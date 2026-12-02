DROP TABLE IF EXISTS messages CASCADE;
DROP TABLE IF EXISTS rooms CASCADE;
DROP TABLE IF EXISTS bid_history CASCADE;
DROP TABLE IF EXISTS listings CASCADE;
DROP TABLE IF EXISTS users CASCADE;

CREATE TABLE users (
    id BIGINT PRIMARY KEY,
    handle TEXT NOT NULL,
    balance_cents BIGINT NOT NULL,
    rating_bps BIGINT NOT NULL,
    profile_json TEXT NOT NULL
);

CREATE TABLE listings (
    id BIGINT PRIMARY KEY,
    seller_id BIGINT NOT NULL,
    category_id BIGINT NOT NULL,
    status BIGINT NOT NULL,
    current_bid_cents BIGINT NOT NULL,
    bid_count BIGINT NOT NULL,
    ends_at BIGINT NOT NULL,
    specs_json TEXT NOT NULL
);
CREATE INDEX idx_listings_cat_status ON listings (category_id, status);

CREATE TABLE bid_history (
    id BIGSERIAL PRIMARY KEY,
    listing_id BIGINT NOT NULL,
    user_id BIGINT NOT NULL,
    amount_cents BIGINT NOT NULL,
    created_at BIGINT NOT NULL,
    meta_json TEXT NOT NULL
);
CREATE INDEX idx_bids_listing_id ON bid_history (listing_id, id DESC);
CREATE INDEX idx_bids_user_id ON bid_history (user_id, id DESC);

CREATE TABLE rooms (
    id BIGINT PRIMARY KEY,
    title TEXT NOT NULL,
    msg_count BIGINT NOT NULL,
    last_msg_at BIGINT NOT NULL,
    config_json TEXT NOT NULL
);

CREATE TABLE messages (
    id BIGSERIAL PRIMARY KEY,
    room_id BIGINT NOT NULL,
    user_id BIGINT NOT NULL,
    created_at BIGINT NOT NULL,
    body_json TEXT NOT NULL
);
CREATE INDEX idx_messages_room_id ON messages (room_id, id DESC);

CREATE OR REPLACE FUNCTION fn_get_listing_feed(p_listing_id BIGINT) RETURNS TEXT
LANGUAGE plpgsql
STABLE
AS $$
DECLARE
    v_l RECORD;
    v_bids JSON;
BEGIN
    SELECT id, seller_id, current_bid_cents, bid_count, status
      INTO v_l
      FROM listings WHERE id = p_listing_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'listing not found';
    END IF;

    SELECT COALESCE(json_agg(row_to_json(sub)), '[]'::json)
      INTO v_bids
      FROM (
          SELECT id, user_id, amount_cents, created_at
            FROM bid_history
           WHERE listing_id = p_listing_id
           ORDER BY id DESC
           LIMIT 10
      ) sub;

    RETURN json_build_object(
        'listing_id', v_l.id,
        'seller_id', v_l.seller_id,
        'current_bid_cents', v_l.current_bid_cents,
        'bid_count', v_l.bid_count,
        'status', v_l.status,
        'recent_bids', v_bids
    )::TEXT;
END;
$$;

CREATE OR REPLACE FUNCTION fn_get_user_activity(p_user_id BIGINT) RETURNS TEXT
LANGUAGE plpgsql
STABLE
AS $$
DECLARE
    v_u RECORD;
    v_cnt BIGINT;
BEGIN
    SELECT id, handle, balance_cents, rating_bps
      INTO v_u
      FROM users WHERE id = p_user_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'user not found';
    END IF;

    SELECT COUNT(*) INTO v_cnt FROM (
        SELECT id FROM bid_history WHERE user_id = p_user_id ORDER BY id DESC LIMIT 10
    ) sub;

    RETURN json_build_object(
        'user_id', v_u.id,
        'handle', v_u.handle,
        'balance_cents', v_u.balance_cents,
        'rating_bps', v_u.rating_bps,
        'bid_count', v_cnt
    )::TEXT;
END;
$$;

CREATE OR REPLACE FUNCTION fn_browse_category(p_category_id BIGINT) RETURNS TEXT
LANGUAGE sql
STABLE
AS $$
    WITH lst AS (
        SELECT id, seller_id, current_bid_cents, bid_count, ends_at
          FROM listings
         WHERE category_id = p_category_id AND status = 1
         LIMIT 15
    )
    SELECT json_build_object(
        'category_id', p_category_id,
        'count', (SELECT COUNT(*) FROM lst),
        'listings', COALESCE((SELECT json_agg(row_to_json(lst)) FROM lst), '[]'::json)
    )::TEXT;
$$;

CREATE OR REPLACE FUNCTION fn_place_bid(
    p_listing_id BIGINT,
    p_user_id BIGINT,
    p_bid_increment BIGINT
) RETURNS TEXT
LANGUAGE plpgsql
AS $$
DECLARE
    v_status BIGINT;
    v_cur_bid BIGINT;
    v_new_bid BIGINT;
    v_bal BIGINT;
    v_inc BIGINT := GREATEST(1, p_bid_increment);
    v_now_ms BIGINT := (EXTRACT(EPOCH FROM clock_timestamp()) * 1000)::BIGINT;
    v_meta TEXT := '{"t":"bid","h":"b1A2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0e1F2g3H4i5J6k7L8m9N0o1P2q3R4s5T6u7V8w9X0y1Z2a3B4c5D6e7F8g9H0i1J2k3L4"}';
BEGIN
    SELECT status, current_bid_cents
      INTO v_status, v_cur_bid
      FROM listings WHERE id = p_listing_id FOR UPDATE;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'listing not found';
    END IF;
    IF v_status <> 1 THEN
        RAISE EXCEPTION 'listing inactive';
    END IF;

    v_new_bid := v_cur_bid + v_inc;

    SELECT balance_cents INTO v_bal FROM users WHERE id = p_user_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'user not found';
    END IF;
    IF v_bal < v_new_bid THEN
        RAISE EXCEPTION 'insufficient balance';
    END IF;

    UPDATE listings
       SET current_bid_cents = current_bid_cents + v_inc,
           bid_count = bid_count + 1
     WHERE id = p_listing_id;

    INSERT INTO bid_history (listing_id, user_id, amount_cents, created_at, meta_json)
    VALUES (p_listing_id, p_user_id, v_new_bid, v_now_ms, v_meta);

    RETURN json_build_object(
        'status', 'bid_placed',
        'listing_id', p_listing_id,
        'user_id', p_user_id,
        'amount_cents', v_new_bid
    )::TEXT;
END;
$$;

CREATE OR REPLACE FUNCTION fn_post_message(
    p_room_id BIGINT,
    p_user_id BIGINT,
    p_body_json TEXT
) RETURNS TEXT
LANGUAGE plpgsql
AS $$
DECLARE
    v_now_ms BIGINT := (EXTRACT(EPOCH FROM clock_timestamp()) * 1000)::BIGINT;
BEGIN
    UPDATE rooms
       SET msg_count = msg_count + 1,
           last_msg_at = v_now_ms
     WHERE id = p_room_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'room not found';
    END IF;

    INSERT INTO messages (room_id, user_id, created_at, body_json)
    VALUES (p_room_id, p_user_id, v_now_ms, p_body_json);

    RETURN json_build_object(
        'status', 'posted',
        'room_id', p_room_id,
        'created_at', v_now_ms
    )::TEXT;
END;
$$;
