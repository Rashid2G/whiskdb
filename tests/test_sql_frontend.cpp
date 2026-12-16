#include "client/whisk_client.hpp"
#include "engine.hpp"
#include "network/server.hpp"
#include "sql/sql_frontend.hpp"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <variant>
#include <vector>

using namespace database;

namespace {

std::string ExplainText(const SqlResult& r) {
    std::string joined;
    for (const auto& row : r.rows) {
        for (const auto& v : row) {
            if (const auto* s = std::get_if<std::string>(&v)) {
                joined += *s;
                joined += " | ";
            }
        }
    }
    return joined;
}

void TestSqlEmbeddedAndRestart() {
    const auto dir = std::filesystem::temp_directory_path() / "whiskdb_v2_sql_frontend_test";
    std::filesystem::remove_all(dir);

    {
        auto eng_res = Engine::Open(EngineOptions{
            .data_dir = dir,
            .durability = DurabilityMode::Strict,
        });
        assert(eng_res.has_value());
        auto& eng = **eng_res;

        // 1. CREATE TABLE [IF NOT EXISTS] with all 9 types + SQL aliases + PK + AUTO_INCREMENT + NOT NULL/NULL + UNIQUE
        auto ct = eng.ExecuteSql(R"SQL(
            CREATE TABLE IF NOT EXISTS items (
                id BIGINT UNSIGNED PRIMARY KEY AUTO_INCREMENT,
                active BOOLEAN NOT NULL,
                cnt INT NOT NULL,
                delta BIGINT NOT NULL,
                flags INT UNSIGNED NOT NULL,
                ratio FLOAT NOT NULL,
                score DOUBLE NULL,
                name TEXT NOT NULL UNIQUE,
                raw BLOB NULL
            )
        )SQL");
        assert(ct.has_value());

        // Idempotent IF NOT EXISTS
        assert(eng.ExecuteSql("CREATE TABLE IF NOT EXISTS items (id U64 PRIMARY KEY)").has_value());

        // 2. Multi-row INSERT INTO, column subset, NULLs, auto_inc
        auto ins1 = eng.ExecuteSql(R"SQL(
            INSERT INTO items (active, cnt, delta, flags, ratio, score, name) VALUES
                (true, 10, -5, 1, 1.5, 90.0, 'alpha'),
                (false, 20, 15, 2, 2.5, NULL, 'beta'),
                (true, 30, 25, 3, 3.5, 70.0, 'gamma'),
                (true, 30, 35, 4, 4.5, 80.0, 'delta_item')
        )SQL");
        assert(ins1.has_value() && ins1->affected_rows == 4);

        // 3. SELECT: *, expressions, AS, WHERE (= != < <= > >= AND OR NOT IS [NOT] NULL BETWEEN IN LIKE),
        //    ORDER BY, LIMIT, OFFSET, DISTINCT, aggregates COUNT(*), COUNT(col), SUM, MIN, MAX, AVG
        {
            auto s1 = eng.ExecuteSql("SELECT * FROM items ORDER BY id ASC");
            assert(s1.has_value() && s1->rows.size() == 4);
            assert(std::get<uint64_t>(s1->rows[0][0]) == 1);
            assert(std::get<uint64_t>(s1->rows[3][0]) == 4);

            auto s2 = eng.ExecuteSql(
                "SELECT id, cnt + 5 AS cnt_plus, name FROM items "
                "WHERE active = true AND cnt >= 10 AND delta != 0 AND score IS NOT NULL "
                "AND cnt BETWEEN 10 AND 30 AND name IN ('alpha', 'gamma', 'delta_item') "
                "AND name LIKE '%a%' AND NOT (flags = 99) "
                "ORDER BY cnt DESC, id ASC LIMIT 2 OFFSET 1");
            assert(s2.has_value() && s2->rows.size() == 2);
            // cnt=30 rows are id=3 ('gamma') and id=4 ('delta_item'), sorted by id ASC -> offset 1 gives id=4, then id=1?
            // Wait: cnt=30 rows: id=3,4; cnt=10: id=1. Ordered by cnt DESC, id ASC: id=3, id=4, id=1.
            // LIMIT 2 OFFSET 1 => id=4, id=1.
            assert(std::get<uint64_t>(s2->rows[0][0]) == 4);
            assert(std::get<uint64_t>(s2->rows[1][0]) == 1);

            auto s_null = eng.ExecuteSql("SELECT id FROM items WHERE score IS NULL");
            assert(s_null.has_value() && s_null->rows.size() == 1);
            assert(std::get<uint64_t>(s_null->rows[0][0]) == 2);

            auto s_dist = eng.ExecuteSql("SELECT DISTINCT cnt FROM items ORDER BY cnt ASC");
            assert(s_dist.has_value() && s_dist->rows.size() == 3);

            auto s_agg = eng.ExecuteSql(
                "SELECT COUNT(*), COUNT(score), SUM(cnt), MIN(cnt), MAX(cnt), AVG(score) FROM items");
            assert(s_agg.has_value() && s_agg->rows.size() == 1);
            assert(std::get<int64_t>(s_agg->rows[0][0]) == 4 || std::get<uint64_t>(s_agg->rows[0][0]) == 4);
            assert(std::get<int64_t>(s_agg->rows[0][1]) == 3 || std::get<uint64_t>(s_agg->rows[0][1]) == 3);
            assert(std::abs(std::get<double>(s_agg->rows[0][5]) - 80.0) < 1e-6);
        }

        // 4. UPDATE ... SET ... WHERE ... and DELETE FROM ... WHERE ...
        {
            auto u = eng.ExecuteSql("UPDATE items SET score = 95.5 WHERE name = 'beta'");
            assert(u.has_value() && u->affected_rows == 1);

            auto d = eng.ExecuteSql("DELETE FROM items WHERE id = 4");
            assert(d.has_value() && d->affected_rows == 1);

            auto chk = eng.ExecuteSql("SELECT COUNT(*) FROM items");
            assert(chk.has_value() && chk->rows.size() == 1);
        }

        // 5. CREATE [UNIQUE] INDEX & DROP INDEX + EXPLAIN index selection
        assert(eng.ExecuteSql("CREATE INDEX idx_cnt ON items (cnt) USING BTREE").has_value());
        assert(eng.ExecuteSql("CREATE INDEX idx_flags ON items (flags) USING HASH").has_value());

        {
            auto ex_pk = eng.ExecuteSql("EXPLAIN SELECT * FROM items WHERE id = 1");
            assert(ex_pk.has_value());
            assert(ExplainText(*ex_pk).find("UniqueDirect") != std::string::npos);

            auto ex_hash = eng.ExecuteSql("EXPLAIN SELECT * FROM items WHERE flags = 2");
            assert(ex_hash.has_value());
            assert(ExplainText(*ex_hash).find("Hash") != std::string::npos);

            auto ex_btree = eng.ExecuteSql("EXPLAIN SELECT * FROM items WHERE cnt >= 20");
            assert(ex_btree.has_value());
            assert(ExplainText(*ex_btree).find("BTree") != std::string::npos);

            auto ex_full = eng.ExecuteSql("EXPLAIN SELECT * FROM items WHERE delta > 0");
            assert(ex_full.has_value());
            assert(ExplainText(*ex_full).find("Full Table Scan") != std::string::npos);
        }

        assert(eng.ExecuteSql("DROP INDEX idx_flags ON items").has_value());

        // 6. SHOW TABLES, DESCRIBE, SHOW INDEXES, SHOW CREATE TABLE
        assert(eng.ExecuteSql("SHOW TABLES").has_value());
        assert(eng.ExecuteSql("DESCRIBE items").has_value());
        assert(eng.ExecuteSql("SHOW INDEXES FROM items").has_value());
        assert(eng.ExecuteSql("SHOW CREATE TABLE items").has_value());

        // 7. ALTER TABLE (ADD COLUMN, DROP COLUMN, RENAME COLUMN, RENAME TO)
        assert(eng.ExecuteSql("ALTER TABLE items ADD COLUMN tier INT DEFAULT 7").has_value());
        assert(eng.ExecuteSql("ALTER TABLE items DROP COLUMN raw").has_value());
        assert(eng.ExecuteSql("ALTER TABLE items RENAME COLUMN name TO title").has_value());
        assert(eng.ExecuteSql("ALTER TABLE items RENAME TO catalog_items").has_value());

        // 8. Multi-statement `;` atomic rollback on error
        {
            auto bad_batch = eng.ExecuteSql(
                "INSERT INTO catalog_items (active, cnt, delta, flags, ratio, score, title) "
                "VALUES (true, 99, 1, 9, 1.0, 1.0, 'omega');"
                "INSERT INTO nonexistent_tbl (id) VALUES (1);");
            assert(!bad_batch.has_value());
            auto chk = eng.ExecuteSql("SELECT * FROM catalog_items WHERE title = 'omega'");
            assert(chk.has_value() && chk->rows.empty());
        }
    }

    // Reopen from WAL and verify ALTER TABLE persisted
    {
        auto eng2_res = Engine::Open(EngineOptions{
            .data_dir = dir,
            .durability = DurabilityMode::Strict,
        });
        assert(eng2_res.has_value());
        auto& eng2 = **eng2_res;

        auto sel = eng2.ExecuteSql("SELECT id, title, tier FROM catalog_items ORDER BY id ASC");
        assert(sel.has_value() && sel->rows.size() == 3);
        assert(std::get<std::string>(sel->rows[0][1]) == "alpha");
        assert(std::get<int32_t>(sel->rows[0][2]) == 7);

        // TRUNCATE TABLE & DROP TABLE
        assert(eng2.ExecuteSql("TRUNCATE TABLE catalog_items").has_value());
        auto after_trunc = eng2.ExecuteSql("SELECT * FROM catalog_items");
        assert(after_trunc.has_value() && after_trunc->rows.empty());

        assert(eng2.ExecuteSql("DROP TABLE catalog_items").has_value());
        assert(!eng2.ExecuteSql("SELECT * FROM catalog_items").has_value());
    }

    std::filesystem::remove_all(dir);
}

void TestSqlOverLiveTcpClient() {
    auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
    assert(eng_res.has_value());
    Server srv("127.0.0.1", 0, **eng_res);
    assert(srv.Start().has_value());

    WhiskClient cli;
    assert(cli.Connect("127.0.0.1", srv.Port()).has_value());

    assert(cli.ExecuteSql(
        "CREATE TABLE players (id U64 PRIMARY KEY AUTO_INCREMENT, nick TEXT NOT NULL, hp I32 NOT NULL)")
        .has_value());
    assert(cli.ExecuteSql("INSERT INTO players (nick, hp) VALUES ('alice', 100), ('bob', 80)").has_value());

    auto res = cli.ExecuteSql("SELECT id, nick, hp FROM players WHERE hp >= 80 ORDER BY hp DESC");
    assert(res.has_value());
    assert(res->kind == SqlResultKind::Rows);
    assert(res->rows.size() == 2);
    assert(std::get<std::string>(res->rows[0][1]) == "alice");
    assert(std::get<int32_t>(res->rows[1][2]) == 80);

    cli.Close();
    srv.Stop();
}

} // namespace

int main() {
    TestSqlEmbeddedAndRestart();
    TestSqlOverLiveTcpClient();
    std::cout << "All test_sql_frontend tests passed!\n";
    return 0;
}
