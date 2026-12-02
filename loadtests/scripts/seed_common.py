#!/usr/bin/env python3
"""Shared deterministic incompressible data generator & process memory reader for all 3 seeders."""

import os
import time
from typing import Dict, Iterator, List, Optional, Tuple

POOL_LEN = 262_144
BASE62 = b"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"

EVENT_TYPES = ("auth.login", "billing.charge", "api.rate_limit", "config.update")


def build_pool() -> str:
    """Build deterministic 256 KiB high-entropy base62 pool using xorshift64."""
    buf = bytearray(POOL_LEN)
    x = 0x9E3779B97F4A7C15
    mask = 0xFFFFFFFFFFFFFFFF
    for i in range(POOL_LEN):
        x ^= (x << 13) & mask
        x ^= x >> 7
        x ^= (x << 17) & mask
        buf[i] = BASE62[x % 62]
    return buf.decode("ascii")


def make_payload(pool: str, table_id: int, row_id: int, target_len: int) -> str:
    prefix = f'{{"t":{table_id},"id":{row_id},"d":"'
    suffix = '"}'
    fixed_len = len(prefix) + len(suffix)
    rem = max(0, min(POOL_LEN - 1, target_len - fixed_len))
    off = (row_id * 7919 + table_id * 1_000_003) % (POOL_LEN - rem)
    return f"{prefix}{pool[off : off + rem]}{suffix}"


# Exact table definitions & row counts matching SQL schemas, WhiskDB init, and SpacetimeDB modules
SCENARIO_TABLES: Dict[str, List[Tuple[int, str, int, Tuple[str, ...], bool]]] = {
    "flash_sale": [
        (1, "accounts", 1_400_000, ("id", "username", "email", "kyc_tier", "daily_limit_cents", "daily_spent_cents", "balance_cents", "profile_json"), False),
        (2, "skus", 100_000, ("id", "category_id", "merchant_id", "name", "base_price_cents", "stock", "surge_bps", "specs_json"), False),
        (3, "promo_buckets", 5_000, ("id", "code", "discount_bps", "cap", "claimed", "rules_json"), False),
        (4, "merchant_wallets", 2_000, ("id", "name", "fee_bps", "balance_cents", "pending_cents", "meta_json"), False),
        (5, "ledger_entries", 4_000_000, ("id", "account_id", "sku_id", "merchant_id", "promo_id", "qty", "final_cents", "entry_type", "created_at", "audit_json"), True),
    ],
    "analytics": [
        (1, "tenants", 50_000, ("id", "slug", "plan_tier", "event_count", "last_seen_at", "settings_json"), False),
        (2, "invoices", 500_000, ("id", "tenant_id", "status", "issued_at", "meta_json"), False),
        (3, "invoice_lines", 2_500_000, ("id", "invoice_id", "sku_code", "amount_cents", "line_json"), False),
        (4, "audit_events", 1_800_000, ("id", "tenant_id", "severity", "event_type", "created_at", "payload_json"), True),
    ],
    "marketplace": [
        (1, "users", 1_000_000, ("id", "handle", "balance_cents", "rating_bps", "profile_json"), False),
        (2, "listings", 250_000, ("id", "seller_id", "category_id", "status", "current_bid_cents", "bid_count", "ends_at", "specs_json"), False),
        (3, "bid_history", 3_500_000, ("id", "listing_id", "user_id", "amount_cents", "created_at", "meta_json"), True),
        (4, "rooms", 10_000, ("id", "title", "msg_count", "last_msg_at", "config_json"), False),
        (5, "messages", 1_800_000, ("id", "room_id", "user_id", "created_at", "body_json"), True),
    ],
}


def total_target_rows(scenario: str) -> int:
    return sum(spec[2] for spec in SCENARIO_TABLES[scenario])


def iter_rows(scenario: str, table_name: str, pool: str, start_id: int = 1, end_id: Optional[int] = None) -> Iterator[tuple]:
    """Yield exact deterministic column tuples matching SCENARIO_TABLES[scenario]."""
    if scenario == "flash_sale":
        if table_name == "accounts":
            end = end_id or 1_400_000
            for i in range(start_id, end + 1):
                yield (i, f"user_{i}", f"u{i}@bench.local", 2, 10_000_000_000, 0, 10_000_000_000, make_payload(pool, 1, i, 860))
        elif table_name == "skus":
            end = end_id or 100_000
            for i in range(start_id, end + 1):
                yield (i, ((i - 1) % 50) + 1, ((i - 1) % 2000) + 1, f"SKU Item {i}", 1000 + (i % 500) * 10, 10_000_000, (i % 5) * 100, make_payload(pool, 2, i, 1120))
        elif table_name == "promo_buckets":
            end = end_id or 5_000
            for i in range(start_id, end + 1):
                yield (i, f"PROMO{i}", 100 + (i % 20) * 25, 10_000_000, 0, make_payload(pool, 3, i, 440))
        elif table_name == "merchant_wallets":
            end = end_id or 2_000
            for i in range(start_id, end + 1):
                yield (i, f"Merchant {i}", 250, 100_000_000, 1_000_000, make_payload(pool, 4, i, 440))
        elif table_name == "ledger_entries":
            end = end_id or 4_000_000
            for i in range(start_id, end + 1):
                sku_id = ((i - 1) % 100_000) + 1
                acct_id = ((i - 1) % 1_400_000) + 1
                merch_id = ((sku_id - 1) % 2000) + 1
                promo_id = ((i - 1) % 5000) + 1 if (i % 3 == 0) else 0
                yield (i, acct_id, sku_id, merch_id, promo_id, 1, 1500, "order", 1_700_000_000_000 + i * 1000, make_payload(pool, 5, i, 410))
    elif scenario == "analytics":
        if table_name == "tenants":
            end = end_id or 50_000
            for i in range(start_id, end + 1):
                yield (i, f"tenant_{i}", (i % 4) + 1, 36, 1_700_000_000_000 + i * 1000, make_payload(pool, 1, i, 480))
        elif table_name == "invoices":
            end = end_id or 500_000
            for i in range(start_id, end + 1):
                yield (i, ((i - 1) % 50_000) + 1, (i % 3) + 1, 1_700_000_000_000 + i * 1000, make_payload(pool, 2, i, 200))
        elif table_name == "invoice_lines":
            end = end_id or 2_500_000
            for i in range(start_id, end + 1):
                yield (i, ((i - 1) % 500_000) + 1, f"SKU-{(i % 500) + 1}", 500 + (i % 200) * 50, make_payload(pool, 3, i, 160))
        elif table_name == "audit_events":
            end = end_id or 1_800_000
            for i in range(start_id, end + 1):
                yield (i, ((i - 1) % 50_000) + 1, (i % 5) + 1, EVENT_TYPES[i % 4], 1_700_000_000_000 + i * 1000, make_payload(pool, 4, i, 1560))
    elif scenario == "marketplace":
        if table_name == "users":
            end = end_id or 1_000_000
            for i in range(start_id, end + 1):
                yield (i, f"trader_{i}", 10_000_000_000, 4800 + (i % 200), make_payload(pool, 1, i, 560))
        elif table_name == "listings":
            end = end_id or 250_000
            for i in range(start_id, end + 1):
                yield (i, ((i - 1) % 1_000_000) + 1, ((i - 1) % 200) + 1, 1, 1000 + (i % 100) * 100, 14, 1_800_000_000_000 + i * 1000, make_payload(pool, 2, i, 980))
        elif table_name == "bid_history":
            end = end_id or 3_500_000
            for i in range(start_id, end + 1):
                yield (i, ((i - 1) % 250_000) + 1, ((i - 1) % 1_000_000) + 1, 1000 + (i % 500) * 10, 1_700_000_000_000 + i * 1000, make_payload(pool, 3, i, 310))
        elif table_name == "rooms":
            end = end_id or 10_000
            for i in range(start_id, end + 1):
                yield (i, f"Room {i}", 180, 1_700_000_000_000 + i * 1000, make_payload(pool, 4, i, 440))
        elif table_name == "messages":
            end = end_id or 1_800_000
            for i in range(start_id, end + 1):
                yield (i, ((i - 1) % 10_000) + 1, ((i - 1) % 1_000_000) + 1, 1_700_000_000_000 + i * 1000, make_payload(pool, 5, i, 530))


def sample_proc_pss_mb(comm_prefixes: Tuple[str, ...]) -> float:
    """Sum exact PSS across processes matching comm_prefixes via /proc/<pid>/smaps_rollup."""
    total_kb = 0
    try:
        for entry in os.listdir("/proc"):
            if not entry.isdigit():
                continue
            try:
                with open(f"/proc/{entry}/comm", "r", encoding="utf-8") as f:
                    comm = f.read().strip()
                if not any(comm.startswith(p) for p in comm_prefixes):
                    continue
                with open(f"/proc/{entry}/smaps_rollup", "r", encoding="utf-8") as f:
                    for line in f:
                        if line.startswith("Pss:"):
                            total_kb += int(line.split()[1])
                            break
            except OSError:
                continue
    except OSError:
        return 0.0
    return round(total_kb / 1024.0, 2)


def dir_size_bytes(path: str) -> int:
    if not path or not os.path.exists(path):
        return 0
    total = 0
    for root, _, files in os.walk(path):
        for fn in files:
            try:
                total += os.path.getsize(os.path.join(root, fn))
            except OSError:
                pass
    return total


def is_capacity_error_msg(msg: str) -> bool:
    low = msg.lower()
    return any(
        tok in low
        for tok in (
            "out of memory",
            "out_of_memory",
            "sqlite_nomem",
            "memory budget",
            "resident memory",
            "oom",
            "killed",
            "connection reset",
            "connection closed",
            "broken pipe",
            "eof",
            "timed out",
        )
    )


def now_iso() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
