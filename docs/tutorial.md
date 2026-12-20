# End-to-End Tutorial: Whisk Module + Live Subscriptions + C++ Client

This walkthrough takes you from a fresh server start to scaffolding a presence-aware C++23 Whisk module, running local unit tests, live-reloading with `whisk dev`, streaming real-time `TableDelta` updates, and connecting with the C++ `WhiskClient`.

---

## Prerequisites

- Built WhiskDB binaries (`./scripts/macro.sh build-release` -> `build/release/whiskdb` and `build/release/whisk`)
- `clang++` + `lld` (installed by `./scripts/setup-dev.sh`)

---

## 1. Start `whiskdb` with Admin Token Auth

Start a server with an optional static admin token protecting destructive operations (`DropTable`, `TableClear`, `DropIndex`, `AlterTable`, `WhiskPublish`, `WhiskPut`, `WhiskDelete`, `Snapshot`, writes to `_whisk_modules`, and SQL `DROP TABLE` / `TRUNCATE` / `ALTER TABLE` / `DROP INDEX`):

```bash
./build/release/whiskdb \
  --host 127.0.0.1 \
  --port 8080 \
  --data-dir ./tutorial_data \
  --durability relaxed \
  --admin-token dev-secret
```

In a second terminal, configure the `whisk` CLI via environment variables and check health + ping:

```bash
export WHISK_HOST=127.0.0.1
export WHISK_PORT=8080
export WHISK_TOKEN=dev-secret

./build/release/whisk ping
curl -s http://127.0.0.1:8080/health
```

---

## 2. Scaffold, Test, and Deploy a Whisk Module

Initialize a new `chat` presence + messaging module project (showcasing `WHISK_ON_CONNECT()`, `WHISK_ON_DISCONNECT()`, `whisk::CallerId()`, `upsert()`, `whisk::FmtBuf`, and `whisk::test::call`), run its freestanding `WHISK_TEST` unit tests locally, and deploy it:

```bash
./build/release/whisk init ./my_chat --template chat
./build/release/whisk test ./my_chat
./build/release/whisk deploy ./my_chat
```

For active development, run `whisk dev ./my_chat` instead of manual `deploy` — it watches `whisk.toml` and `src/` files, automatically rebuilds and hot-reloads on save, and tails `whisk::Log*` entries live.

---

## 3. Watch Live Subscriptions & Invoke Functions

In a third terminal, stream live `TableSnapshot` and `TableDelta` push events on the `messages` table:

```bash
WHISK_HOST=127.0.0.1 WHISK_PORT=8080 ./build/release/whisk subscribe messages
```

Back in your second terminal, invoke module functions using typed JSON arguments (decoded via `WHISK_EXPORT_META`), inspect table state, memory stats, and module logs:

```bash
./build/release/whisk call my_chat set_nick '{"nick":"alice"}'
./build/release/whisk call my_chat send_message '{"body":"hello from whiskdb!"}'
./build/release/whisk scan messages
./build/release/whisk stats
./build/release/whisk logs my_chat --limit 20
```

---

## 4. Connect from C++ (`WhiskClient`)

Include `include/client/whisk_client.hpp` and link against `whiskdb_core` (`libwhiskdb`) to connect over binary TCP, authenticate, invoke WASM functions, or subscribe to table deltas:

```cpp
#include "client/whisk_client.hpp"
#include "store/wbin.hpp"
#include <iostream>

int main() {
    database::WhiskClient db;
    if (auto r = db.Connect("127.0.0.1", 8080); !r) return 1;
    if (auto r = db.Authenticate("dev-secret"); !r) return 1;

    // Subscribe to `messages` with an atomic initial snapshot
    auto sub = db.SubscribeByName("messages", true);
    if (!sub) return 1;

    // Call `my_chat::send_message(Str body)`
    std::vector<uint8_t> args;
    database::WbinWriter w(args);
    w.WriteString("hello from C++");
    auto res = db.CallWhisk("my_chat", "send_message", args);
    if (!res) return 1;

    // Read the initial TableSnapshot + TableDelta push
    for (int i = 0; i < 2; ++i) {
        if (auto push = db.ReadPush()) {
            std::cout << "Push LSN=" << push->lsn
                      << " type=" << static_cast<int>(push->event_type) << "\n";
        }
    }

    (void)db.Unsubscribe(sub->table_id);
    db.Close();
    return 0;
}
```
