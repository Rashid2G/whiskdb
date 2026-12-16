# End-to-End Tutorial: Whisk Module + Generated TypeScript Client

This walkthrough takes you from a fresh server start to deploying a C++23 Whisk module, inspecting module logs & memory stats, generating strongly typed TypeScript bindings, and streaming live updates in Node.js 22+.

---

## Prerequisites

- Built WhiskDB binaries (`./scripts/macro.sh build-release` -> `build/release/whiskdb` and `build/release/whisk`)
- Node.js 22+ (for running TypeScript natively with zero extra packages)

---

## 1. Start `whiskdb` with Admin Token Auth

Start a server with an optional static admin token protecting administrative operations (`DropTable`, `WhiskPublish`, `WhiskDelete`, `Snapshot`, and SQL `DROP TABLE`):

```bash
./build/release/whiskdb \
  --host 127.0.0.1 \
  --port 8080 \
  --data-dir ./tutorial_data \
  --durability relaxed \
  --admin-token dev-secret
```

In a second terminal, export `WHISK_TOKEN` (or pass `--token dev-secret` to `whisk`):

```bash
export WHISK_TOKEN=dev-secret
./build/release/whisk ping
```

---

## 2. Scaffold, Test, and Deploy a Whisk Module

Initialize a new counter module project, run its freestanding `WHISK_TEST` unit tests locally, and deploy it to the server:

```bash
./build/release/whisk init ./my_counter --template counter
./build/release/whisk test ./my_counter
./build/release/whisk deploy ./my_counter
```

Invoke the module from the CLI and inspect the engine's memory breakdown and module logs:

```bash
./build/release/whisk call my_counter increment '{"name":"visits","delta":5}'
./build/release/whisk scan counters
./build/release/whisk stats
./build/release/whisk logs my_counter --limit 20
```

---

## 3. Generate Strongly Typed TypeScript Bindings

Use `whisk generate ts` to introspect live table schemas (`ListSchema`) and exported module metadata (`WhiskMeta`) into a single TypeScript wrapper around `clients/ts/whiskdb_client.ts`:

```bash
./build/release/whisk generate ts \
  --out ./generated_counter.ts \
  --client-import ./clients/ts/whiskdb_client.ts
```

---

## 4. Connect, Subscribe, and Call from TypeScript

Create `demo.ts` using the generated `GeneratedWhiskClient`:

```ts
import { PushEventType } from "./clients/ts/whiskdb_client.ts";
import { GeneratedWhiskClient } from "./generated_counter.ts";

const db = await GeneratedWhiskClient.connect("ws://127.0.0.1:8080", {
  token: process.env.WHISK_TOKEN ?? "dev-secret",
});

// Subscribe to atomic initial snapshot + live deltas on `counters`
const sub = await db.tables.counters.subscribe((ev) => {
  if (ev.eventType === PushEventType.TableSnapshot) {
    console.log("Snapshot:", ev.rows);
  } else {
    console.log("Delta:", { inserted: ev.inserted, deleted: ev.deleted });
  }
});

// Call typed WASM RPC methods generated from WHISK_EXPORT_META
const total = await db.modules.my_counter.increment("visits", 3n);
console.log("Updated visits counter:", total);

const current = await db.modules.my_counter.get("visits");
console.log("Read back counter:", current);

// Query the table using the typed table client
console.log("All counters:", await db.tables.counters.scan());

await sub.unsubscribe();
db.close();
```

Run it directly with Node.js 22+:

```bash
node demo.ts
```
