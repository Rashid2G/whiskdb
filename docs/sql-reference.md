# SQL Reference

WhiskDB v2 includes a **standalone, zero-dependency SQL frontend** implemented in `src/sql/` directly on top of the 64 KiB paged `Datastore` (with zero SQLite3 dependency).

---

## Column Types & Aliases

All column types map to WhiskDB's 9 native `ColumnType` values:

| Native Type | Accepted SQL Type Keywords (Case-Insensitive) |
|---|---|
| `Bool` | `BOOL`, `BOOLEAN` |
| `I32` | `I32`, `INT`, `INT32` |
| `I64` | `I64`, `INTEGER`, `BIGINT`, `INT64` |
| `U32` | `U32`, `UINT`, `UINT32` |
| `U64` | `U64`, `UINT64` |
| `F32` | `F32`, `FLOAT` |
| `F64` | `F64`, `DOUBLE`, `DOUBLE PRECISION`, `REAL` |
| `String` | `STRING`, `TEXT`, `VARCHAR`, `VARCHAR(N)` |
| `Bytes` | `BYTES`, `BLOB`, `BYTEA` |

### Literals & Identifiers

- **Integers**: Decimal (`42`, `-7`) or hex (`0xFF`).
- **Floats**: `3.14`, `1e-5`.
- **Strings**: Single-quoted (`'hello'`, escape quotes with `''`).
- **Blobs**: `X'deadbeef'` or `x'0102'`.
- **Booleans / Null**: `TRUE`, `FALSE`, `NULL`.
- **Quoted Identifiers**: `"my col"` or `` `my col` ``.

---

## DDL (Schema Management)

### `CREATE TABLE`

```sql
CREATE TABLE [IF NOT EXISTS] table_name (
    id U64 PRIMARY KEY AUTO_INCREMENT,
    email STRING NOT NULL UNIQUE,
    score F64 NULL,
    PRIMARY KEY (id),        -- optional table-level single-column PK
    UNIQUE (email)           -- optional table-level single-column UNIQUE
);
```

- Column constraints: `PRIMARY KEY`, `AUTO_INCREMENT`, `NOT NULL`, `NULL`, `UNIQUE`.
- Passing `0` (or omitting an `AUTO_INCREMENT` column in `INSERT`) assigns the next sequence ID.

### `DROP TABLE`

```sql
DROP TABLE [IF EXISTS] table_name;
```

### `CREATE INDEX` & `DROP INDEX`

```sql
CREATE [UNIQUE] INDEX [IF NOT EXISTS] idx_name
    ON table_name (col_name) [USING BTREE | HASH | DIRECT];

DROP INDEX [IF EXISTS] idx_name [ON table_name];
```

- `USING` may appear either before `(col_name)` or after `(col_name)`.

### `ALTER TABLE`

```sql
ALTER TABLE table_name ADD [COLUMN] col_name col_type [NULL | NOT NULL] [DEFAULT expr];
ALTER TABLE table_name DROP [COLUMN] col_name;
ALTER TABLE table_name RENAME TO new_table_name;
ALTER TABLE table_name RENAME [COLUMN] old_col_name TO new_col_name;
```

### `TRUNCATE`

```sql
TRUNCATE [TABLE] table_name;
```

---

## DML (Data Manipulation)

### `INSERT`

```sql
INSERT INTO table_name [(col1, col2, ...)]
VALUES (val1, val2, ...), (val3, val4, ...);
```

### `UPDATE`

```sql
UPDATE table_name [alias]
SET col1 = expr1, col2 = expr2
[WHERE predicate];
```

### `DELETE`

```sql
DELETE FROM table_name [alias]
[WHERE predicate];
```

---

## DQL (Queries, Expressions & Aggregates)

### `SELECT`

```sql
SELECT [DISTINCT] select_item [AS alias], ...
[FROM table_name [alias]]
[WHERE predicate]
[ORDER BY expr [ASC | DESC] [NULLS FIRST | NULLS LAST], ...]
[LIMIT n]
[OFFSET n];
```

- `SELECT` without `FROM` evaluates constant expressions (e.g. `SELECT 1 + 2 AS total;`).
- `ORDER BY` supports column names, `SELECT` aliases, expressions, and 1-based column ordinals.
- `LIMIT` and `OFFSET` may appear in either order.

### Expressions & Operators

- **Arithmetic**: `+`, `-`, `*`, `/`, `%`, unary `+` / `-`
- **String concatenation**: `||`
- **Comparison**: `=`, `!=`, `<>`, `<`, `<=`, `>`, `>=`
- **Logical**: `AND`, `OR`, `NOT` (3-valued SQL logic with `NULL`)
- **Predicates**: `IS [NOT] NULL`, `[NOT] LIKE` (`%` and `_` wildcards), `[NOT] IN (v1, v2, ...)`, `[NOT] BETWEEN lo AND hi`

### Aggregate Functions

Supported in `SELECT` over an entire table (or filtered `WHERE` subset):

- `COUNT(*)`
- `COUNT([DISTINCT] expr)`
- `SUM([DISTINCT] expr)`
- `MIN([DISTINCT] expr)`
- `MAX([DISTINCT] expr)`
- `AVG([DISTINCT] expr)`

---

## Introspection & Query Plans (`SHOW`, `DESCRIBE`, `EXPLAIN`)

| Statement | Output |
|---|---|
| `SHOW TABLES;` | Lists `id`, `name`, `rows`, `columns`, `indexes` for all user tables. |
| `SHOW SYSTEM TABLES;` | Lists engine-managed system tables (currently `_whisk_modules`). |
| `SHOW INDEXES [FROM \| ON] table;` | Lists `id`, `name`, `column`, `kind` for a table's indexes. |
| `SHOW CREATE TABLE table;` | Reconstructs the `CREATE TABLE` and secondary `CREATE INDEX` DDL. |
| `DESCRIBE table;` / `DESC table;` | Lists `column`, `type`, `nullable`, `primary_key`, `auto_inc`. |
| `EXPLAIN SELECT \| UPDATE \| DELETE ...;` | Shows the planner's access path (`FullTableScan`, `IndexPoint`, `IndexRange`), index predicate, residual filter, projection/aggregate, sort, and limit steps. |

---

## System Tables (`_whisk_modules`)

WhiskDB exposes a live, engine-managed system table named `_whisk_modules` (`table_id = 0xFFFF0000`, primary key index `pk__whisk_modules` with `index_id = 0xFFFF0001` on `name`) that stays synchronized with published WASM modules across publish, put, update, delete, recovery, and tick-schedule changes.

- **Read & Introspection**: `SHOW SYSTEM TABLES;`, `DESCRIBE _whisk_modules;`, `SHOW INDEXES FROM _whisk_modules;`, `SHOW CREATE TABLE _whisk_modules;`, `SELECT ... FROM _whisk_modules ...;`, and `EXPLAIN SELECT ... FROM _whisk_modules;`.
- **DML Writes** *(require admin auth when `admin_token` is configured)*:
  - `INSERT INTO _whisk_modules (name, wasm_bytes) VALUES ('mod', X'...');` (create-only)
  - `UPDATE _whisk_modules SET wasm_bytes = X'...' WHERE name = 'mod';` (update-only)
  - `DELETE FROM _whisk_modules WHERE name = 'mod';`
- **DDL Protection**: `DROP TABLE`, `ALTER TABLE`, `TRUNCATE`, `CREATE INDEX`, and `DROP INDEX` on `_whisk_modules` are rejected with `AccessDenied`.

---

## Zero-Overhead Isolation & Build Flag

The SQL frontend lives entirely in `src/sql/` and interacts only with `Datastore`'s public API:

- **Zero runtime overhead for WASM / direct WBIN**: Direct binary CRUD (`0x10`–`0x17`) and WASM calls (`0x21`) never touch the SQL lexer, parser, or planner.
- **Compile-time opt-out**: Define `-DWHISKDB_DISABLE_SQL` (see `include/engine.hpp`) to omit `SqlFrontend` completely from embedded `libwhiskdb` builds.

---

## Intentional Non-Goals

To keep the core engine lean, deterministic, and focused on single-table reactive state + co-located WASM compute, the SQL frontend intentionally does **not** implement:

- `JOIN`s, subqueries, CTEs (`WITH`), `UNION` / set operations, or window functions
- `GROUP BY` / `HAVING`
- Foreign keys or `CHECK` constraints
- Multi-column `PRIMARY KEY`, `UNIQUE`, or secondary indexes
- `ON CONFLICT` / `UPSERT` or `RETURNING` clauses
- `BEGIN` / `COMMIT` / `ROLLBACK` SQL transaction blocks (each `SqlQuery` request executes atomically)
