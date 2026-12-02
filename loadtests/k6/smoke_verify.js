import { check, fail } from 'k6';
import {
  ENGINE,
  SCENARIO,
  createRng,
  executeOp,
  makePayload,
} from './lib/config.js';

export const options = {
  vus: 1,
  iterations: 1,
  thresholds: {
    checks: ['rate==1.0'],
  },
};

function parseAndCheck(opName, res, expectKeys) {
  if (!res.ok) {
    fail(`[smoke] ${ENGINE}/${SCENARIO}/${opName} failed: ${res.error}`);
  }
  if (ENGINE === 'spacetimedb' && !res.text) {
    // SpacetimeDB reducers return OkEmpty (empty string)
    return;
  }
  let parsed = null;
  try {
    parsed = JSON.parse(res.text);
  } catch (e) {
    fail(`[smoke] ${ENGINE}/${SCENARIO}/${opName} invalid JSON "${res.text.slice(0, 160)}": ${e}`);
  }
  for (const key of expectKeys) {
    if (parsed[key] === undefined || parsed[key] === null) {
      fail(`[smoke] ${ENGINE}/${SCENARIO}/${opName} missing key "${key}" in ${res.text.slice(0, 200)}`);
    }
  }
}

export default function () {
  const rng = createRng(999);

  if (SCENARIO === 'flash_sale') {
    const r1 = executeOp({
      scenario: 'flash_sale',
      op: 'execute_flash_order',
      kind: 'write',
      argList: [1, 1, 1, 1],
      argObj: { account_id: 1, sku_id: 1, promo_id: 1, qty: 1 },
      plpgsqlSql: 'SELECT fn_execute_flash_order($1, $2, $3, $4)',
      recordMetrics: false,
    });
    parseAndCheck('execute_flash_order', r1, ['status', 'final_cents', 'remaining_stock']);

    const r2 = executeOp({
      scenario: 'flash_sale',
      op: 'settle_refund_or_restock',
      kind: 'write',
      argList: [1, 1, 1, 1000],
      argObj: { account_id: 1, sku_id: 1, qty: 1, refund_cents: 1000 },
      plpgsqlSql: 'SELECT fn_settle_refund_or_restock($1, $2, $3, $4)',
      recordMetrics: false,
    });
    parseAndCheck('settle_refund_or_restock', r2, ['status', 'new_stock']);

    const r3 = executeOp({
      scenario: 'flash_sale',
      op: 'account_risk_snapshot',
      kind: 'read',
      argList: [1, 1],
      argObj: { account_id: 1, featured_sku_id: 1 },
      plpgsqlSql: 'SELECT fn_account_risk_snapshot($1, $2)',
      recordMetrics: false,
    });
    parseAndCheck('account_risk_snapshot', r3, ['account_id', 'balance_cents', 'recent_count']);
  } else if (SCENARIO === 'analytics') {
    const r1 = executeOp({
      scenario: 'analytics',
      op: 'tenant_recent_events',
      kind: 'read',
      argList: [1, 2],
      argObj: { tenant_id: 1, min_severity: 2 },
      plpgsqlSql: 'SELECT fn_tenant_recent_events($1, $2)',
      recordMetrics: false,
    });
    parseAndCheck('tenant_recent_events', r1, ['tenant_id', 'count', 'events']);
    const p1 = JSON.parse(r1.text);
    check(p1, { 'tenant_recent_events non-empty': (x) => x.count > 0 && Array.isArray(x.events) });

    const r2 = executeOp({
      scenario: 'analytics',
      op: 'tenant_billing_summary',
      kind: 'read',
      argList: [1],
      argObj: { tenant_id: 1 },
      plpgsqlSql: 'SELECT fn_tenant_billing_summary($1)',
      recordMetrics: false,
    });
    parseAndCheck('tenant_billing_summary', r2, ['tenant_id', 'invoice_count', 'invoices']);
    const p2 = JSON.parse(r2.text);
    check(p2, { 'tenant_billing_summary non-empty': (x) => x.invoice_count > 0 && x.invoices[0].total_cents > 0 });

    const r3 = executeOp({
      scenario: 'analytics',
      op: 'fetch_event_detail',
      kind: 'read',
      argList: [1],
      argObj: { event_id: 1 },
      plpgsqlSql: 'SELECT fn_fetch_event_detail($1)',
      recordMetrics: false,
    });
    parseAndCheck('fetch_event_detail', r3, ['id', 'tenant_id', 'payload_len', 'payload_json']);

    const payload = makePayload(rng, 'smoke', 1400);
    const r4 = executeOp({
      scenario: 'analytics',
      op: 'ingest_event_and_rollup',
      kind: 'write',
      argList: [1, 3, 'auth.login', payload],
      argObj: { tenant_id: 1, severity: 3, event_type: 'auth.login', payload_json: payload },
      plpgsqlSql: 'SELECT fn_ingest_event_and_rollup($1, $2, $3, $4)',
      recordMetrics: false,
    });
    parseAndCheck('ingest_event_and_rollup', r4, ['status', 'tenant_id']);
  } else if (SCENARIO === 'marketplace') {
    const r1 = executeOp({
      scenario: 'marketplace',
      op: 'get_listing_feed',
      kind: 'read',
      argList: [1],
      argObj: { listing_id: 1 },
      plpgsqlSql: 'SELECT fn_get_listing_feed($1)',
      recordMetrics: false,
    });
    parseAndCheck('get_listing_feed', r1, ['listing_id', 'recent_bids']);

    const r2 = executeOp({
      scenario: 'marketplace',
      op: 'get_user_activity',
      kind: 'read',
      argList: [1],
      argObj: { user_id: 1 },
      plpgsqlSql: 'SELECT fn_get_user_activity($1)',
      recordMetrics: false,
    });
    parseAndCheck('get_user_activity', r2, ['user_id', 'handle', 'bid_count']);

    const r3 = executeOp({
      scenario: 'marketplace',
      op: 'browse_category',
      kind: 'read',
      argList: [1],
      argObj: { category_id: 1 },
      plpgsqlSql: 'SELECT fn_browse_category($1)',
      recordMetrics: false,
    });
    parseAndCheck('browse_category', r3, ['category_id', 'count', 'listings']);
    const p3 = JSON.parse(r3.text);
    check(p3, { 'browse_category non-empty': (x) => x.count > 0 });

    const r4 = executeOp({
      scenario: 'marketplace',
      op: 'place_bid',
      kind: 'write',
      argList: [1, 1, 100],
      argObj: { listing_id: 1, user_id: 1, bid_increment: 100 },
      plpgsqlSql: 'SELECT fn_place_bid($1, $2, $3)',
      recordMetrics: false,
    });
    parseAndCheck('place_bid', r4, ['status', 'amount_cents']);

    const msgPayload = makePayload(rng, 'smoke_msg', 500);
    const r5 = executeOp({
      scenario: 'marketplace',
      op: 'post_message',
      kind: 'write',
      argList: [1, 1, msgPayload],
      argObj: { room_id: 1, user_id: 1, body_json: msgPayload },
      plpgsqlSql: 'SELECT fn_post_message($1, $2, $3)',
      recordMetrics: false,
    });
    parseAndCheck('post_message', r5, ['status', 'room_id']);
  } else {
    fail(`Unknown SCENARIO=${SCENARIO}`);
  }
}
