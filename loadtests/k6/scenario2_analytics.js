import { check } from 'k6';
import { Trend } from 'k6/metrics';
import {
  buildSteadyOptions,
  createRng,
  executeOp,
  makePayload,
} from './lib/config.js';

export const options = buildSteadyOptions();

const mRecentLat = new Trend('op_tenant_recent_events_latency', true);
const mBillingLat = new Trend('op_tenant_billing_summary_latency', true);
const mDetailLat = new Trend('op_fetch_event_detail_latency', true);
const mIngestLat = new Trend('op_ingest_event_and_rollup_latency', true);

const NUM_TENANTS = 50000;
const NUM_EVENTS = 1800000;
const EVENT_TYPES = ['auth.login', 'billing.charge', 'api.rate_limit', 'config.update'];

let rng = null;

function getRng() {
  if (!rng) rng = createRng(202);
  return rng;
}

export function runIteration(recordMetrics) {
  const r = getRng();
  const pick = r.nextFloat();

  if (pick < 0.30) {
    // 30%: Multi-column index + Top-20 sort + 1.55 KB payload excerpt
    const tenantId = r.nextInt(1, NUM_TENANTS);
    const minSeverity = 2;
    const res = executeOp({
      scenario: 'analytics',
      op: 'tenant_recent_events',
      kind: 'read',
      argList: [tenantId, minSeverity],
      argObj: { tenant_id: tenantId, min_severity: minSeverity },
      plpgsqlSql: 'SELECT fn_tenant_recent_events($1, $2)',
      recordMetrics,
      opMetric: mRecentLat,
    });
    if (recordMetrics) {
      check(res, { 'tenant_recent_events ok': (x) => x.ok });
    }
    return res;
  } else if (pick < 0.55) {
    // 25%: Multi-table JOIN + GROUP BY SUM/COUNT/MAX Top-10
    const tenantId = r.nextInt(1, NUM_TENANTS);
    const res = executeOp({
      scenario: 'analytics',
      op: 'tenant_billing_summary',
      kind: 'read',
      argList: [tenantId],
      argObj: { tenant_id: tenantId },
      plpgsqlSql: 'SELECT fn_tenant_billing_summary($1)',
      recordMetrics,
      opMetric: mBillingLat,
    });
    if (recordMetrics) {
      check(res, { 'tenant_billing_summary ok': (x) => x.ok });
    }
    return res;
  } else if (pick < 0.80) {
    // 25%: 100% uniform random point fetch of wide ~1.56 KB cold row
    const eventId = r.nextInt(1, NUM_EVENTS);
    const res = executeOp({
      scenario: 'analytics',
      op: 'fetch_event_detail',
      kind: 'read',
      argList: [eventId],
      argObj: { event_id: eventId },
      plpgsqlSql: 'SELECT fn_fetch_event_detail($1)',
      recordMetrics,
      opMetric: mDetailLat,
    });
    if (recordMetrics) {
      check(res, { 'fetch_event_detail ok': (x) => x.ok });
    }
    return res;
  } else {
    // 20%: Disjoint parallel writes (tenant update + 1.5 KB wide event insert)
    const tenantId = r.nextInt(1, NUM_TENANTS);
    const severity = r.nextInt(1, 5);
    const eventType = EVENT_TYPES[r.nextInt(0, EVENT_TYPES.length - 1)];
    const payloadJson = makePayload(r, 'ing', 1480);
    const res = executeOp({
      scenario: 'analytics',
      op: 'ingest_event_and_rollup',
      kind: 'write',
      argList: [tenantId, severity, eventType, payloadJson],
      argObj: {
        tenant_id: tenantId,
        severity,
        event_type: eventType,
        payload_json: payloadJson,
      },
      plpgsqlSql: 'SELECT fn_ingest_event_and_rollup($1, $2, $3, $4)',
      recordMetrics,
      opMetric: mIngestLat,
    });
    if (recordMetrics) {
      check(res, { 'ingest_event ok': (x) => x.ok });
    }
    return res;
  }
}

export function runWarmup() {
  runIteration(false);
}

export function runSteady() {
  runIteration(true);
}
