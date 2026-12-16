import fs from "node:fs";
import path from "node:path";
import pg from "pg";
import {
  PushEventType,
  WbinWriter,
  WhiskClient,
  decodeRows,
} from "../../clients/ts/whiskdb_client.ts";

const { Client: PgClient } = pg;

function parseArgs(argv) {
  const args = {};
  for (let i = 2; i < argv.length; i++) {
    const key = argv[i];
    if (!key.startsWith("--")) continue;
    const name = key.slice(2);
    const next = argv[i + 1];
    if (next === undefined || next.startsWith("--")) {
      args[name] = "true";
    } else {
      args[name] = next;
      i++;
    }
  }
  return args;
}

function nowUs() {
  return Number(process.hrtime.bigint() / 1000n);
}

function computeStats(samples) {
  if (samples.length === 0) {
    return { mean: 0, p50: 0, p95: 0, p99: 0, min: 0, max: 0 };
  }
  const sorted = samples.slice().sort((a, b) => a - b);
  let sum = 0;
  for (let i = 0; i < sorted.length; i++) sum += sorted[i];
  const pct = (p) => {
    const idx = Math.min(
      sorted.length - 1,
      Math.max(0, Math.ceil((p / 100) * sorted.length) - 1),
    );
    return Number(sorted[idx].toFixed(4));
  };
  return {
    mean: Number((sum / sorted.length).toFixed(4)),
    p50: pct(50),
    p95: pct(95),
    p99: pct(99),
    min: Number(sorted[0].toFixed(4)),
    max: Number(sorted[sorted.length - 1].toFixed(4)),
  };
}

function computeStatsShort(samples) {
  const s = computeStats(samples);
  return { mean: s.mean, p50: s.p50, p95: s.p95, p99: s.p99 };
}

function sleep(ms) {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

// ---------------------------------------------------------------------------
// Minimal SpacetimeDB v1.json.spacetimedb WebSocket Client
// ---------------------------------------------------------------------------

class SpacetimeClient {
  constructor(host, port, db) {
    this.url = `ws://${host}:${port}/v1/database/${db}/subscribe`;
    this.ws = null;
    this.nextReqId = 1;
    this.pendingReducers = new Map();
    this.pendingSubscribes = new Map();
    this.onTransactionUpdate = null;
  }

  connect() {
    return new Promise((resolve, reject) => {
      let settled = false;
      const ws = new WebSocket(this.url, "v1.json.spacetimedb");
      this.ws = ws;

      ws.onerror = () => {
        if (!settled) {
          settled = true;
          reject(new Error(`SpacetimeDB WS failed to connect to ${this.url}`));
        }
      };

      ws.onclose = () => {
        const err = new Error("SpacetimeDB WS closed");
        if (!settled) {
          settled = true;
          reject(err);
        }
        for (const [, p] of this.pendingReducers) p.reject(err);
        for (const [, p] of this.pendingSubscribes) p.reject(err);
        this.pendingReducers.clear();
        this.pendingSubscribes.clear();
      };

      ws.onmessage = (ev) => {
        let msg;
        try {
          msg = JSON.parse(typeof ev.data === "string" ? ev.data : ev.data.toString());
        } catch {
          return;
        }

        if (msg.IdentityToken) {
          if (!settled) {
            settled = true;
            resolve();
          }
          return;
        }

        if (msg.InitialSubscription) {
          const reqId = msg.InitialSubscription.request_id;
          const sub = this.pendingSubscribes.get(reqId);
          if (sub) {
            this.pendingSubscribes.delete(reqId);
            sub.resolve(msg.InitialSubscription);
          }
          return;
        }

        if (msg.SubscribeApplied) {
          const reqId = msg.SubscribeApplied.request_id;
          const sub = this.pendingSubscribes.get(reqId);
          if (sub) {
            this.pendingSubscribes.delete(reqId);
            sub.resolve(msg.SubscribeApplied);
          }
          return;
        }

        if (msg.TransactionUpdate) {
          const tu = msg.TransactionUpdate;
          const reqId = tu.reducer_call?.request_id;
          if (reqId !== undefined && this.pendingReducers.has(reqId)) {
            const p = this.pendingReducers.get(reqId);
            this.pendingReducers.delete(reqId);
            if (tu.status?.Failed) {
              p.reject(new Error(`Reducer failed: ${tu.status.Failed}`));
            } else if (tu.status?.OutOfEnergy) {
              p.reject(new Error("Reducer out of energy"));
            } else {
              p.resolve(tu);
            }
          }
          if (this.onTransactionUpdate && tu.status?.Committed) {
            this.onTransactionUpdate(tu.status.Committed);
          }
          return;
        }

        if (msg.TransactionUpdateLight) {
          const tul = msg.TransactionUpdateLight;
          const reqId = tul.request_id;
          if (reqId !== undefined && this.pendingReducers.has(reqId)) {
            const p = this.pendingReducers.get(reqId);
            this.pendingReducers.delete(reqId);
            p.resolve(tul);
          }
          if (this.onTransactionUpdate && tul.update) {
            this.onTransactionUpdate(tul.update);
          }
        }
      };
    });
  }

  subscribe(queryString) {
    const reqId = this.nextReqId++;
    return new Promise((resolve, reject) => {
      this.pendingSubscribes.set(reqId, { resolve, reject });
      this.ws.send(
        JSON.stringify({
          Subscribe: {
            query_strings: [queryString],
            request_id: reqId,
          },
        }),
      );
    });
  }

  callReducer(reducer, args) {
    const reqId = this.nextReqId++;
    return new Promise((resolve, reject) => {
      this.pendingReducers.set(reqId, { resolve, reject });
      this.ws.send(
        JSON.stringify({
          CallReducer: {
            reducer,
            args: JSON.stringify(args),
            request_id: reqId,
            flags: 0,
          },
        }),
      );
    });
  }

  close() {
    try {
      this.ws?.close();
    } catch {
      /* ignore */
    }
  }
}

function parseSpacetimeRow(raw) {
  return typeof raw === "string" ? JSON.parse(raw) : raw;
}

// ---------------------------------------------------------------------------
// PostgreSQL Helpers
// ---------------------------------------------------------------------------

async function createPgClient(host, port, database, user, password) {
  const client = new PgClient({
    host,
    port,
    database,
    user,
    password,
  });
  await client.connect();
  return client;
}

async function runPg2TierTickPhysics(client, dt, width, height) {
  await client.query("BEGIN");
  const res = await client.query(
    "SELECT id, x, y, vx, vy, r FROM balls ORDER BY id FOR UPDATE",
  );
  const rows = res.rows;
  const n = rows.length;
  if (n === 0) {
    await client.query("COMMIT");
    return 0;
  }

  const ids = new Array(n);
  const xs = new Float32Array(n);
  const ys = new Float32Array(n);
  const vxs = new Float32Array(n);
  const vys = new Float32Array(n);
  const rs = new Float32Array(n);

  for (let i = 0; i < n; i++) {
    const row = rows[i];
    ids[i] = row.id;
    xs[i] = Math.fround(row.x + row.vx * dt);
    ys[i] = Math.fround(row.y + row.vy * dt);
    vxs[i] = row.vx;
    vys[i] = row.vy;
    rs[i] = row.r;

    if (xs[i] - rs[i] < 0) {
      xs[i] = rs[i];
      vxs[i] = -vxs[i];
    } else if (xs[i] + rs[i] > width) {
      xs[i] = width - rs[i];
      vxs[i] = -vxs[i];
    }

    if (ys[i] - rs[i] < 0) {
      ys[i] = rs[i];
      vys[i] = -vys[i];
    } else if (ys[i] + rs[i] > height) {
      ys[i] = height - rs[i];
      vys[i] = -vys[i];
    }
  }

  for (let i = 0; i < n; i++) {
    for (let j = i + 1; j < n; j++) {
      const dx = xs[i] - xs[j];
      const dy = ys[i] - ys[j];
      const rsum = rs[i] + rs[j];
      if (dx * dx + dy * dy < rsum * rsum) {
        const tvx = vxs[i];
        const tvy = vys[i];
        vxs[i] = vxs[j];
        vys[i] = vys[j];
        vxs[j] = tvx;
        vys[j] = tvy;
      }
    }
  }

  await client.query(
    `UPDATE balls AS b
     SET x = u.x, y = u.y, vx = u.vx, vy = u.vy
     FROM unnest($1::bigint[], $2::real[], $3::real[], $4::real[], $5::real[]) AS u(id, x, y, vx, vy)
     WHERE b.id = u.id`,
    [ids, Array.from(xs), Array.from(ys), Array.from(vxs), Array.from(vys)],
  );
  await client.query("SELECT pg_notify('balls_tick', $1)", [
    `${n}:${nowUs()}`,
  ]);
  await client.query("COMMIT");
  return n;
}

async function runPg2TierBidAuto(client, itemId, bidderId, increment, sentUs) {
  await client.query("BEGIN");
  const sel = await client.query(
    "SELECT current_bid FROM auction_items WHERE id = $1 FOR UPDATE",
    [itemId],
  );
  if (sel.rows.length === 0) {
    await client.query("ROLLBACK");
    throw new Error(`item ${itemId} not found`);
  }
  const newBid = BigInt(sel.rows[0].current_bid) + BigInt(increment);
  await client.query(
    `UPDATE auction_items
     SET current_bid = $2, highest_bidder = $3, bid_count = bid_count + 1, updated_at_us = $4
     WHERE id = $1`,
    [itemId, newBid.toString(), bidderId, sentUs],
  );
  await client.query("SELECT pg_notify('auction_bids', $1)", [
    `${itemId}:${newBid}:${sentUs}`,
  ]);
  await client.query("COMMIT");
}

// ---------------------------------------------------------------------------
// Scenario: balls
// ---------------------------------------------------------------------------

async function runBallsScenario(opts) {
  const {
    engine,
    host,
    port,
    durability,
    balls,
    subscribers: numSubscribers,
    ticks,
    warmup,
    db,
    pgUser,
    pgPassword,
    whiskModule,
  } = opts;

  const tickLatenciesMs = [];
  const fanoutDeliveryMs = [];
  let subscriberEventsReceived = 0;

  // Per-tick barrier so we correlate every subscriber's delta to the tick cleanly
  let tickActive = false;
  let tickStartMs = 0;
  let tickPending = 0;
  let tickResolve = null;

  const onSubscriberDelta = () => {
    if (!tickActive) return;
    const elapsedMs = performance.now() - tickStartMs;
    fanoutDeliveryMs.push(elapsedMs);
    subscriberEventsReceived++;
    tickPending--;
    if (tickPending <= 0 && tickResolve) {
      const r = tickResolve;
      tickResolve = null;
      r();
    }
  };

  const subs = [];
  let driver = null;

  try {
    if (engine === "whiskdb") {
      driver = new WhiskClient();
      await driver.connect(`ws://${host}:${port}`);

      const schemas = await driver.listSchema();
      const existing = schemas.find((s) => s.name === "balls");
      if (existing) {
        await driver.tableClear(existing.id);
      }

      const spawnArgs = new WbinWriter(4).writeU32(balls).finish();
      await driver.callWhisk(whiskModule, "spawn_balls", spawnArgs);

      for (let i = 0; i < numSubscribers; i++) {
        const sub = new WhiskClient();
        await sub.connect(`ws://${host}:${port}`);
        await sub.subscribe(
          "balls",
          (ev) => {
            if (ev.eventType === PushEventType.TableDelta) {
              onSubscriberDelta();
            }
          },
          false,
        );
        subs.push(sub);
      }
    } else if (engine === "spacetimedb") {
      driver = new SpacetimeClient(host, port, db);
      await driver.connect();
      await driver.callReducer("clear_balls", []);
      await driver.callReducer("spawn_balls", [balls]);

      for (let i = 0; i < numSubscribers; i++) {
        const sub = new SpacetimeClient(host, port, db);
        await sub.connect();
        sub.onTransactionUpdate = (committed) => {
          const tables = committed?.tables ?? [];
          if (tables.some((t) => t.table_name === "ball")) {
            onSubscriberDelta();
          }
        };
        await sub.subscribe("SELECT * FROM ball");
        subs.push(sub);
      }
    } else if (engine === "pgsql_plpgsql" || engine === "pgsql_2tier") {
      driver = await createPgClient(host, port, db, pgUser, pgPassword);
      await driver.query("SELECT clear_balls()");
      await driver.query("SELECT spawn_balls($1)", [balls]);

      for (let i = 0; i < numSubscribers; i++) {
        const sub = await createPgClient(host, port, db, pgUser, pgPassword);
        sub.on("notification", (msg) => {
          if (msg.channel === "balls_tick") {
            onSubscriberDelta();
          }
        });
        await sub.query("LISTEN balls_tick");
        subs.push(sub);
      }
    } else {
      throw new Error(`Unsupported engine: ${engine}`);
    }

    const runOneTick = async () => {
      if (engine === "whiskdb") {
        const args = new WbinWriter(12)
          .writeF32(0.016)
          .writeF32(800.0)
          .writeF32(600.0)
          .finish();
        await driver.callWhisk(whiskModule, "tick_physics", args);
      } else if (engine === "spacetimedb") {
        await driver.callReducer("tick_physics", [0.016, 800.0, 600.0]);
      } else if (engine === "pgsql_plpgsql") {
        await driver.query("SELECT tick_physics($1, $2, $3)", [0.016, 800.0, 600.0]);
      } else if (engine === "pgsql_2tier") {
        await runPg2TierTickPhysics(driver, 0.016, 800.0, 600.0);
      }
    };

    // Warmup
    for (let w = 0; w < warmup; w++) {
      await runOneTick();
    }
    await sleep(50);

    // Measured ticks
    for (let t = 0; t < ticks; t++) {
      let fanoutPromise = null;
      if (numSubscribers > 0) {
        tickPending = numSubscribers;
        tickActive = true;
        fanoutPromise = new Promise((resolve) => {
          tickResolve = resolve;
          setTimeout(() => {
            if (tickResolve === resolve) {
              tickResolve = null;
              resolve();
            }
          }, 2000);
        });
      }

      tickStartMs = performance.now();
      await runOneTick();
      const tickEndMs = performance.now();
      tickLatenciesMs.push(tickEndMs - tickStartMs);

      if (fanoutPromise) {
        await fanoutPromise;
        tickActive = false;
      }
    }
  } finally {
    for (const s of subs) {
      if (s instanceof PgClient) await s.end().catch(() => {});
      else s.close();
    }
    if (driver) {
      if (driver instanceof PgClient) await driver.end().catch(() => {});
      else driver.close();
    }
  }

  const tickStats = computeStats(tickLatenciesMs);
  const fanoutStats = computeStatsShort(fanoutDeliveryMs);
  const maxHz = tickStats.mean > 0 ? Number((1000 / tickStats.mean).toFixed(2)) : 0;

  return {
    engine,
    scenario: "balls",
    durability,
    params: { balls, subscribers: numSubscribers, ticks, warmup },
    tick_latency_ms: tickStats,
    max_hz: maxHz,
    meets_60hz: tickStats.p95 < 16.67,
    fanout_delivery_ms: fanoutStats,
    subscriber_events_received: subscriberEventsReceived,
  };
}

// ---------------------------------------------------------------------------
// Scenario: auction
// ---------------------------------------------------------------------------

async function runAuctionScenario(opts) {
  const {
    engine,
    host,
    port,
    durability,
    items,
    subscribers: numSubscribers,
    bidders: numBidders,
    duration,
    warmup,
    skew,
    db,
    pgUser,
    pgPassword,
    whiskModule,
  } = opts;

  const bidLatenciesMs = [];
  const fanoutPushLatenciesMs = [];
  let totalBids = 0;
  let errors = 0;
  let fanoutEventsReceived = 0;

  let measuring = false;
  let measureStartUs = 0;
  let actualDurationSec = duration;

  const subs = [];
  const workers = [];
  let admin = null;

  const recordPushLatency = (sentUs) => {
    if (!measuring) return;
    if (!Number.isFinite(sentUs) || sentUs < measureStartUs) return;
    const recvUs = nowUs();
    const latMs = (recvUs - sentUs) / 1000;
    if (latMs >= 0) {
      fanoutPushLatenciesMs.push(latMs);
      fanoutEventsReceived++;
    }
  };

  try {
    if (engine === "whiskdb") {
      admin = new WhiskClient();
      await admin.connect(`ws://${host}:${port}`);

      const initArgs = new WbinWriter(12)
        .writeU32(items)
        .writeU64(100n)
        .finish();
      await admin.callWhisk(whiskModule, "init_auction", initArgs);

      const schemas = await admin.listSchema();
      const auctionSchema = schemas.find((s) => s.name === "auction_items");
      if (!auctionSchema) {
        throw new Error("WhiskDB table 'auction_items' not found after init_auction");
      }

      for (let i = 0; i < numSubscribers; i++) {
        const sub = new WhiskClient();
        await sub.connect(`ws://${host}:${port}`);
        await sub.subscribe(
          "auction_items",
          (ev) => {
            if (!measuring || ev.eventType !== PushEventType.TableDelta) return;
            if (ev.insertedCount > 0) {
              const rows = decodeRows(auctionSchema, ev.insertedCount, ev.insertedRows);
              for (const row of rows) {
                recordPushLatency(Number(row.updated_at_us));
              }
            }
          },
          false,
        );
        subs.push(sub);
      }

      for (let b = 0; b < numBidders; b++) {
        const w = new WhiskClient();
        await w.connect(`ws://${host}:${port}`);
        workers.push(w);
      }
    } else if (engine === "spacetimedb") {
      admin = new SpacetimeClient(host, port, db);
      await admin.connect();
      await admin.callReducer("init_auction", [items, 100]);

      for (let i = 0; i < numSubscribers; i++) {
        const sub = new SpacetimeClient(host, port, db);
        await sub.connect();
        sub.onTransactionUpdate = (committed) => {
          if (!measuring) return;
          const tables = committed?.tables ?? [];
          for (const t of tables) {
            if (t.table_name !== "auction_item") continue;
            for (const upd of t.updates ?? []) {
              for (const raw of upd.inserts ?? []) {
                const row = parseSpacetimeRow(raw);
                const ts = Array.isArray(row) ? Number(row[4]) : Number(row?.updated_at_us);
                recordPushLatency(ts);
              }
            }
          }
        };
        await sub.subscribe("SELECT * FROM auction_item");
        subs.push(sub);
      }

      for (let b = 0; b < numBidders; b++) {
        const w = new SpacetimeClient(host, port, db);
        await w.connect();
        workers.push(w);
      }
    } else if (engine === "pgsql_plpgsql" || engine === "pgsql_2tier") {
      admin = await createPgClient(host, port, db, pgUser, pgPassword);
      await admin.query("SELECT init_auction($1, $2)", [items, 100]);

      for (let i = 0; i < numSubscribers; i++) {
        const sub = await createPgClient(host, port, db, pgUser, pgPassword);
        sub.on("notification", (msg) => {
          if (!measuring || msg.channel !== "auction_bids" || !msg.payload) return;
          const parts = msg.payload.split(":");
          if (parts.length >= 3) {
            recordPushLatency(Number(parts[2]));
          }
        });
        await sub.query("LISTEN auction_bids");
        subs.push(sub);
      }

      for (let b = 0; b < numBidders; b++) {
        workers.push(await createPgClient(host, port, db, pgUser, pgPassword));
      }
    } else {
      throw new Error(`Unsupported engine: ${engine}`);
    }

    const pickItemId = (rngState) => {
      if (skew === "hot" && Math.random() < 0.8) {
        return 1;
      }
      return 1 + (rngState % items);
    };

    let stop = false;

    const runBidder = async (workerIdx) => {
      const w = workers[workerIdx];
      const bidderId = workerIdx + 1;
      let iter = workerIdx;

      while (!stop) {
        iter++;
        const itemId = pickItemId(iter);
        const sentUs = nowUs();
        const t0 = performance.now();

        try {
          if (engine === "whiskdb") {
            const args = new WbinWriter(32)
              .writeU64(BigInt(itemId))
              .writeU64(BigInt(bidderId))
              .writeU64(1n)
              .writeU64(BigInt(sentUs))
              .finish();
            await w.callWhisk(whiskModule, "place_bid_auto", args);
          } else if (engine === "spacetimedb") {
            await w.callReducer("place_bid_auto", [itemId, bidderId, 1, sentUs]);
          } else if (engine === "pgsql_plpgsql") {
            await w.query("SELECT place_bid_auto($1, $2, $3, $4)", [
              itemId,
              bidderId,
              1,
              sentUs,
            ]);
          } else if (engine === "pgsql_2tier") {
            await runPg2TierBidAuto(w, itemId, bidderId, 1, sentUs);
          }

          if (measuring) {
            bidLatenciesMs.push(performance.now() - t0);
            totalBids++;
          }
        } catch {
          if (measuring) errors++;
        }
      }
    };

    const runnerPromises = workers.map((_, idx) => runBidder(idx));

    if (warmup > 0) {
      await sleep(warmup * 1000);
    }

    measureStartUs = nowUs();
    measuring = true;
    const measureStartMs = performance.now();
    await sleep(duration * 1000);
    measuring = false;
    actualDurationSec = (performance.now() - measureStartMs) / 1000;
    stop = true;

    await Promise.allSettled(runnerPromises);
    // Allow any final in-flight notifications to settle briefly before closing
    await sleep(50);
  } finally {
    for (const w of workers) {
      if (w instanceof PgClient) await w.end().catch(() => {});
      else w.close();
    }
    for (const s of subs) {
      if (s instanceof PgClient) await s.end().catch(() => {});
      else s.close();
    }
    if (admin) {
      if (admin instanceof PgClient) await admin.end().catch(() => {});
      else admin.close();
    }
  }

  const dur = Math.max(0.001, actualDurationSec);
  return {
    engine,
    scenario: "auction",
    durability,
    params: {
      items,
      subscribers: numSubscribers,
      bidders: numBidders,
      duration,
      warmup,
      skew,
    },
    throughput_bids_per_sec: Number((totalBids / dur).toFixed(2)),
    total_bids: totalBids,
    errors,
    bid_latency_ms: computeStatsShort(bidLatenciesMs),
    fanout_push_latency_ms: computeStatsShort(fanoutPushLatenciesMs),
    fanout_events_received: fanoutEventsReceived,
    fanout_events_per_sec: Number((fanoutEventsReceived / dur).toFixed(2)),
  };
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

async function main() {
  const args = parseArgs(process.argv);
  const engine = args.engine;
  const host = args.host ?? "127.0.0.1";
  const scenario = args.scenario;
  const durability = args.durability ?? "unknown";
  const outPath = args.out;

  if (!engine || !scenario) {
    console.error(
      "Usage: node bench.mjs --engine <whiskdb|spacetimedb|pgsql_plpgsql|pgsql_2tier> --host <ip> --port <port> --scenario <balls|auction> --durability <label> [params] --out <json_path>",
    );
    process.exit(1);
  }

  const defaultPort =
    engine === "whiskdb" ? 9000 : engine === "spacetimedb" ? 3000 : 5432;
  const port = Number(args.port ?? defaultPort);

  const defaultDb =
    engine === "spacetimedb"
      ? scenario === "balls"
        ? "balls_physics"
        : "auction"
      : "postgres";

  const opts = {
    engine,
    host,
    port,
    scenario,
    durability,
    db: args.db ?? defaultDb,
    pgUser: args["pg-user"] ?? process.env.PGUSER ?? "postgres",
    pgPassword: args["pg-password"] ?? process.env.PGPASSWORD ?? "",
    whiskModule:
      args["whisk-module"] ?? (scenario === "balls" ? "balls_physics" : "auction"),
    balls: Number(args.balls ?? 256),
    subscribers: Number(args.subscribers ?? 10),
    ticks: Number(args.ticks ?? 200),
    warmup: Number(args.warmup ?? (scenario === "balls" ? 20 : 3)),
    items: Number(args.items ?? 50),
    bidders: Number(args.bidders ?? 16),
    duration: Number(args.duration ?? 15),
    skew: args.skew ?? "uniform",
  };

  const result =
    scenario === "balls"
      ? await runBallsScenario(opts)
      : scenario === "auction"
        ? await runAuctionScenario(opts)
        : (() => {
            throw new Error(`Unknown scenario: ${scenario}`);
          })();

  if (outPath) {
    fs.mkdirSync(path.dirname(path.resolve(outPath)), { recursive: true });
    fs.writeFileSync(outPath, JSON.stringify(result, null, 2) + "\n", "utf8");
  }

  if (scenario === "balls") {
    console.log(
      `[balls] engine=${engine} dur=${durability} N=${opts.balls} S=${opts.subscribers} mean=${result.tick_latency_ms.mean}ms p95=${result.tick_latency_ms.p95}ms max_hz=${result.max_hz} meets_60hz=${result.meets_60hz} fanout_p95=${result.fanout_delivery_ms.p95}ms events=${result.subscriber_events_received}`,
    );
  } else {
    console.log(
      `[auction] engine=${engine} dur=${durability} skew=${opts.skew} B=${opts.bidders} S=${opts.subscribers} tput=${result.throughput_bids_per_sec} bids/s total=${result.total_bids} err=${result.errors} bid_p95=${result.bid_latency_ms.p95}ms fanout_p95=${result.fanout_push_latency_ms.p95}ms events=${result.fanout_events_received}`,
    );
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
