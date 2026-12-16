# WhiskDB v0.2.0 Live Interactive Demos

Zero-build browser apps that connect directly over WhiskDB's native binary WebSocket protocol (`demos/whiskdb-browser.js`) to **any** local or remote WhiskDB v0.2.0 server (`ws://<host>:8080`).

## Quick Start (Any Machine)

1. **Start WhiskDB** (local or remote server):
   ```bash
   ./build/release/whiskdb --host 0.0.0.0 --port 8080 --data-dir /tmp/whisk-demo --durability relaxed
   ```

2. **Compile & publish the two WASM modules**:
   ```bash
   ./build/release/whisk build examples/balls_physics_whisk.cpp --sdk-include include/sdk
   ./build/release/whisk build examples/auction_whisk.cpp --sdk-include include/sdk
   ./build/release/whisk --host 127.0.0.1 --port 8080 publish balls_physics examples/balls_physics_whisk.wasm
   ./build/release/whisk --host 127.0.0.1 --port 8080 publish auction examples/auction_whisk.wasm
   ```

3. **Open the dashboards in any browser** (works via `file://` or `python3 -m http.server 8000` in `demos/`):
   - **Live 2D Balls Physics**: `demos/balls-live.html` (or `?url=ws://<server-ip>:8080`)
     - Open on a second browser/machine and leave **Drive Simulation** unchecked to watch real-time synchronized `TableDelta` updates from WhiskDB.
   - **Live Real-Time Auction Dashboard**: `demos/auction-dashboard.html` (or `?url=ws://<server-ip>:8080`)
     - Tune **I** (Items), **S** (live WebSocket Subscribers), **B** (concurrent Bidders), **Skew** (Uniform vs. Hot Item #1), and **Bid Mode** while watching live throughput, bid RTT, and subscriber fan-out push latency.
