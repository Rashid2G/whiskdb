#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT_BIN="${1:-$SCRIPT_DIR/k6-custom}"

export PATH="$HOME/go/bin:$HOME/.local/go/bin:/usr/local/go/bin:$PATH"

if ! command -v xk6 >/dev/null 2>&1; then
    echo "==> Installing xk6..."
    go install go.k6.io/xk6/cmd/xk6@latest
fi

echo "==> Tidying extension modules..."
(cd "$SCRIPT_DIR/xk6-whiskdb" && go mod tidy)
(cd "$SCRIPT_DIR/xk6-pg" && go mod tidy)
(cd "$SCRIPT_DIR/xk6-spacetimedb" && go mod tidy)

echo "==> Building custom Grafana k6 binary (linux/amd64, CGO_ENABLED=0)..."
CGO_ENABLED=0 GOOS=linux GOARCH=amd64 xk6 build \
    --with "github.com/whiskdb/xk6-whiskdb=$SCRIPT_DIR/xk6-whiskdb" \
    --with "github.com/whiskdb/xk6-pg=$SCRIPT_DIR/xk6-pg" \
    --with "github.com/whiskdb/xk6-spacetimedb=$SCRIPT_DIR/xk6-spacetimedb" \
    --output "$OUT_BIN"

chmod +x "$OUT_BIN"
echo "==> Built custom k6 binary: $OUT_BIN"
"$OUT_BIN" version
