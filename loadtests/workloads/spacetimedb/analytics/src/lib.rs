use spacetimedb::{procedure, reducer, table, ProcedureContext, ReducerContext, Table};
use std::fmt::Write as _;

const POOL_LEN: usize = 262_144;
const BASE62: &[u8; 62] = b"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

fn build_pool() -> Vec<u8> {
    let mut pool = Vec::with_capacity(POOL_LEN);
    let mut x: u64 = 0x9E37_79B9_7F4A_7C15;
    for _ in 0..POOL_LEN {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        pool.push(BASE62[(x % 62) as usize]);
    }
    pool
}

fn make_payload(pool: &[u8], table_id: i64, row_id: i64, target_len: usize) -> String {
    let prefix = format!("{{\"t\":{},\"id\":{},\"d\":\"", table_id, row_id);
    let suffix = "\"}";
    let fixed_len = prefix.len() + suffix.len();
    let rem = target_len.saturating_sub(fixed_len).min(POOL_LEN - 1);
    let off = ((row_id as usize)
        .wrapping_mul(7919)
        .wrapping_add((table_id as usize).wrapping_mul(1_000_003)))
        % (POOL_LEN - rem);
    let mut out = String::with_capacity(fixed_len + rem);
    out.push_str(&prefix);
    out.push_str(std::str::from_utf8(&pool[off..off + rem]).unwrap_or(""));
    out.push_str(suffix);
    out
}

fn push_json_str(out: &mut String, s: &str) {
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out.push('"');
}

#[table(accessor = tenants, public)]
pub struct Tenant {
    #[primary_key]
    pub id: i64,
    pub slug: String,
    pub plan_tier: i64,
    pub event_count: i64,
    pub last_seen_at: i64,
    pub settings_json: String,
}

#[table(
    accessor = invoices,
    public,
    index(accessor = tenant_id_id, btree(columns = [tenant_id, id]))
)]
pub struct Invoice {
    #[primary_key]
    pub id: i64,
    #[index(btree)]
    pub tenant_id: i64,
    pub status: i64,
    pub issued_at: i64,
    pub meta_json: String,
}

#[table(accessor = invoice_lines, public, cache_policy = required_on_disk)]
pub struct InvoiceLine {
    #[primary_key]
    pub id: i64,
    #[index(btree)]
    pub invoice_id: i64,
    pub sku_code: String,
    pub amount_cents: i64,
    pub line_json: String,
}

#[table(
    accessor = audit_events,
    public,
    cache_policy = required_on_disk,
    index(accessor = tenant_id_created_at, btree(columns = [tenant_id, created_at]))
)]
pub struct AuditEvent {
    #[primary_key]
    #[auto_inc]
    pub id: i64,
    #[index(btree)]
    pub tenant_id: i64,
    pub severity: i64,
    pub event_type: String,
    pub created_at: i64,
    pub payload_json: String,
}

#[reducer(init)]
pub fn init(_ctx: &ReducerContext) {}

#[reducer]
pub fn seed_chunk(ctx: &ReducerContext, table_id: i64, start_id: i64, count: i64) -> Result<(), String> {
    if count <= 0 {
        return Ok(());
    }
    let pool = build_pool();
    let end_id = start_id + count - 1;
    match table_id {
        1 => {
            for id in start_id..=end_id {
                ctx.db.tenants().insert(Tenant {
                    id,
                    slug: format!("tenant_{}", id),
                    plan_tier: (id % 4) + 1,
                    event_count: 36,
                    last_seen_at: 1_700_000_000_000 + id * 1000,
                    settings_json: make_payload(&pool, 1, id, 480),
                });
            }
        }
        2 => {
            for id in start_id..=end_id {
                ctx.db.invoices().insert(Invoice {
                    id,
                    tenant_id: ((id - 1) % 50_000) + 1,
                    status: (id % 3) + 1,
                    issued_at: 1_700_000_000_000 + id * 1000,
                    meta_json: make_payload(&pool, 2, id, 200),
                });
            }
        }
        3 => {
            for id in start_id..=end_id {
                ctx.db.invoice_lines().insert(InvoiceLine {
                    id,
                    invoice_id: ((id - 1) % 500_000) + 1,
                    sku_code: format!("SKU-{}", (id % 500) + 1),
                    amount_cents: 500 + (id % 200) * 50,
                    line_json: make_payload(&pool, 3, id, 160),
                });
            }
        }
        4 => {
            let etypes = ["auth.login", "billing.charge", "api.rate_limit", "config.update"];
            for id in start_id..=end_id {
                let et = etypes[(id as usize) % 4];
                ctx.db.audit_events().insert(AuditEvent {
                    id: 0,
                    tenant_id: ((id - 1) % 50_000) + 1,
                    severity: (id % 5) + 1,
                    event_type: et.to_string(),
                    created_at: 1_700_000_000_000 + id * 1000,
                    payload_json: make_payload(&pool, 4, id, 1560),
                });
            }
        }
        _ => return Err(format!("unknown analytics table_id: {}", table_id)),
    }
    Ok(())
}

#[procedure]
pub fn tenant_recent_events(
    ctx: &mut ProcedureContext,
    tenant_id: i64,
    min_severity: i64,
) -> String {
    ctx.with_tx(|tx| {
        let mut matched: Vec<AuditEvent> = tx
            .db
            .audit_events()
            .tenant_id()
            .filter(tenant_id)
            .filter(|e| e.severity >= min_severity)
            .collect();
        matched.sort_unstable_by(|a, b| b.created_at.cmp(&a.created_at).then_with(|| b.id.cmp(&a.id)));
        matched.truncate(20);

        let mut out = String::with_capacity(2048);
        let _ = write!(out, "{{\"tenant_id\":{},\"count\":{},\"events\":[", tenant_id, matched.len());
        for (i, ev) in matched.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let excerpt: String = ev.payload_json.chars().take(64).collect();
            let _ = write!(out, "{{\"id\":{},\"severity\":{},\"event_type\":", ev.id, ev.severity);
            push_json_str(&mut out, &ev.event_type);
            let _ = write!(out, ",\"created_at\":{},\"excerpt\":", ev.created_at);
            push_json_str(&mut out, &excerpt);
            out.push('}');
        }
        out.push_str("]}");
        out
    })
}

#[procedure]
pub fn tenant_billing_summary(ctx: &mut ProcedureContext, tenant_id: i64) -> String {
    ctx.with_tx(|tx| {
        let mut invs: Vec<Invoice> = tx.db.invoices().tenant_id().filter(tenant_id).collect();
        invs.sort_unstable_by(|a, b| b.id.cmp(&a.id));
        invs.truncate(10);

        let mut out = String::with_capacity(2048);
        let _ = write!(out, "{{\"tenant_id\":{},\"invoice_count\":{},\"invoices\":[", tenant_id, invs.len());
        for (i, inv) in invs.iter().enumerate() {
            let mut line_count: i64 = 0;
            let mut total_cents: i64 = 0;
            let mut max_line_cents: i64 = 0;
            for line in tx.db.invoice_lines().invoice_id().filter(inv.id) {
                line_count += 1;
                total_cents += line.amount_cents;
                if line.amount_cents > max_line_cents {
                    max_line_cents = line.amount_cents;
                }
            }
            if i > 0 {
                out.push(',');
            }
            let _ = write!(
                out,
                "{{\"id\":{},\"status\":{},\"issued_at\":{},\"line_count\":{},\"total_cents\":{},\"max_line_cents\":{}}}",
                inv.id, inv.status, inv.issued_at, line_count, total_cents, max_line_cents
            );
        }
        out.push_str("]}");
        out
    })
}

#[procedure]
pub fn fetch_event_detail(ctx: &mut ProcedureContext, event_id: i64) -> String {
    ctx.with_tx(|tx| {
        let Some(ev) = tx.db.audit_events().id().find(event_id) else {
            return "{\"error\":\"event not found\"}".to_string();
        };
        let mut out = String::with_capacity(2048);
        let _ = write!(
            out,
            "{{\"id\":{},\"tenant_id\":{},\"severity\":{},\"event_type\":",
            ev.id, ev.tenant_id, ev.severity
        );
        push_json_str(&mut out, &ev.event_type);
        let _ = write!(
            out,
            ",\"created_at\":{},\"payload_len\":{},\"payload_json\":",
            ev.created_at,
            ev.payload_json.len()
        );
        push_json_str(&mut out, &ev.payload_json);
        out.push('}');
        out
    })
}

#[reducer]
pub fn ingest_event_and_rollup(
    ctx: &ReducerContext,
    tenant_id: i64,
    severity: i64,
    event_type: String,
    payload_json: String,
) -> Result<(), String> {
    let mut tenant = ctx
        .db
        .tenants()
        .id()
        .find(tenant_id)
        .ok_or_else(|| "tenant not found".to_string())?;
    let now_ms = ctx.timestamp.to_micros_since_unix_epoch() / 1000;
    tenant.event_count += 1;
    tenant.last_seen_at = now_ms;
    ctx.db.tenants().id().update(tenant);

    ctx.db.audit_events().insert(AuditEvent {
        id: 0,
        tenant_id,
        severity,
        event_type,
        created_at: now_ms,
        payload_json,
    });
    Ok(())
}
