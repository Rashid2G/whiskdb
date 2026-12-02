package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"os/signal"
	"syscall"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

const (
	defaultDatabaseURL = "postgres://bench:bench@127.0.0.1:5432/bench?sslmode=disable"
	defaultListenAddr  = ":8090"
	maxBodyBytes       = 1 << 20
	auditPadJSON       = `{"t":"ord","h":"a1B2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0e1F2g3H4i5J6k7L8m9N0o1P2q3R4s5T6u7V8w9X0y1Z2a3B4c5D6e7F8g9H0i1J2k3L4m5N6o7P8q9R0s1T2u3V4w5X6y7Z8a9B0c1D2e3F4g5H6i7J8k9L0m1N2o3P4q5R6s7T8u9V0w1X2y3Z4a5B6c7D8e9F0g1H2i3J4k5L6m7N8o9P0q1R2s3T4u5V6w7X8y9Z0a1B2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0"}`
	bidMetaJSON        = `{"t":"bid","h":"b1A2c3D4e5F6g7H8i9J0k1L2m3N4o5P6q7R8s9T0u1V2w3X4y5Z6a7B8c9D0e1F2g3H4i5J6k7L8m9N0o1P2q3R4s5T6u7V8w9X0y1Z2a3B4c5D6e7F8g9H0i1J2k3L4"}`
)

type server struct {
	pool *pgxpool.Pool
}

type httpError struct {
	status int
	msg    string
}

func (e *httpError) Error() string {
	return e.msg
}

func envOrDefault(key, fallback string) string {
	if v := os.Getenv(key); v != "" {
		return v
	}
	return fallback
}

func nowMS() int64 {
	return time.Now().UnixMilli()
}

func decodeJSON(r *http.Request, dst any) error {
	dec := json.NewDecoder(io.LimitReader(r.Body, maxBodyBytes))
	if err := dec.Decode(dst); err != nil {
		return &httpError{status: http.StatusBadRequest, msg: "invalid json"}
	}
	return nil
}

func writeJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(v)
}

func handleErr(w http.ResponseWriter, err error) {
	var he *httpError
	if errors.As(err, &he) {
		writeJSON(w, he.status, map[string]string{"error": he.msg})
		return
	}
	if errors.Is(err, pgx.ErrNoRows) {
		writeJSON(w, http.StatusNotFound, map[string]string{"error": "not found"})
		return
	}
	writeJSON(w, http.StatusInternalServerError, map[string]string{"error": err.Error()})
}

func (s *server) withTx(ctx context.Context, fn func(pgx.Tx) error) error {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return err
	}
	defer func() {
		_ = tx.Rollback(ctx)
	}()
	if err := fn(tx); err != nil {
		return err
	}
	return tx.Commit(ctx)
}

func (s *server) handleHealth(w http.ResponseWriter, _ *http.Request) {
	writeJSON(w, http.StatusOK, map[string]string{"status": "ok"})
}

// ============================================================================
// Scenario 1: flash_sale
// ============================================================================

func (s *server) handleFlashOrder(w http.ResponseWriter, r *http.Request) {
	var req struct {
		AccountID int64 `json:"account_id"`
		SkuID     int64 `json:"sku_id"`
		PromoID   int64 `json:"promo_id"`
		Qty       int64 `json:"qty"`
	}
	if err := decodeJSON(r, &req); err != nil {
		handleErr(w, err)
		return
	}
	if req.Qty <= 0 {
		handleErr(w, &httpError{status: http.StatusBadRequest, msg: "qty must be positive"})
		return
	}

	ctx := r.Context()
	var (
		merchantID   int64
		finalCents   int64
		remainStock  int64
		remainBal    int64
	)

	err := s.withTx(ctx, func(tx pgx.Tx) error {
		var basePrice, stock, surgeBps int64
		if err := tx.QueryRow(ctx,
			`SELECT merchant_id, base_price_cents, stock, surge_bps FROM skus WHERE id = $1 FOR UPDATE`,
			req.SkuID,
		).Scan(&merchantID, &basePrice, &stock, &surgeBps); err != nil {
			return err
		}
		if stock < req.Qty {
			return &httpError{status: http.StatusConflict, msg: "insufficient stock"}
		}

		var discountBps int64
		var applyPromo bool
		if req.PromoID > 0 {
			var capVal, claimed int64
			if err := tx.QueryRow(ctx,
				`SELECT discount_bps, cap, claimed FROM promo_buckets WHERE id = $1 FOR UPDATE`,
				req.PromoID,
			).Scan(&discountBps, &capVal, &claimed); err != nil {
				return err
			}
			if claimed < capVal {
				applyPromo = true
			} else {
				discountBps = 0
			}
		}

		var kycTier, dailyLimit, dailySpent, balance int64
		if err := tx.QueryRow(ctx,
			`SELECT kyc_tier, daily_limit_cents, daily_spent_cents, balance_cents FROM accounts WHERE id = $1 FOR UPDATE`,
			req.AccountID,
		).Scan(&kycTier, &dailyLimit, &dailySpent, &balance); err != nil {
			return err
		}

		var feeBps int64
		if err := tx.QueryRow(ctx,
			`SELECT fee_bps FROM merchant_wallets WHERE id = $1 FOR UPDATE`,
			merchantID,
		).Scan(&feeBps); err != nil {
			return err
		}

		unitCents := basePrice + (basePrice*surgeBps)/10000
		grossCents := unitCents * req.Qty
		discountCents := (grossCents * discountBps) / 10000
		finalCents = grossCents - discountCents
		feeCents := (finalCents * feeBps) / 10000
		netMerchant := finalCents - feeCents

		if kycTier < 1 || balance < finalCents || dailySpent+finalCents > dailyLimit {
			return &httpError{status: http.StatusBadRequest, msg: "risk or balance check failed"}
		}

		remainStock = stock - req.Qty
		remainBal = balance - finalCents

		if _, err := tx.Exec(ctx, `UPDATE skus SET stock = stock - $1 WHERE id = $2`, req.Qty, req.SkuID); err != nil {
			return err
		}
		if applyPromo {
			if _, err := tx.Exec(ctx, `UPDATE promo_buckets SET claimed = claimed + 1 WHERE id = $1`, req.PromoID); err != nil {
				return err
			}
		}
		if _, err := tx.Exec(ctx,
			`UPDATE accounts SET balance_cents = balance_cents - $1, daily_spent_cents = daily_spent_cents + $1 WHERE id = $2`,
			finalCents, req.AccountID,
		); err != nil {
			return err
		}
		if _, err := tx.Exec(ctx,
			`UPDATE merchant_wallets SET balance_cents = balance_cents + $1, pending_cents = pending_cents + $2 WHERE id = $3`,
			netMerchant, feeCents, merchantID,
		); err != nil {
			return err
		}
		_, err := tx.Exec(ctx,
			`INSERT INTO ledger_entries (account_id, sku_id, merchant_id, promo_id, qty, final_cents, entry_type, created_at, audit_json)
			 VALUES ($1, $2, $3, $4, $5, $6, 'order', $7, $8)`,
			req.AccountID, req.SkuID, merchantID, req.PromoID, req.Qty, finalCents, nowMS(), auditPadJSON,
		)
		return err
	})
	if err != nil {
		handleErr(w, err)
		return
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"status":            "ordered",
		"account_id":        req.AccountID,
		"sku_id":            req.SkuID,
		"merchant_id":       merchantID,
		"final_cents":       finalCents,
		"remaining_stock":   remainStock,
		"remaining_balance": remainBal,
	})
}

func (s *server) handleSettleRefund(w http.ResponseWriter, r *http.Request) {
	var req struct {
		AccountID   int64 `json:"account_id"`
		SkuID       int64 `json:"sku_id"`
		Qty         int64 `json:"qty"`
		RefundCents int64 `json:"refund_cents"`
	}
	if err := decodeJSON(r, &req); err != nil {
		handleErr(w, err)
		return
	}
	if req.Qty <= 0 {
		req.Qty = 10
	}
	if req.RefundCents <= 0 {
		req.RefundCents = 25000
	}

	ctx := r.Context()
	var merchantID, newStock int64

	err := s.withTx(ctx, func(tx pgx.Tx) error {
		if err := tx.QueryRow(ctx,
			`UPDATE skus SET stock = stock + $1 WHERE id = $2 RETURNING merchant_id, stock`,
			req.Qty, req.SkuID,
		).Scan(&merchantID, &newStock); err != nil {
			return err
		}
		tag, err := tx.Exec(ctx,
			`UPDATE accounts SET balance_cents = balance_cents + $1 WHERE id = $2`,
			req.RefundCents, req.AccountID,
		)
		if err != nil {
			return err
		}
		if tag.RowsAffected() == 0 {
			return pgx.ErrNoRows
		}
		if _, err := tx.Exec(ctx,
			`UPDATE merchant_wallets SET pending_cents = GREATEST(0, pending_cents - 10), balance_cents = balance_cents + 10 WHERE id = $1`,
			merchantID,
		); err != nil {
			return err
		}
		_, err = tx.Exec(ctx,
			`INSERT INTO ledger_entries (account_id, sku_id, merchant_id, promo_id, qty, final_cents, entry_type, created_at, audit_json)
			 VALUES ($1, $2, $3, 0, $4, $5, 'refund', $6, $7)`,
			req.AccountID, req.SkuID, merchantID, req.Qty, req.RefundCents, nowMS(), auditPadJSON,
		)
		return err
	})
	if err != nil {
		handleErr(w, err)
		return
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"status":     "settled",
		"account_id": req.AccountID,
		"sku_id":     req.SkuID,
		"new_stock":  newStock,
	})
}

func (s *server) handleAccountRiskSnapshot(w http.ResponseWriter, r *http.Request) {
	var req struct {
		AccountID     int64 `json:"account_id"`
		FeaturedSkuID int64 `json:"featured_sku_id"`
	}
	if err := decodeJSON(r, &req); err != nil {
		handleErr(w, err)
		return
	}
	if req.FeaturedSkuID <= 0 {
		req.FeaturedSkuID = 1
	}

	ctx := r.Context()
	var balance, dailySpent, kycTier int64
	if err := s.pool.QueryRow(ctx,
		`SELECT balance_cents, daily_spent_cents, kyc_tier FROM accounts WHERE id = $1`,
		req.AccountID,
	).Scan(&balance, &dailySpent, &kycTier); err != nil {
		handleErr(w, err)
		return
	}

	rows, err := s.pool.Query(ctx,
		`SELECT id, sku_id, final_cents, created_at FROM ledger_entries WHERE account_id = $1 ORDER BY created_at DESC LIMIT 5`,
		req.AccountID,
	)
	if err != nil {
		handleErr(w, err)
		return
	}
	var recentCount int64
	for rows.Next() {
		var lid, lsku, lamt, lts int64
		if err := rows.Scan(&lid, &lsku, &lamt, &lts); err != nil {
			rows.Close()
			handleErr(w, err)
			return
		}
		recentCount++
	}
	rows.Close()
	if err := rows.Err(); err != nil {
		handleErr(w, err)
		return
	}

	var skuPrice, skuStock, surgeBps int64
	if err := s.pool.QueryRow(ctx,
		`SELECT base_price_cents, stock, surge_bps FROM skus WHERE id = $1`,
		req.FeaturedSkuID,
	).Scan(&skuPrice, &skuStock, &surgeBps); err != nil {
		handleErr(w, err)
		return
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"account_id":        req.AccountID,
		"balance_cents":     balance,
		"daily_spent_cents": dailySpent,
		"kyc_tier":          kycTier,
		"recent_count":      recentCount,
		"sku_price_cents":   skuPrice,
		"sku_stock":         skuStock,
		"surge_bps":         surgeBps,
	})
}

// ============================================================================
// Scenario 2: analytics
// ============================================================================

func (s *server) handleTenantRecentEvents(w http.ResponseWriter, r *http.Request) {
	var req struct {
		TenantID    int64 `json:"tenant_id"`
		MinSeverity int64 `json:"min_severity"`
	}
	if err := decodeJSON(r, &req); err != nil {
		handleErr(w, err)
		return
	}
	if req.MinSeverity == 0 {
		req.MinSeverity = 2
	}

	ctx := r.Context()
	rows, err := s.pool.Query(ctx,
		`SELECT id, severity, event_type, created_at, SUBSTR(payload_json, 1, 64)
		 FROM audit_events WHERE tenant_id = $1 AND severity >= $2
		 ORDER BY created_at DESC LIMIT 20`,
		req.TenantID, req.MinSeverity,
	)
	if err != nil {
		handleErr(w, err)
		return
	}
	defer rows.Close()

	type evRow struct {
		ID        int64  `json:"id"`
		Severity  int64  `json:"severity"`
		EventType string `json:"event_type"`
		CreatedAt int64  `json:"created_at"`
		Excerpt   string `json:"excerpt"`
	}
	events := make([]evRow, 0, 20)
	for rows.Next() {
		var ev evRow
		if err := rows.Scan(&ev.ID, &ev.Severity, &ev.EventType, &ev.CreatedAt, &ev.Excerpt); err != nil {
			handleErr(w, err)
			return
		}
		events = append(events, ev)
	}
	if err := rows.Err(); err != nil {
		handleErr(w, err)
		return
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"tenant_id": req.TenantID,
		"count":     len(events),
		"events":    events,
	})
}

func (s *server) handleTenantBillingSummary(w http.ResponseWriter, r *http.Request) {
	var req struct {
		TenantID int64 `json:"tenant_id"`
	}
	if err := decodeJSON(r, &req); err != nil {
		handleErr(w, err)
		return
	}

	ctx := r.Context()
	rows, err := s.pool.Query(ctx,
		`SELECT i.id, i.status, i.issued_at, COUNT(l.id), COALESCE(SUM(l.amount_cents), 0), COALESCE(MAX(l.amount_cents), 0)
		 FROM invoices i
		 JOIN invoice_lines l ON l.invoice_id = i.id
		 WHERE i.tenant_id = $1
		 GROUP BY i.id, i.status, i.issued_at
		 ORDER BY i.id DESC
		 LIMIT 10`,
		req.TenantID,
	)
	if err != nil {
		handleErr(w, err)
		return
	}
	defer rows.Close()

	type invRow struct {
		ID           int64 `json:"id"`
		Status       int64 `json:"status"`
		IssuedAt     int64 `json:"issued_at"`
		LineCount    int64 `json:"line_count"`
		TotalCents   int64 `json:"total_cents"`
		MaxLineCents int64 `json:"max_line_cents"`
	}
	invs := make([]invRow, 0, 10)
	for rows.Next() {
		var rInv invRow
		if err := rows.Scan(&rInv.ID, &rInv.Status, &rInv.IssuedAt, &rInv.LineCount, &rInv.TotalCents, &rInv.MaxLineCents); err != nil {
			handleErr(w, err)
			return
		}
		invs = append(invs, rInv)
	}
	if err := rows.Err(); err != nil {
		handleErr(w, err)
		return
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"tenant_id":     req.TenantID,
		"invoice_count": len(invs),
		"invoices":      invs,
	})
}

func (s *server) handleFetchEventDetail(w http.ResponseWriter, r *http.Request) {
	var req struct {
		EventID int64 `json:"event_id"`
	}
	if err := decodeJSON(r, &req); err != nil {
		handleErr(w, err)
		return
	}

	var id, tenantID, severity, createdAt int64
	var eventType, payloadJSON string
	err := s.pool.QueryRow(r.Context(),
		`SELECT id, tenant_id, severity, event_type, created_at, payload_json FROM audit_events WHERE id = $1`,
		req.EventID,
	).Scan(&id, &tenantID, &severity, &eventType, &createdAt, &payloadJSON)
	if err != nil {
		handleErr(w, err)
		return
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"id":           id,
		"tenant_id":    tenantID,
		"severity":     severity,
		"event_type":   eventType,
		"created_at":   createdAt,
		"payload_len":  len(payloadJSON),
		"payload_json": payloadJSON,
	})
}

func (s *server) handleIngestEvent(w http.ResponseWriter, r *http.Request) {
	var req struct {
		TenantID    int64  `json:"tenant_id"`
		Severity    int64  `json:"severity"`
		EventType   string `json:"event_type"`
		PayloadJSON string `json:"payload_json"`
	}
	if err := decodeJSON(r, &req); err != nil {
		handleErr(w, err)
		return
	}
	if req.Severity == 0 {
		req.Severity = 2
	}

	ctx := r.Context()
	ts := nowMS()
	var eventCount int64
	err := s.withTx(ctx, func(tx pgx.Tx) error {
		if err := tx.QueryRow(ctx,
			`UPDATE tenants SET event_count = event_count + 1, last_seen_at = $1 WHERE id = $2 RETURNING event_count`,
			ts, req.TenantID,
		).Scan(&eventCount); err != nil {
			return err
		}
		_, err := tx.Exec(ctx,
			`INSERT INTO audit_events (tenant_id, severity, event_type, created_at, payload_json) VALUES ($1, $2, $3, $4, $5)`,
			req.TenantID, req.Severity, req.EventType, ts, req.PayloadJSON,
		)
		return err
	})
	if err != nil {
		handleErr(w, err)
		return
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"status":      "ingested",
		"tenant_id":   req.TenantID,
		"event_count": eventCount,
		"created_at":  ts,
	})
}

// ============================================================================
// Scenario 3: marketplace
// ============================================================================

func (s *server) handleGetListingFeed(w http.ResponseWriter, r *http.Request) {
	var req struct {
		ListingID int64 `json:"listing_id"`
	}
	if err := decodeJSON(r, &req); err != nil {
		handleErr(w, err)
		return
	}

	ctx := r.Context()
	var id, sellerID, curBid, bidCount, status int64
	if err := s.pool.QueryRow(ctx,
		`SELECT id, seller_id, current_bid_cents, bid_count, status FROM listings WHERE id = $1`,
		req.ListingID,
	).Scan(&id, &sellerID, &curBid, &bidCount, &status); err != nil {
		handleErr(w, err)
		return
	}

	rows, err := s.pool.Query(ctx,
		`SELECT id, user_id, amount_cents, created_at FROM bid_history WHERE listing_id = $1 ORDER BY id DESC LIMIT 10`,
		req.ListingID,
	)
	if err != nil {
		handleErr(w, err)
		return
	}
	defer rows.Close()

	type bidRow struct {
		ID          int64 `json:"id"`
		UserID      int64 `json:"user_id"`
		AmountCents int64 `json:"amount_cents"`
		CreatedAt   int64 `json:"created_at"`
	}
	bids := make([]bidRow, 0, 10)
	for rows.Next() {
		var b bidRow
		if err := rows.Scan(&b.ID, &b.UserID, &b.AmountCents, &b.CreatedAt); err != nil {
			handleErr(w, err)
			return
		}
		bids = append(bids, b)
	}
	if err := rows.Err(); err != nil {
		handleErr(w, err)
		return
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"listing_id":        id,
		"seller_id":         sellerID,
		"current_bid_cents": curBid,
		"bid_count":         bidCount,
		"status":            status,
		"recent_bids":       bids,
	})
}

func (s *server) handleGetUserActivity(w http.ResponseWriter, r *http.Request) {
	var req struct {
		UserID int64 `json:"user_id"`
	}
	if err := decodeJSON(r, &req); err != nil {
		handleErr(w, err)
		return
	}

	ctx := r.Context()
	var uid, balance, rating int64
	var handle string
	if err := s.pool.QueryRow(ctx,
		`SELECT id, handle, balance_cents, rating_bps FROM users WHERE id = $1`,
		req.UserID,
	).Scan(&uid, &handle, &balance, &rating); err != nil {
		handleErr(w, err)
		return
	}

	rows, err := s.pool.Query(ctx,
		`SELECT id, listing_id, amount_cents, created_at FROM bid_history WHERE user_id = $1 ORDER BY id DESC LIMIT 10`,
		req.UserID,
	)
	if err != nil {
		handleErr(w, err)
		return
	}
	var bidCount int64
	for rows.Next() {
		var bid, lid, amt, ts int64
		if err := rows.Scan(&bid, &lid, &amt, &ts); err != nil {
			rows.Close()
			handleErr(w, err)
			return
		}
		bidCount++
	}
	rows.Close()
	if err := rows.Err(); err != nil {
		handleErr(w, err)
		return
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"user_id":       uid,
		"handle":        handle,
		"balance_cents": balance,
		"rating_bps":    rating,
		"bid_count":     bidCount,
	})
}

func (s *server) handleBrowseCategory(w http.ResponseWriter, r *http.Request) {
	var req struct {
		CategoryID int64 `json:"category_id"`
	}
	if err := decodeJSON(r, &req); err != nil {
		handleErr(w, err)
		return
	}

	rows, err := s.pool.Query(r.Context(),
		`SELECT id, seller_id, current_bid_cents, bid_count, ends_at FROM listings WHERE category_id = $1 AND status = 1 LIMIT 15`,
		req.CategoryID,
	)
	if err != nil {
		handleErr(w, err)
		return
	}
	defer rows.Close()

	type lstRow struct {
		ID              int64 `json:"id"`
		SellerID        int64 `json:"seller_id"`
		CurrentBidCents int64 `json:"current_bid_cents"`
		BidCount        int64 `json:"bid_count"`
		EndsAt          int64 `json:"ends_at"`
	}
	out := make([]lstRow, 0, 15)
	for rows.Next() {
		var l lstRow
		if err := rows.Scan(&l.ID, &l.SellerID, &l.CurrentBidCents, &l.BidCount, &l.EndsAt); err != nil {
			handleErr(w, err)
			return
		}
		out = append(out, l)
	}
	if err := rows.Err(); err != nil {
		handleErr(w, err)
		return
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"category_id": req.CategoryID,
		"count":       len(out),
		"listings":    out,
	})
}

func (s *server) handlePlaceBid(w http.ResponseWriter, r *http.Request) {
	var req struct {
		ListingID    int64 `json:"listing_id"`
		UserID       int64 `json:"user_id"`
		BidIncrement int64 `json:"bid_increment"`
	}
	if err := decodeJSON(r, &req); err != nil {
		handleErr(w, err)
		return
	}
	if req.BidIncrement <= 0 {
		req.BidIncrement = 100
	}

	ctx := r.Context()
	var newBid int64
	err := s.withTx(ctx, func(tx pgx.Tx) error {
		var status, curBid int64
		if err := tx.QueryRow(ctx,
			`SELECT status, current_bid_cents FROM listings WHERE id = $1 FOR UPDATE`,
			req.ListingID,
		).Scan(&status, &curBid); err != nil {
			return err
		}
		if status != 1 {
			return &httpError{status: http.StatusConflict, msg: "listing inactive"}
		}
		newBid = curBid + req.BidIncrement

		var bal int64
		if err := tx.QueryRow(ctx, `SELECT balance_cents FROM users WHERE id = $1`, req.UserID).Scan(&bal); err != nil {
			return err
		}
		if bal < newBid {
			return &httpError{status: http.StatusBadRequest, msg: "insufficient balance"}
		}

		if _, err := tx.Exec(ctx,
			`UPDATE listings SET current_bid_cents = current_bid_cents + $1, bid_count = bid_count + 1 WHERE id = $2`,
			req.BidIncrement, req.ListingID,
		); err != nil {
			return err
		}
		_, err := tx.Exec(ctx,
			`INSERT INTO bid_history (listing_id, user_id, amount_cents, created_at, meta_json) VALUES ($1, $2, $3, $4, $5)`,
			req.ListingID, req.UserID, newBid, nowMS(), bidMetaJSON,
		)
		return err
	})
	if err != nil {
		handleErr(w, err)
		return
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"status":       "bid_placed",
		"listing_id":   req.ListingID,
		"user_id":      req.UserID,
		"amount_cents": newBid,
	})
}

func (s *server) handlePostMessage(w http.ResponseWriter, r *http.Request) {
	var req struct {
		RoomID   int64  `json:"room_id"`
		UserID   int64  `json:"user_id"`
		BodyJSON string `json:"body_json"`
	}
	if err := decodeJSON(r, &req); err != nil {
		handleErr(w, err)
		return
	}

	ctx := r.Context()
	ts := nowMS()
	err := s.withTx(ctx, func(tx pgx.Tx) error {
		tag, err := tx.Exec(ctx,
			`UPDATE rooms SET msg_count = msg_count + 1, last_msg_at = $1 WHERE id = $2`,
			ts, req.RoomID,
		)
		if err != nil {
			return err
		}
		if tag.RowsAffected() == 0 {
			return pgx.ErrNoRows
		}
		_, err = tx.Exec(ctx,
			`INSERT INTO messages (room_id, user_id, created_at, body_json) VALUES ($1, $2, $3, $4)`,
			req.RoomID, req.UserID, ts, req.BodyJSON,
		)
		return err
	})
	if err != nil {
		handleErr(w, err)
		return
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"status":     "posted",
		"room_id":    req.RoomID,
		"created_at": ts,
	})
}

func newMux(s *server) *http.ServeMux {
	mux := http.NewServeMux()
	mux.HandleFunc("GET /health", s.handleHealth)
	mux.HandleFunc("POST /flash_sale/execute_flash_order", s.handleFlashOrder)
	mux.HandleFunc("POST /flash_sale/settle_refund_or_restock", s.handleSettleRefund)
	mux.HandleFunc("POST /flash_sale/account_risk_snapshot", s.handleAccountRiskSnapshot)
	mux.HandleFunc("POST /analytics/tenant_recent_events", s.handleTenantRecentEvents)
	mux.HandleFunc("POST /analytics/tenant_billing_summary", s.handleTenantBillingSummary)
	mux.HandleFunc("POST /analytics/fetch_event_detail", s.handleFetchEventDetail)
	mux.HandleFunc("POST /analytics/ingest_event_and_rollup", s.handleIngestEvent)
	mux.HandleFunc("POST /marketplace/get_listing_feed", s.handleGetListingFeed)
	mux.HandleFunc("POST /marketplace/get_user_activity", s.handleGetUserActivity)
	mux.HandleFunc("POST /marketplace/browse_category", s.handleBrowseCategory)
	mux.HandleFunc("POST /marketplace/place_bid", s.handlePlaceBid)
	mux.HandleFunc("POST /marketplace/post_message", s.handlePostMessage)
	return mux
}

func main() {
	dbURL := envOrDefault("DATABASE_URL", defaultDatabaseURL)
	listenAddr := envOrDefault("LISTEN_ADDR", defaultListenAddr)

	cfg, err := pgxpool.ParseConfig(dbURL)
	if err != nil {
		log.Fatalf("parse DATABASE_URL: %v", err)
	}
	cfg.MaxConns = 128
	cfg.MinConns = 16
	cfg.ConnConfig.DefaultQueryExecMode = pgx.QueryExecModeCacheStatement

	ctx, stop := signal.NotifyContext(context.Background(), syscall.SIGINT, syscall.SIGTERM)
	defer stop()

	pool, err := pgxpool.NewWithConfig(ctx, cfg)
	if err != nil {
		log.Fatalf("create pgxpool: %v", err)
	}
	defer pool.Close()

	srv := &http.Server{
		Addr:              listenAddr,
		Handler:           newMux(&server{pool: pool}),
		ReadHeaderTimeout: 5 * time.Second,
		WriteTimeout:      30 * time.Second,
		IdleTimeout:       120 * time.Second,
	}

	go func() {
		<-ctx.Done()
		shutdownCtx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		_ = srv.Shutdown(shutdownCtx)
	}()

	log.Printf("listening on %s", listenAddr)
	if err := srv.ListenAndServe(); err != nil && !errors.Is(err, http.ErrServerClosed) {
		log.Fatalf("listen: %v", fmt.Errorf("%w", err))
	}
}
