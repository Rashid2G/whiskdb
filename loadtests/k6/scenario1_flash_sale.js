import { check } from 'k6';
import { Trend } from 'k6/metrics';
import {
  buildSteadyOptions,
  createRng,
  createZipfSampler,
  executeOp,
} from './lib/config.js';

export const options = buildSteadyOptions();

const mOrderLat = new Trend('op_execute_flash_order_latency', true);
const mSettleLat = new Trend('op_settle_refund_or_restock_latency', true);
const mRiskLat = new Trend('op_account_risk_snapshot_latency', true);

const NUM_ACCOUNTS = 1400000;
const NUM_SKUS = 100000;
const NUM_PROMOS = 5000;

const zipfSku = createZipfSampler(NUM_SKUS, 1.05);
const zipfPromo = createZipfSampler(NUM_PROMOS, 1.05);
let rng = null;

function getRng() {
  if (!rng) rng = createRng(101);
  return rng;
}

export function runIteration(recordMetrics) {
  const r = getRng();
  const pick = r.nextFloat();

  if (pick < 0.65) {
    // 65%: Hot flash-sale checkout order (lock-heavy multi-table tx)
    const accountId = r.nextInt(1, NUM_ACCOUNTS);
    const skuId = zipfSku(r);
    const promoId = r.nextFloat() < 0.7 ? zipfPromo(r) : 0;
    const qty = r.nextInt(1, 2);
    const res = executeOp({
      scenario: 'flash_sale',
      op: 'execute_flash_order',
      kind: 'write',
      argList: [accountId, skuId, promoId, qty],
      argObj: { account_id: accountId, sku_id: skuId, promo_id: promoId, qty },
      plpgsqlSql: 'SELECT fn_execute_flash_order($1, $2, $3, $4)',
      recordMetrics,
      opMetric: mOrderLat,
    });
    if (recordMetrics) {
      check(res, { 'flash_order ok': (x) => x.ok });
    }
    return res;
  } else if (pick < 0.80) {
    // 15%: Refund / restock settlement keeping hot SKUs stocked
    const accountId = r.nextInt(1, NUM_ACCOUNTS);
    const skuId = zipfSku(r);
    const qty = 8;
    const refundCents = 20000;
    const res = executeOp({
      scenario: 'flash_sale',
      op: 'settle_refund_or_restock',
      kind: 'write',
      argList: [accountId, skuId, qty, refundCents],
      argObj: { account_id: accountId, sku_id: skuId, qty, refund_cents: refundCents },
      plpgsqlSql: 'SELECT fn_settle_refund_or_restock($1, $2, $3, $4)',
      recordMetrics,
      opMetric: mSettleLat,
    });
    if (recordMetrics) {
      check(res, { 'flash_settle ok': (x) => x.ok });
    }
    return res;
  } else {
    // 20%: Cold-account + hot-SKU risk snapshot read
    const accountId = r.nextInt(1, NUM_ACCOUNTS);
    const featuredSkuId = zipfSku(r);
    const res = executeOp({
      scenario: 'flash_sale',
      op: 'account_risk_snapshot',
      kind: 'read',
      argList: [accountId, featuredSkuId],
      argObj: { account_id: accountId, featured_sku_id: featuredSkuId },
      plpgsqlSql: 'SELECT fn_account_risk_snapshot($1, $2)',
      recordMetrics,
      opMetric: mRiskLat,
    });
    if (recordMetrics) {
      check(res, { 'flash_risk ok': (x) => x.ok });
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
