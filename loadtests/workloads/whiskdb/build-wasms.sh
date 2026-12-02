#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
OUT_DIR="${1:-$SCRIPT_DIR/build}"
mkdir -p "$OUT_DIR"

WASM_CLANG="${WASM_CLANG:-$(command -v clang++ || true)}"
if [ -z "$WASM_CLANG" ]; then
    for cand in clang++-19 clang++-18 clang++-17; do
        if command -v "$cand" >/dev/null 2>&1; then
            WASM_CLANG="$(command -v "$cand")"
            break
        fi
    done
fi
if [ -z "$WASM_CLANG" ]; then
    echo "ERROR: clang++ not found" >&2
    exit 1
fi

for mod in flash_sale analytics marketplace; do
    src="$SCRIPT_DIR/${mod}_whisk.cpp"
    out="$OUT_DIR/${mod}.wasm"
    echo "==> Compiling $src -> $out"
    "$WASM_CLANG" --target=wasm32 -O3 -std=c++23 -nostdlib -fno-exceptions -fno-rtti \
        -I"$REPO_ROOT/include/sdk" \
        -Wl,--no-entry -Wl,--export-dynamic \
        "$src" -o "$out"
    echo "    Built $out ($(wc -c < "$out") bytes)"
done
