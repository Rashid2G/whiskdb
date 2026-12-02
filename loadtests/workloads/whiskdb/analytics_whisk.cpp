#include "whisk_guest.hpp"

WHISK_INIT() {
    if (whisk::Exec(
            "CREATE TABLE IF NOT EXISTS tenants ("
            "id INTEGER PRIMARY KEY, "
            "slug TEXT NOT NULL, "
            "plan_tier INTEGER NOT NULL, "
            "event_count INTEGER NOT NULL, "
            "last_seen_at INTEGER NOT NULL, "
            "settings_json TEXT NOT NULL"
            ");") < 0) {
        return whisk::Error("failed to create tenants");
    }

    if (whisk::Exec(
            "CREATE TABLE IF NOT EXISTS invoices ("
            "id INTEGER PRIMARY KEY, "
            "tenant_id INTEGER NOT NULL, "
            "status INTEGER NOT NULL, "
            "issued_at INTEGER NOT NULL, "
            "meta_json TEXT NOT NULL"
            ");") < 0) {
        return whisk::Error("failed to create invoices");
    }
    if (whisk::Exec("CREATE INDEX IF NOT EXISTS idx_invoices_tenant_id ON invoices(tenant_id, id);") < 0) {
        return whisk::Error("failed to create idx_invoices_tenant_id");
    }

    if (whisk::Exec(
            "CREATE TABLE IF NOT EXISTS invoice_lines ("
            "id INTEGER PRIMARY KEY, "
            "invoice_id INTEGER NOT NULL, "
            "sku_code TEXT NOT NULL, "
            "amount_cents INTEGER NOT NULL, "
            "line_json TEXT NOT NULL"
            ");") < 0) {
        return whisk::Error("failed to create invoice_lines");
    }
    if (whisk::Exec("CREATE INDEX IF NOT EXISTS idx_invlines_invoice_id ON invoice_lines(invoice_id);") < 0) {
        return whisk::Error("failed to create idx_invlines_invoice_id");
    }

    if (whisk::Exec(
            "CREATE TABLE IF NOT EXISTS audit_events ("
            "id INTEGER PRIMARY KEY AUTOINCREMENT, "
            "tenant_id INTEGER NOT NULL, "
            "severity INTEGER NOT NULL, "
            "event_type TEXT NOT NULL, "
            "created_at INTEGER NOT NULL, "
            "payload_json TEXT NOT NULL"
            ");") < 0) {
        return whisk::Error("failed to create audit_events");
    }
    if (whisk::Exec("CREATE INDEX IF NOT EXISTS idx_audit_tenant_ts ON audit_events(tenant_id, created_at);") < 0) {
        return whisk::Error("failed to create idx_audit_tenant_ts");
    }

    return whisk::Ok("{\"status\":\"ok\"}");
}

WHISK_FUNC(tenant_recent_events) {
    whisk::StrView args = WHISK_ARGS();
    int64_t tenant_id = 0;
    int64_t min_severity = 2;
    if (!whisk::JsonGetInt(args, "tenant_id", tenant_id)) {
        return whisk::Error("missing tenant_id");
    }
    whisk::JsonGetInt(args, "min_severity", min_severity);

    whisk::Buf<64> params;
    params.append_char('[');
    params.append_int(tenant_id);
    params.append_char(',');
    params.append_int(min_severity);
    params.append_char(']');

    whisk::StrView res = whisk::Query(
        "SELECT id, severity, event_type, created_at, SUBSTR(payload_json, 1, 64) "
        "FROM audit_events WHERE tenant_id = ?1 AND severity >= ?2 "
        "ORDER BY created_at DESC LIMIT 20;",
        params.view());
    if (res.empty()) {
        return whisk::Error("recent_events query failed");
    }

    whisk::QueryCursor cur(res);
    if (!cur.Valid()) {
        return whisk::Error("invalid cursor");
    }

    whisk::Buf<8192> resp;
    resp.append("{\"tenant_id\":");
    resp.append_int(tenant_id);
    resp.append(",\"count\":");
    resp.append_int(static_cast<int64_t>(cur.RowCount()));
    resp.append(",\"events\":[");

    char et_buf[64];
    char ex_buf[128];
    for (size_t i = 0; i < cur.RowCount(); ++i) {
        int64_t id = 0, sev = 0, ts = 0;
        whisk::StrView et, ex;
        cur.GetInt(i, 0, id);
        cur.GetInt(i, 1, sev);
        cur.GetStrUnescaped(i, 2, et_buf, sizeof(et_buf), et);
        cur.GetInt(i, 3, ts);
        cur.GetStrUnescaped(i, 4, ex_buf, sizeof(ex_buf), ex);

        if (i > 0) resp.append_char(',');
        resp.append("{\"id\":");
        resp.append_int(id);
        resp.append(",\"severity\":");
        resp.append_int(sev);
        resp.append(",\"event_type\":");
        resp.append_json_str(et);
        resp.append(",\"created_at\":");
        resp.append_int(ts);
        resp.append(",\"excerpt\":");
        resp.append_json_str(ex);
        resp.append_char('}');
    }
    resp.append("]}");
    return whisk::Ok(resp.view());
}

WHISK_FUNC(tenant_billing_summary) {
    whisk::StrView args = WHISK_ARGS();
    int64_t tenant_id = 0;
    if (!whisk::JsonGetInt(args, "tenant_id", tenant_id)) {
        return whisk::Error("missing tenant_id");
    }

    whisk::Buf<64> params;
    params.append_char('[');
    params.append_int(tenant_id);
    params.append_char(']');

    whisk::StrView res = whisk::Query(
        "SELECT i.id, i.status, i.issued_at, COUNT(l.id), COALESCE(SUM(l.amount_cents), 0), COALESCE(MAX(l.amount_cents), 0) "
        "FROM invoices i "
        "JOIN invoice_lines l ON l.invoice_id = i.id "
        "WHERE i.tenant_id = ?1 "
        "GROUP BY i.id, i.status, i.issued_at "
        "ORDER BY i.id DESC "
        "LIMIT 10;",
        params.view());
    if (res.empty()) {
        return whisk::Error("billing summary query failed");
    }

    whisk::QueryCursor cur(res);
    if (!cur.Valid()) {
        return whisk::Error("invalid cursor");
    }

    whisk::Buf<2048> resp;
    resp.append("{\"tenant_id\":");
    resp.append_int(tenant_id);
    resp.append(",\"invoice_count\":");
    resp.append_int(static_cast<int64_t>(cur.RowCount()));
    resp.append(",\"invoices\":[");
    for (size_t i = 0; i < cur.RowCount(); ++i) {
        int64_t inv_id = 0, status = 0, issued = 0, cnt = 0, total = 0, max_l = 0;
        cur.GetInt(i, 0, inv_id);
        cur.GetInt(i, 1, status);
        cur.GetInt(i, 2, issued);
        cur.GetInt(i, 3, cnt);
        cur.GetInt(i, 4, total);
        cur.GetInt(i, 5, max_l);
        if (i > 0) resp.append_char(',');
        resp.append("{\"id\":");
        resp.append_int(inv_id);
        resp.append(",\"status\":");
        resp.append_int(status);
        resp.append(",\"issued_at\":");
        resp.append_int(issued);
        resp.append(",\"line_count\":");
        resp.append_int(cnt);
        resp.append(",\"total_cents\":");
        resp.append_int(total);
        resp.append(",\"max_line_cents\":");
        resp.append_int(max_l);
        resp.append_char('}');
    }
    resp.append("]}");
    return whisk::Ok(resp.view());
}

WHISK_FUNC(fetch_event_detail) {
    whisk::StrView args = WHISK_ARGS();
    int64_t event_id = 0;
    if (!whisk::JsonGetInt(args, "event_id", event_id)) {
        return whisk::Error("missing event_id");
    }

    whisk::Buf<64> params;
    params.append_char('[');
    params.append_int(event_id);
    params.append_char(']');

    whisk::StrView res = whisk::Query(
        "SELECT id, tenant_id, severity, event_type, created_at, payload_json FROM audit_events WHERE id = ?1;",
        params.view());
    if (res.empty()) {
        return whisk::Error("event query failed");
    }
    whisk::QueryCursor cur(res);
    if (!cur.Valid() || cur.Empty()) {
        return whisk::Error("event not found");
    }

    int64_t id = 0, tid = 0, sev = 0, ts = 0;
    char et_buf[64];
    char payload_buf[4096];
    whisk::StrView et, payload;
    cur.GetInt(0, 0, id);
    cur.GetInt(0, 1, tid);
    cur.GetInt(0, 2, sev);
    cur.GetStrUnescaped(0, 3, et_buf, sizeof(et_buf), et);
    cur.GetInt(0, 4, ts);
    if (!cur.GetStrUnescaped(0, 5, payload_buf, sizeof(payload_buf), payload)) {
        return whisk::Error("payload decode failed");
    }

    whisk::Buf<4096> resp;
    resp.append("{\"id\":");
    resp.append_int(id);
    resp.append(",\"tenant_id\":");
    resp.append_int(tid);
    resp.append(",\"severity\":");
    resp.append_int(sev);
    resp.append(",\"event_type\":");
    resp.append_json_str(et);
    resp.append(",\"created_at\":");
    resp.append_int(ts);
    resp.append(",\"payload_len\":");
    resp.append_int(static_cast<int64_t>(payload.size()));
    resp.append(",\"payload_json\":");
    resp.append_json_str(payload);
    resp.append_char('}');
    return whisk::Ok(resp.view());
}

WHISK_FUNC(ingest_event_and_rollup) {
    whisk::StrView args = WHISK_ARGS();
    int64_t tenant_id = 0;
    int64_t severity = 2;
    char et_buf[64];
    char payload_buf[2048];
    whisk::StrView event_type;
    whisk::StrView payload_json;
    if (!whisk::JsonGetInt(args, "tenant_id", tenant_id) ||
        !whisk::JsonGetStrUnescaped(args, "event_type", et_buf, sizeof(et_buf), event_type) ||
        !whisk::JsonGetStrUnescaped(args, "payload_json", payload_buf, sizeof(payload_buf), payload_json)) {
        return whisk::Error("missing ingest args");
    }
    whisk::JsonGetInt(args, "severity", severity);

    int64_t now_ms = whisk::NowMs();

    whisk::Buf<96> u_t;
    u_t.append_char('[');
    u_t.append_int(now_ms);
    u_t.append_char(',');
    u_t.append_int(tenant_id);
    u_t.append_char(']');
    if (whisk::Exec(
            "UPDATE tenants SET event_count = event_count + 1, last_seen_at = ?1 WHERE id = ?2;",
            u_t.view()) != 1) {
        return whisk::Error("tenant not found");
    }

    whisk::Buf<4096> ins;
    ins.append_char('[');
    ins.append_int(tenant_id);
    ins.append_char(',');
    ins.append_int(severity);
    ins.append_char(',');
    ins.append_json_str(event_type);
    ins.append_char(',');
    ins.append_int(now_ms);
    ins.append_char(',');
    ins.append_json_str(payload_json);
    ins.append_char(']');
    if (whisk::Exec(
            "INSERT INTO audit_events (tenant_id, severity, event_type, created_at, payload_json) "
            "VALUES (?1, ?2, ?3, ?4, ?5);",
            ins.view()) != 1) {
        return whisk::Error("insert audit_event failed");
    }

    whisk::Buf<128> resp;
    resp.append("{\"status\":\"ingested\",\"tenant_id\":");
    resp.append_int(tenant_id);
    resp.append(",\"created_at\":");
    resp.append_int(now_ms);
    resp.append_char('}');
    return whisk::Ok(resp.view());
}
