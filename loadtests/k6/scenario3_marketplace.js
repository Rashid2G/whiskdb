import { check } from 'k6';
import { Trend } from 'k6/metrics';
import {
  buildSteadyOptions,
  createRng,
  executeOp,
  makePayload,
  samplePareto,
} from './lib/config.js';

export const options = buildSteadyOptions();

const mListingLat = new Trend('op_get_listing_feed_latency', true);
const mUserLat = new Trend('op_get_user_activity_latency', true);
const mBrowseLat = new Trend('op_browse_category_latency', true);
const mBidLat = new Trend('op_place_bid_latency', true);
const mMsgLat = new Trend('op_post_message_latency', true);

const NUM_USERS = 1000000;
const NUM_LISTINGS = 250000;
const NUM_CATEGORIES = 200;
const NUM_ROOMS = 10000;

let rng = null;

function getRng() {
  if (!rng) rng = createRng(303);
  return rng;
}

export function runIteration(recordMetrics) {
  const r = getRng();
  const pick = r.nextFloat();

  if (pick < 0.30) {
    // 30%: Listing detail + recent 10 bids (70/30 Pareto active/cold)
    const listingId = samplePareto(r, NUM_LISTINGS);
    const res = executeOp({
      scenario: 'marketplace',
      op: 'get_listing_feed',
      kind: 'read',
      argList: [listingId],
      argObj: { listing_id: listingId },
      plpgsqlSql: 'SELECT fn_get_listing_feed($1)',
      recordMetrics,
      opMetric: mListingLat,
    });
    if (recordMetrics) {
      check(res, { 'get_listing_feed ok': (x) => x.ok });
    }
    return res;
  } else if (pick < 0.50) {
    // 20%: User profile + recent bid count (70/30 Pareto)
    const userId = samplePareto(r, NUM_USERS);
    const res = executeOp({
      scenario: 'marketplace',
      op: 'get_user_activity',
      kind: 'read',
      argList: [userId],
      argObj: { user_id: userId },
      plpgsqlSql: 'SELECT fn_get_user_activity($1)',
      recordMetrics,
      opMetric: mUserLat,
    });
    if (recordMetrics) {
      check(res, { 'get_user_activity ok': (x) => x.ok });
    }
    return res;
  } else if (pick < 0.65) {
    // 15%: Category feed scan
    const categoryId = r.nextInt(1, NUM_CATEGORIES);
    const res = executeOp({
      scenario: 'marketplace',
      op: 'browse_category',
      kind: 'read',
      argList: [categoryId],
      argObj: { category_id: categoryId },
      plpgsqlSql: 'SELECT fn_browse_category($1)',
      recordMetrics,
      opMetric: mBrowseLat,
    });
    if (recordMetrics) {
      check(res, { 'browse_category ok': (x) => x.ok });
    }
    return res;
  } else if (pick < 0.85) {
    // 20%: Atomic bid placement (read/update listing + verify user + insert bid)
    const listingId = samplePareto(r, NUM_LISTINGS);
    const userId = samplePareto(r, NUM_USERS);
    const bidIncrement = 100;
    const res = executeOp({
      scenario: 'marketplace',
      op: 'place_bid',
      kind: 'write',
      argList: [listingId, userId, bidIncrement],
      argObj: { listing_id: listingId, user_id: userId, bid_increment: bidIncrement },
      plpgsqlSql: 'SELECT fn_place_bid($1, $2, $3)',
      recordMetrics,
      opMetric: mBidLat,
    });
    if (recordMetrics) {
      check(res, { 'place_bid ok': (x) => x.ok });
    }
    return res;
  } else {
    // 15%: Room message post (update room + insert ~530B message)
    const roomId = samplePareto(r, NUM_ROOMS);
    const userId = samplePareto(r, NUM_USERS);
    const bodyJson = makePayload(r, 'msg', 510);
    const res = executeOp({
      scenario: 'marketplace',
      op: 'post_message',
      kind: 'write',
      argList: [roomId, userId, bodyJson],
      argObj: { room_id: roomId, user_id: userId, body_json: bodyJson },
      plpgsqlSql: 'SELECT fn_post_message($1, $2, $3)',
      recordMetrics,
      opMetric: mMsgLat,
    });
    if (recordMetrics) {
      check(res, { 'post_message ok': (x) => x.ok });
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
