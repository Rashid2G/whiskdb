#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if ! rustup target list --installed | grep -q '^wasm32-unknown-unknown$'; then
  echo "Installing Rust wasm32-unknown-unknown target..."
  rustup target add wasm32-unknown-unknown
fi

for crate in flash_sale analytics marketplace; do
  echo "==> Building SpacetimeDB module: ${crate}..."
  (cd "${ROOT}/${crate}" && cargo build --target wasm32-unknown-unknown --release)
  pkg_name="bench_${crate}"
  src="${ROOT}/${crate}/target/wasm32-unknown-unknown/release/${pkg_name}.wasm"
  if [ ! -f "$src" ]; then
    echo "ERROR: expected ${src}" >&2
    exit 1
  fi
  cp "$src" "${ROOT}/${crate}.wasm"
  ls -lh "${ROOT}/${crate}.wasm"
done
echo "All SpacetimeDB WASMs built successfully."
