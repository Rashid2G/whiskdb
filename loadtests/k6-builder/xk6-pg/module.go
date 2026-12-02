package pg

import (
	"context"
	"math"
	"sync"
	"time"

	"github.com/jackc/pgx/v5"
	"go.k6.io/k6/js/modules"
)

func init() {
	modules.Register("k6/x/pg", new(RootModule))
}

type RootModule struct{}

func (*RootModule) NewModuleInstance(vu modules.VU) modules.Instance {
	return &ModuleInstance{vu: vu}
}

type ModuleInstance struct {
	vu modules.VU
}

func (m *ModuleInstance) Exports() modules.Exports {
	return modules.Exports{
		Default: m,
	}
}

type QueryResult struct {
	Ok           bool    `js:"ok"`
	DurationMs   float64 `js:"durationMs"`
	RowCount     int     `js:"rowCount"`
	RowsAffected int64   `js:"rowsAffected"`
	Text         string  `js:"text"`
	Error        string  `js:"error"`
}

type DB struct {
	connStr string
	mu      sync.Mutex
	conn    *pgx.Conn
}

func (m *ModuleInstance) Connect(connStr string) (*DB, error) {
	db := &DB{connStr: connStr}
	if err := db.dial(); err != nil {
		return nil, err
	}
	return db, nil
}

func (d *DB) dial() error {
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	if d.conn != nil {
		_ = d.conn.Close(ctx)
		d.conn = nil
	}
	cfg, err := pgx.ParseConfig(d.connStr)
	if err != nil {
		return err
	}
	cfg.DefaultQueryExecMode = pgx.QueryExecModeCacheStatement
	conn, err := pgx.ConnectConfig(ctx, cfg)
	if err != nil {
		return err
	}
	d.conn = conn
	return nil
}

func normalizeParams(params []any) []any {
	if len(params) == 0 {
		return nil
	}
	out := make([]any, len(params))
	for i, p := range params {
		if f, ok := p.(float64); ok {
			if !math.IsNaN(f) && !math.IsInf(f, 0) && math.Trunc(f) == f && f >= math.MinInt64 && f <= math.MaxInt64 {
				out[i] = int64(f)
				continue
			}
		}
		out[i] = p
	}
	return out
}

func (d *DB) Query(sql string, params []any) QueryResult {
	start := time.Now()
	d.mu.Lock()
	defer d.mu.Unlock()

	if d.conn == nil || d.conn.IsClosed() {
		if err := d.dial(); err != nil {
			return QueryResult{Ok: false, DurationMs: time.Since(start).Seconds() * 1000.0, Error: err.Error()}
		}
	}

	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()

	rows, err := d.conn.Query(ctx, sql, normalizeParams(params)...)
	if err != nil {
		return QueryResult{Ok: false, DurationMs: time.Since(start).Seconds() * 1000.0, Error: err.Error()}
	}
	defer rows.Close()

	count := 0
	for rows.Next() {
		count++
	}
	if err := rows.Err(); err != nil {
		return QueryResult{Ok: false, DurationMs: time.Since(start).Seconds() * 1000.0, Error: err.Error()}
	}
	return QueryResult{Ok: true, DurationMs: time.Since(start).Seconds() * 1000.0, RowCount: count}
}

func (d *DB) QueryText(sql string, params []any) QueryResult {
	start := time.Now()
	d.mu.Lock()
	defer d.mu.Unlock()

	if d.conn == nil || d.conn.IsClosed() {
		if err := d.dial(); err != nil {
			return QueryResult{Ok: false, DurationMs: time.Since(start).Seconds() * 1000.0, Error: err.Error()}
		}
	}

	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()

	var text string
	err := d.conn.QueryRow(ctx, sql, normalizeParams(params)...).Scan(&text)
	durMs := time.Since(start).Seconds() * 1000.0
	if err != nil {
		return QueryResult{Ok: false, DurationMs: durMs, Error: err.Error()}
	}
	return QueryResult{Ok: true, DurationMs: durMs, RowCount: 1, Text: text}
}

func (d *DB) Exec(sql string, params []any) QueryResult {
	start := time.Now()
	d.mu.Lock()
	defer d.mu.Unlock()

	if d.conn == nil || d.conn.IsClosed() {
		if err := d.dial(); err != nil {
			return QueryResult{Ok: false, DurationMs: time.Since(start).Seconds() * 1000.0, Error: err.Error()}
		}
	}

	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()

	tag, err := d.conn.Exec(ctx, sql, normalizeParams(params)...)
	if err != nil {
		return QueryResult{Ok: false, DurationMs: time.Since(start).Seconds() * 1000.0, Error: err.Error()}
	}
	return QueryResult{Ok: true, DurationMs: time.Since(start).Seconds() * 1000.0, RowsAffected: tag.RowsAffected()}
}

func (d *DB) Close() error {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.conn != nil {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		err := d.conn.Close(ctx)
		d.conn = nil
		return err
	}
	return nil
}
