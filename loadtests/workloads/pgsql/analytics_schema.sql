DROP TABLE IF EXISTS audit_events CASCADE;
DROP TABLE IF EXISTS invoice_lines CASCADE;
DROP TABLE IF EXISTS invoices CASCADE;
DROP TABLE IF EXISTS tenants CASCADE;

CREATE TABLE tenants (
    id BIGINT PRIMARY KEY,
    slug TEXT NOT NULL,
    plan_tier BIGINT NOT NULL,
    event_count BIGINT NOT NULL,
    last_seen_at BIGINT NOT NULL,
    settings_json TEXT NOT NULL
);

CREATE TABLE invoices (
    id BIGINT PRIMARY KEY,
    tenant_id BIGINT NOT NULL,
    status BIGINT NOT NULL,
    issued_at BIGINT NOT NULL,
    meta_json TEXT NOT NULL
);
CREATE INDEX idx_invoices_tenant_id ON invoices (tenant_id, id DESC);

CREATE TABLE invoice_lines (
    id BIGINT PRIMARY KEY,
    invoice_id BIGINT NOT NULL,
    sku_code TEXT NOT NULL,
    amount_cents BIGINT NOT NULL,
    line_json TEXT NOT NULL
);
CREATE INDEX idx_invlines_invoice_id ON invoice_lines (invoice_id);

CREATE TABLE audit_events (
    id BIGSERIAL PRIMARY KEY,
    tenant_id BIGINT NOT NULL,
    severity BIGINT NOT NULL,
    event_type TEXT NOT NULL,
    created_at BIGINT NOT NULL,
    payload_json TEXT NOT NULL
);
CREATE INDEX idx_audit_tenant_ts ON audit_events (tenant_id, created_at DESC);

CREATE OR REPLACE FUNCTION fn_tenant_recent_events(
    p_tenant_id BIGINT,
    p_min_severity BIGINT
) RETURNS TEXT
LANGUAGE sql
STABLE
AS $$
    WITH ev AS (
        SELECT id, severity, event_type, created_at, SUBSTR(payload_json, 1, 64) AS excerpt
        FROM audit_events
        WHERE tenant_id = p_tenant_id AND severity >= p_min_severity
        ORDER BY created_at DESC
        LIMIT 20
    )
    SELECT json_build_object(
        'tenant_id', p_tenant_id,
        'count', (SELECT COUNT(*) FROM ev),
        'events', COALESCE((SELECT json_agg(row_to_json(ev)) FROM ev), '[]'::json)
    )::TEXT;
$$;

CREATE OR REPLACE FUNCTION fn_tenant_billing_summary(
    p_tenant_id BIGINT
) RETURNS TEXT
LANGUAGE sql
STABLE
AS $$
    WITH inv AS (
        SELECT i.id, i.status, i.issued_at,
               COUNT(l.id) AS line_count,
               COALESCE(SUM(l.amount_cents), 0) AS total_cents,
               COALESCE(MAX(l.amount_cents), 0) AS max_line_cents
        FROM invoices i
        JOIN invoice_lines l ON l.invoice_id = i.id
        WHERE i.tenant_id = p_tenant_id
        GROUP BY i.id, i.status, i.issued_at
        ORDER BY i.id DESC
        LIMIT 10
    )
    SELECT json_build_object(
        'tenant_id', p_tenant_id,
        'invoice_count', (SELECT COUNT(*) FROM inv),
        'invoices', COALESCE((SELECT json_agg(row_to_json(inv)) FROM inv), '[]'::json)
    )::TEXT;
$$;

CREATE OR REPLACE FUNCTION fn_fetch_event_detail(
    p_event_id BIGINT
) RETURNS TEXT
LANGUAGE plpgsql
STABLE
AS $$
DECLARE
    v_row RECORD;
BEGIN
    SELECT id, tenant_id, severity, event_type, created_at, payload_json
      INTO v_row
      FROM audit_events WHERE id = p_event_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'event not found';
    END IF;
    RETURN json_build_object(
        'id', v_row.id,
        'tenant_id', v_row.tenant_id,
        'severity', v_row.severity,
        'event_type', v_row.event_type,
        'created_at', v_row.created_at,
        'payload_len', length(v_row.payload_json),
        'payload_json', v_row.payload_json
    )::TEXT;
END;
$$;

CREATE OR REPLACE FUNCTION fn_ingest_event_and_rollup(
    p_tenant_id BIGINT,
    p_severity BIGINT,
    p_event_type TEXT,
    p_payload_json TEXT
) RETURNS TEXT
LANGUAGE plpgsql
AS $$
DECLARE
    v_now_ms BIGINT := (EXTRACT(EPOCH FROM clock_timestamp()) * 1000)::BIGINT;
    v_event_count BIGINT;
BEGIN
    UPDATE tenants
       SET event_count = event_count + 1,
           last_seen_at = v_now_ms
     WHERE id = p_tenant_id
    RETURNING event_count INTO v_event_count;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'tenant not found';
    END IF;

    INSERT INTO audit_events (tenant_id, severity, event_type, created_at, payload_json)
    VALUES (p_tenant_id, p_severity, p_event_type, v_now_ms, p_payload_json);

    RETURN json_build_object(
        'status', 'ingested',
        'tenant_id', p_tenant_id,
        'event_count', v_event_count,
        'created_at', v_now_ms
    )::TEXT;
END;
$$;
