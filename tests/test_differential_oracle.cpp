#include "engine.hpp"
#include "store/datastore.hpp"
#include "store/index.hpp"
#include "store/schema.hpp"
#include "store/table.hpp"
#include "store/types.hpp"
#include "store/wbin.hpp"

#ifndef WHISKDB_DISABLE_SQL
#include "sql/sql_frontend.hpp"
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <variant>
#include <vector>

using namespace database;

namespace {

// ============================================================================
// Configuration & Diagnostics
// ============================================================================

struct OracleConfig {
    uint64_t seed{0x574849534B444201ULL};
    size_t ops{400};
};

uint64_t ParseU64(std::string_view s, const char* label) {
    if (s.empty()) {
        std::cerr << "[differential_oracle] invalid empty value for " << label << "\n";
        std::exit(2);
    }
    char* end = nullptr;
    std::string tmp(s);
    unsigned long long v = std::strtoull(tmp.c_str(), &end, 10);
    if (!end || *end != '\0') {
        std::cerr << "[differential_oracle] invalid integer for " << label << ": " << s << "\n";
        std::exit(2);
    }
    return static_cast<uint64_t>(v);
}

OracleConfig ParseConfig(int argc, char** argv) {
    OracleConfig cfg;
    if (const char* env_seed = std::getenv("WHISKDB_ORACLE_SEED"); env_seed && *env_seed) {
        cfg.seed = ParseU64(env_seed, "WHISKDB_ORACLE_SEED");
    }
    if (const char* env_ops = std::getenv("WHISKDB_ORACLE_OPS"); env_ops && *env_ops) {
        cfg.ops = static_cast<size_t>(ParseU64(env_ops, "WHISKDB_ORACLE_OPS"));
    }

    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg.starts_with("--seed=")) {
            cfg.seed = ParseU64(arg.substr(7), "--seed");
        } else if (arg == "--seed" && i + 1 < argc) {
            cfg.seed = ParseU64(argv[++i], "--seed");
        } else if (arg.starts_with("--ops=")) {
            cfg.ops = static_cast<size_t>(ParseU64(arg.substr(6), "--ops"));
        } else if (arg == "--ops" && i + 1 < argc) {
            cfg.ops = static_cast<size_t>(ParseU64(argv[++i], "--ops"));
        }
    }
    return cfg;
}

[[noreturn]] void OracleFail(const char* phase, size_t step, const std::string& msg) {
    std::cerr << "[differential_oracle] FAILURE in " << phase << " (step " << step << "): " << msg << "\n";
    std::cerr.flush();
    std::abort();
}

#define ORACLE_CHECK(cond, phase, step, msg)             \
    do {                                                 \
        if (!(cond)) {                                   \
            OracleFail((phase), (step), (msg));          \
        }                                                \
    } while (false)

// ============================================================================
// RAII Temporary Directory Guard
// ============================================================================

class TempDirGuard {
public:
    TempDirGuard(uint64_t seed, std::string_view tag) {
        std::string name = std::format("whiskdb_diff_oracle_{}_{}_{}",
                                       static_cast<unsigned long long>(seed),
                                       static_cast<long long>(::getpid()),
                                       tag);
        path_ = std::filesystem::temp_directory_path() / name;
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_, ec);
    }

    ~TempDirGuard() noexcept {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;

    const std::filesystem::path& Path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

// ============================================================================
// Part 1: Datastore & Persistence Differential Oracle (All 5 Index Types)
// ============================================================================

struct StoreRow {
    uint64_t id{0};                        // col 0: U64 PK (UniqueDirect)
    std::optional<int64_t> u_hash;         // col 1: I64 nullable (UniqueHash)
    std::optional<std::string> h_tag;      // col 2: String nullable (Hash)
    std::optional<int64_t> u_btree;        // col 3: I64 nullable (UniqueBTree)
    std::optional<int64_t> b_score;        // col 4: I64 nullable (BTree)
    std::optional<std::string> payload;    // col 5: String nullable (non-indexed)

    bool operator==(const StoreRow&) const = default;
};

std::string FormatStoreRow(const StoreRow& r) {
    auto fmt_i64 = [](const std::optional<int64_t>& v) -> std::string {
        return v ? std::to_string(*v) : "NULL";
    };
    auto fmt_str = [](const std::optional<std::string>& v) -> std::string {
        if (!v) return "NULL";
        if (v->size() > 24) return std::format("'{}...'({})", v->substr(0, 16), v->size());
        return std::format("'{}'", *v);
    };
    return std::format("{{id={}, u_hash={}, h_tag={}, u_btree={}, b_score={}, payload={}}}",
                       r.id, fmt_i64(r.u_hash), fmt_str(r.h_tag),
                       fmt_i64(r.u_btree), fmt_i64(r.b_score), fmt_str(r.payload));
}

std::vector<ColumnDef> MakeStoreColumns() {
    return {
        ColumnDef{"id",      ColumnType::U64,    false, true,  false},
        ColumnDef{"u_hash",  ColumnType::I64,    true,  false, false},
        ColumnDef{"h_tag",   ColumnType::String, true,  false, false},
        ColumnDef{"u_btree", ColumnType::I64,    true,  false, false},
        ColumnDef{"b_score", ColumnType::I64,    true,  false, false},
        ColumnDef{"payload", ColumnType::String, true,  false, false},
    };
}

std::vector<IndexDef> MakeStoreExtraIndexes() {
    return {
        IndexDef{kInvalidIndexId, "idx_u_hash",  1, IndexKind::UniqueHash},
        IndexDef{kInvalidIndexId, "idx_h_tag",   2, IndexKind::Hash},
        IndexDef{kInvalidIndexId, "idx_u_btree", 3, IndexKind::UniqueBTree},
        IndexDef{kInvalidIndexId, "idx_b_score", 4, IndexKind::BTree},
    };
}

struct StoreIndexIds {
    IndexId pk_direct{kInvalidIndexId};
    IndexId u_hash{kInvalidIndexId};
    IndexId h_tag{kInvalidIndexId};
    IndexId u_btree{kInvalidIndexId};
    IndexId b_score{kInvalidIndexId};
};

StoreIndexIds ResolveAndVerifyStoreIndexes(const Datastore& ds, TableId tid, const char* phase, size_t step) {
    const Table* tbl = ds.GetTable(tid);
    ORACLE_CHECK(tbl != nullptr, phase, step, "Table missing");
    ORACLE_CHECK(tbl->Schema().primary_key_index.has_value(), phase, step, "Missing PK index");

    StoreIndexIds ids;
    ids.pk_direct = *tbl->Schema().primary_key_index;
    auto u_hash = ds.FindIndexId(tid, "idx_u_hash");
    auto h_tag = ds.FindIndexId(tid, "idx_h_tag");
    auto u_btree = ds.FindIndexId(tid, "idx_u_btree");
    auto b_score = ds.FindIndexId(tid, "idx_b_score");
    ORACLE_CHECK(u_hash && h_tag && u_btree && b_score, phase, step, "Missing secondary index");
    ids.u_hash = *u_hash;
    ids.h_tag = *h_tag;
    ids.u_btree = *u_btree;
    ids.b_score = *b_score;

    // Verify all 5 index kinds are physically represented
    ORACLE_CHECK(tbl->GetIndexById(ids.pk_direct)->Def().kind == IndexKind::UniqueDirect,
                 phase, step, "PK index is not UniqueDirect");
    ORACLE_CHECK(tbl->GetIndexById(ids.u_hash)->Def().kind == IndexKind::UniqueHash,
                 phase, step, "idx_u_hash is not UniqueHash");
    ORACLE_CHECK(tbl->GetIndexById(ids.h_tag)->Def().kind == IndexKind::Hash,
                 phase, step, "idx_h_tag is not Hash");
    ORACLE_CHECK(tbl->GetIndexById(ids.u_btree)->Def().kind == IndexKind::UniqueBTree,
                 phase, step, "idx_u_btree is not UniqueBTree");
    ORACLE_CHECK(tbl->GetIndexById(ids.b_score)->Def().kind == IndexKind::BTree,
                 phase, step, "idx_b_score is not BTree");
    return ids;
}

std::vector<uint8_t> EncodeStoreRow(const TableSchema& schema, const StoreRow& r, const char* phase, size_t step) {
    std::vector<Value> vals(6);
    vals[0] = Value{r.id};
    vals[1] = r.u_hash ? Value{*r.u_hash} : Value{std::monostate{}};
    vals[2] = r.h_tag ? Value{*r.h_tag} : Value{std::monostate{}};
    vals[3] = r.u_btree ? Value{*r.u_btree} : Value{std::monostate{}};
    vals[4] = r.b_score ? Value{*r.b_score} : Value{std::monostate{}};
    vals[5] = r.payload ? Value{*r.payload} : Value{std::monostate{}};

    auto res = EncodeRowValuesToWbin(schema, vals);
    ORACLE_CHECK(res.has_value(), phase, step, "EncodeRowValuesToWbin failed: " + res.error().ToString());
    return std::move(*res);
}

StoreRow DecodeStoreRow(const TableSchema& schema, std::span<const uint8_t> wbin, const char* phase, size_t step) {
    auto res = DecodeWbinRowToValues(schema, wbin);
    ORACLE_CHECK(res.has_value(), phase, step, "DecodeWbinRowToValues failed: " + res.error().ToString());
    ORACLE_CHECK(res->size() == 6, phase, step, "Decoded row column count != 6");

    StoreRow r;
    r.id = std::get<uint64_t>((*res)[0]);
    if (!std::holds_alternative<std::monostate>((*res)[1])) r.u_hash = std::get<int64_t>((*res)[1]);
    if (!std::holds_alternative<std::monostate>((*res)[2])) r.h_tag = std::get<std::string>((*res)[2]);
    if (!std::holds_alternative<std::monostate>((*res)[3])) r.u_btree = std::get<int64_t>((*res)[3]);
    if (!std::holds_alternative<std::monostate>((*res)[4])) r.b_score = std::get<int64_t>((*res)[4]);
    if (!std::holds_alternative<std::monostate>((*res)[5])) r.payload = std::get<std::string>((*res)[5]);
    return r;
}

enum class StoreUpdateOutcome : uint8_t {
    Updated,
    NotFound,
    UniqueConflict,
};

/// Obviously-correct reference model using std::map + full linear scan.
class StoreModel {
public:
    void BeginTx() {
        tx_view_ = committed_;
    }

    void CommitTx() {
        if (tx_view_) {
            committed_ = std::move(*tx_view_);
            tx_view_.reset();
        }
    }

    void RollbackTx() {
        tx_view_.reset();
    }

    bool InTx() const noexcept { return tx_view_.has_value(); }

    const std::map<uint64_t, StoreRow>& Active() const noexcept {
        return tx_view_ ? *tx_view_ : committed_;
    }

    void Clear() {
        MutableActive().clear();
    }

    bool Insert(const StoreRow& row) {
        auto& m = MutableActive();
        if (WouldViolateUnique(m, row, std::nullopt)) {
            return false;
        }
        m.emplace(row.id, row);
        return true;
    }

    /// col_id must be one of {0 (id), 1 (u_hash), 3 (u_btree)}.
    StoreUpdateOutcome UpdateByUnique(ColId col_id, const StoreRow& row) {
        auto& m = MutableActive();
        std::optional<uint64_t> target_pk;

        if (col_id == 0) {
            if (m.contains(row.id)) target_pk = row.id;
        } else if (col_id == 1) {
            if (!row.u_hash) return StoreUpdateOutcome::NotFound;
            for (const auto& [pk, existing] : m) {
                if (existing.u_hash && *existing.u_hash == *row.u_hash) {
                    target_pk = pk;
                    break;
                }
            }
        } else if (col_id == 3) {
            if (!row.u_btree) return StoreUpdateOutcome::NotFound;
            for (const auto& [pk, existing] : m) {
                if (existing.u_btree && *existing.u_btree == *row.u_btree) {
                    target_pk = pk;
                    break;
                }
            }
        }

        if (!target_pk) return StoreUpdateOutcome::NotFound;
        if (WouldViolateUnique(m, row, *target_pk)) {
            return StoreUpdateOutcome::UniqueConflict;
        }

        m.erase(*target_pk);
        m.emplace(row.id, row);
        return StoreUpdateOutcome::Updated;
    }

    uint32_t DeleteByPoint(ColId col_id, const KeyView& key) {
        if (key.is_null) return 0;
        auto& m = MutableActive();
        std::vector<uint64_t> to_erase;
        for (const auto& [pk, r] : m) {
            if (MatchesPoint(r, col_id, key)) to_erase.push_back(pk);
        }
        for (uint64_t pk : to_erase) m.erase(pk);
        return static_cast<uint32_t>(to_erase.size());
    }

    uint32_t DeleteByRange(ColId col_id, const KeyView* lo, bool lo_inc, const KeyView* hi, bool hi_inc) {
        if ((lo && lo->is_null) || (hi && hi->is_null)) return 0;
        auto& m = MutableActive();
        std::vector<uint64_t> to_erase;
        for (const auto& [pk, r] : m) {
            if (MatchesRange(r, col_id, lo, lo_inc, hi, hi_inc)) to_erase.push_back(pk);
        }
        for (uint64_t pk : to_erase) m.erase(pk);
        return static_cast<uint32_t>(to_erase.size());
    }

    std::vector<StoreRow> PointLookup(ColId col_id, const KeyView& key) const {
        std::vector<StoreRow> out;
        if (key.is_null) return out;
        for (const auto& [pk, r] : Active()) {
            (void)pk;
            if (MatchesPoint(r, col_id, key)) out.push_back(r);
        }
        return out; // Active() is std::map keyed by id -> already sorted by id
    }

    std::vector<StoreRow> RangeLookup(ColId col_id,
                                      const KeyView* lo, bool lo_inc,
                                      const KeyView* hi, bool hi_inc) const {
        std::vector<StoreRow> out;
        if ((lo && lo->is_null) || (hi && hi->is_null)) return out;
        for (const auto& [pk, r] : Active()) {
            (void)pk;
            if (MatchesRange(r, col_id, lo, lo_inc, hi, hi_inc)) out.push_back(r);
        }
        return out;
    }

private:
    std::map<uint64_t, StoreRow>& MutableActive() noexcept {
        return tx_view_ ? *tx_view_ : committed_;
    }

    static bool WouldViolateUnique(const std::map<uint64_t, StoreRow>& m,
                                   const StoreRow& candidate,
                                   std::optional<uint64_t> ignore_pk) {
        for (const auto& [pk, existing] : m) {
            if (ignore_pk && pk == *ignore_pk) continue;
            if (existing.id == candidate.id) return true;
            if (candidate.u_hash && existing.u_hash && *candidate.u_hash == *existing.u_hash) return true;
            if (candidate.u_btree && existing.u_btree && *candidate.u_btree == *existing.u_btree) return true;
        }
        return false;
    }

    static bool MatchesPoint(const StoreRow& r, ColId col_id, const KeyView& key) {
        switch (col_id) {
            case 0: return r.id == key.scalar.u64;
            case 1: return r.u_hash.has_value() && *r.u_hash == key.scalar.i64;
            case 2: return r.h_tag.has_value() && *r.h_tag == key.bytes;
            case 3: return r.u_btree.has_value() && *r.u_btree == key.scalar.i64;
            case 4: return r.b_score.has_value() && *r.b_score == key.scalar.i64;
            default: return false;
        }
    }

    static bool MatchesRange(const StoreRow& r, ColId col_id,
                             const KeyView* lo, bool lo_inc,
                             const KeyView* hi, bool hi_inc) {
        if (col_id == 0) {
            const uint64_t v = r.id;
            if (lo && (lo_inc ? (v < lo->scalar.u64) : (v <= lo->scalar.u64))) return false;
            if (hi && (hi_inc ? (v > hi->scalar.u64) : (v >= hi->scalar.u64))) return false;
            return true;
        }
        std::optional<int64_t> ov;
        if (col_id == 3) ov = r.u_btree;
        else if (col_id == 4) ov = r.b_score;
        if (!ov) return false;
        const int64_t v = *ov;
        if (lo && (lo_inc ? (v < lo->scalar.i64) : (v <= lo->scalar.i64))) return false;
        if (hi && (hi_inc ? (v > hi->scalar.i64) : (v >= hi->scalar.i64))) return false;
        return true;
    }

    std::map<uint64_t, StoreRow> committed_;
    std::optional<std::map<uint64_t, StoreRow>> tx_view_;
};

std::vector<StoreRow> CollectScanPoint(const Datastore& ds, TableId tid, IndexId iid, const KeyView& key,
                                       const char* phase, size_t step) {
    std::vector<StoreRow> out;
    std::vector<uint8_t> buf;
    auto res = ds.ScanIndexPoint(tid, iid, key, [&](const Table& t, RowPointer ptr) {
        buf.clear();
        t.ReadRowWbinAppend(ptr, ds.BlobsForTable(t), buf);
        out.push_back(DecodeStoreRow(t.Schema(), buf, phase, step));
        return true;
    });
    ORACLE_CHECK(res.has_value(), phase, step, "ScanIndexPoint failed: " + res.error().ToString());
    std::sort(out.begin(), out.end(), [](const StoreRow& a, const StoreRow& b) { return a.id < b.id; });
    return out;
}

std::vector<StoreRow> CollectScanRangeAndCheckOrder(const Datastore& ds, TableId tid, IndexId iid, ColId col_id,
                                                    const KeyView* lo, bool lo_inc,
                                                    const KeyView* hi, bool hi_inc,
                                                    const char* phase, size_t step) {
    std::vector<StoreRow> out;
    std::vector<uint8_t> buf;
    auto res = ds.ScanIndexRange(tid, iid, lo, lo_inc, hi, hi_inc, [&](const Table& t, RowPointer ptr) {
        buf.clear();
        t.ReadRowWbinAppend(ptr, ds.BlobsForTable(t), buf);
        out.push_back(DecodeStoreRow(t.Schema(), buf, phase, step));
        return true;
    });
    ORACLE_CHECK(res.has_value(), phase, step, "ScanIndexRange failed: " + res.error().ToString());

    // When NOT in a tx overlay (where committed + tx_inserts are scanned in two passes),
    // ordered index range scans must yield keys in non-decreasing order.
    if (!ds.InTransaction()) {
        for (size_t i = 1; i < out.size(); ++i) {
            if (col_id == 0) {
                ORACLE_CHECK(out[i - 1].id <= out[i].id, phase, step,
                             "UniqueDirect range scan out of order");
            } else if (col_id == 3) {
                ORACLE_CHECK(out[i - 1].u_btree && out[i].u_btree && *out[i - 1].u_btree <= *out[i].u_btree,
                             phase, step, "UniqueBTree range scan out of order");
            } else if (col_id == 4) {
                ORACLE_CHECK(out[i - 1].b_score && out[i].b_score && *out[i - 1].b_score <= *out[i].b_score,
                             phase, step, "BTree range scan out of order");
            }
        }
    }

    std::sort(out.begin(), out.end(), [](const StoreRow& a, const StoreRow& b) { return a.id < b.id; });
    return out;
}

void VerifyFullStoreEquivalence(const Datastore& ds, TableId tid, const StoreIndexIds& ids,
                                const StoreModel& model, const char* phase, size_t step) {
    const Table* tbl = ds.GetTable(tid);
    ORACLE_CHECK(tbl != nullptr, phase, step, "Table missing during full verification");

    const auto& expected_map = model.Active();
    ORACLE_CHECK(ds.TableRowCount(tid) == expected_map.size(), phase, step,
                 std::format("TableRowCount mismatch: got {}, expected {}",
                             ds.TableRowCount(tid), expected_map.size()));

    // 1. Full table scan
    std::vector<StoreRow> actual_rows;
    std::vector<uint8_t> buf;
    auto scan_res = ds.ScanTable(tid, [&](const Table& t, RowPointer ptr) {
        buf.clear();
        t.ReadRowWbinAppend(ptr, ds.BlobsForTable(t), buf);
        actual_rows.push_back(DecodeStoreRow(t.Schema(), buf, phase, step));
        return true;
    });
    ORACLE_CHECK(scan_res.has_value(), phase, step, "ScanTable failed: " + scan_res.error().ToString());
    std::sort(actual_rows.begin(), actual_rows.end(),
              [](const StoreRow& a, const StoreRow& b) { return a.id < b.id; });

    std::vector<StoreRow> expected_rows;
    expected_rows.reserve(expected_map.size());
    for (const auto& [pk, r] : expected_map) {
        (void)pk;
        expected_rows.push_back(r);
    }

    ORACLE_CHECK(actual_rows.size() == expected_rows.size(), phase, step,
                 std::format("ScanTable row count mismatch: got {}, expected {}",
                             actual_rows.size(), expected_rows.size()));
    for (size_t i = 0; i < expected_rows.size(); ++i) {
        ORACLE_CHECK(actual_rows[i] == expected_rows[i], phase, step,
                     std::format("ScanTable row {} mismatch: got {}, expected {}",
                                 i, FormatStoreRow(actual_rows[i]), FormatStoreRow(expected_rows[i])));
    }

    // 2. Point lookup verification across all 5 indexes for every present row
    std::vector<uint8_t> pk_buf;
    for (const auto& r : expected_rows) {
        const bool found = ds.GetRowByPkU64Vec(tid, r.id, pk_buf);
        ORACLE_CHECK(found, phase, step, std::format("GetRowByPkU64Vec missed id={}", r.id));
        const StoreRow got_pk = DecodeStoreRow(tbl->Schema(), pk_buf, phase, step);
        ORACLE_CHECK(got_pk == r, phase, step,
                     std::format("GetRowByPkU64Vec mismatch for id={}", r.id));

        if (r.u_hash) {
            auto got = CollectScanPoint(ds, tid, ids.u_hash, KeyView::FromI64(*r.u_hash), phase, step);
            auto exp = model.PointLookup(1, KeyView::FromI64(*r.u_hash));
            ORACLE_CHECK(got == exp, phase, step, "UniqueHash full-check mismatch");
        }
        if (r.h_tag) {
            auto got = CollectScanPoint(ds, tid, ids.h_tag, KeyView::FromString(*r.h_tag), phase, step);
            auto exp = model.PointLookup(2, KeyView::FromString(*r.h_tag));
            ORACLE_CHECK(got == exp, phase, step, "Hash full-check mismatch");
        }
        if (r.u_btree) {
            auto got = CollectScanPoint(ds, tid, ids.u_btree, KeyView::FromI64(*r.u_btree), phase, step);
            auto exp = model.PointLookup(3, KeyView::FromI64(*r.u_btree));
            ORACLE_CHECK(got == exp, phase, step, "UniqueBTree full-check mismatch");
        }
        if (r.b_score) {
            auto got = CollectScanPoint(ds, tid, ids.b_score, KeyView::FromI64(*r.b_score), phase, step);
            auto exp = model.PointLookup(4, KeyView::FromI64(*r.b_score));
            ORACLE_CHECK(got == exp, phase, step, "BTree full-check mismatch");
        }
    }

    // 3. Unbounded range scan verification across all 3 ordered indexes
    {
        auto got_pk = CollectScanRangeAndCheckOrder(ds, tid, ids.pk_direct, 0, nullptr, true, nullptr, true, phase, step);
        auto exp_pk = model.RangeLookup(0, nullptr, true, nullptr, true);
        ORACLE_CHECK(got_pk == exp_pk, phase, step, "UniqueDirect unbounded range scan mismatch");

        auto got_ub = CollectScanRangeAndCheckOrder(ds, tid, ids.u_btree, 3, nullptr, true, nullptr, true, phase, step);
        auto exp_ub = model.RangeLookup(3, nullptr, true, nullptr, true);
        ORACLE_CHECK(got_ub == exp_ub, phase, step, "UniqueBTree unbounded range scan mismatch");

        auto got_bt = CollectScanRangeAndCheckOrder(ds, tid, ids.b_score, 4, nullptr, true, nullptr, true, phase, step);
        auto exp_bt = model.RangeLookup(4, nullptr, true, nullptr, true);
        ORACLE_CHECK(got_bt == exp_bt, phase, step, "BTree unbounded range scan mismatch");
    }
}

class StoreGenerator {
public:
    explicit StoreGenerator(uint64_t seed) : rng_(seed) {}

    uint64_t RandomPk() {
        // Keep PKs in a compact domain [1..80] to drive high collision, update, and range-scan density.
        return std::uniform_int_distribution<uint64_t>(1, 80)(rng_);
    }

    std::optional<int64_t> RandomNullableUniqueI64() {
        if (Percent(22)) return std::nullopt;
        return std::uniform_int_distribution<int64_t>(-45, 45)(rng_);
    }

    std::optional<int64_t> RandomNullableScore() {
        if (Percent(20)) return std::nullopt;
        return std::uniform_int_distribution<int64_t>(-20, 20)(rng_);
    }

    std::optional<std::string> RandomNullableTag() {
        if (Percent(20)) return std::nullopt;
        static constexpr const char* kTags[] = {
            "alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta", "theta", "", "tag_long_value"
        };
        return std::string(kTags[std::uniform_int_distribution<size_t>(0, 9)(rng_)]);
    }

    std::optional<std::string> RandomNullablePayload() {
        if (Percent(20)) return std::nullopt;
        const int tier = std::uniform_int_distribution<int>(0, 19)(rng_);
        if (tier == 0) {
            // BlobStore spill (>992 bytes)
            const char ch = static_cast<char>('A' + std::uniform_int_distribution<int>(0, 25)(rng_));
            return std::string(1200 + std::uniform_int_distribution<size_t>(0, 256)(rng_), ch);
        }
        if (tier <= 3) {
            // Multi-granule in-page varlen (~160 bytes)
            const char ch = static_cast<char>('a' + std::uniform_int_distribution<int>(0, 25)(rng_));
            return std::string(160, ch);
        }
        return std::format("p_{}", std::uniform_int_distribution<int>(0, 999)(rng_));
    }

    StoreRow RandomRow(const StoreModel& model) {
        StoreRow r;
        r.id = RandomPk();
        r.u_hash = RandomNullableUniqueI64();
        r.h_tag = RandomNullableTag();
        r.u_btree = RandomNullableUniqueI64();
        r.b_score = RandomNullableScore();
        r.payload = RandomNullablePayload();

        // Occasionally copy an existing unique key to guarantee duplicate-key rejection testing
        if (!model.Active().empty() && Percent(25)) {
            const auto& existing = PickExisting(model);
            const int which = std::uniform_int_distribution<int>(0, 2)(rng_);
            if (which == 0) r.id = existing.id;
            else if (which == 1 && existing.u_hash) r.u_hash = existing.u_hash;
            else if (which == 2 && existing.u_btree) r.u_btree = existing.u_btree;
        }
        return r;
    }

    const StoreRow& PickExisting(const StoreModel& model) {
        const auto& m = model.Active();
        size_t idx = std::uniform_int_distribution<size_t>(0, m.size() - 1)(rng_);
        auto it = m.begin();
        std::advance(it, static_cast<std::ptrdiff_t>(idx));
        return it->second;
    }

    bool Percent(int p) {
        return std::uniform_int_distribution<int>(0, 99)(rng_) < p;
    }

    int UniformInt(int lo, int hi) {
        return std::uniform_int_distribution<int>(lo, hi)(rng_);
    }

    std::mt19937_64& Rng() noexcept { return rng_; }

private:
    std::mt19937_64 rng_;
};

void RunDatastoreTransactionOracle(uint64_t seed, size_t ops) {
    constexpr const char* kPhase = "datastore_tx_oracle";
    Datastore ds;
    auto tid_res = ds.CreateTable("oracle_items", MakeStoreColumns(), MakeStoreExtraIndexes());
    ORACLE_CHECK(tid_res.has_value(), kPhase, 0, "CreateTable failed: " + tid_res.error().ToString());
    const TableId tid = *tid_res;
    const StoreIndexIds ids = ResolveAndVerifyStoreIndexes(ds, tid, kPhase, 0);
    const TableSchema& schema = ds.GetTable(tid)->Schema();

    StoreModel model;
    StoreGenerator gen(seed ^ 0x1111111111111111ULL);
    size_t tx_ops_remaining = 0;

    for (size_t step = 1; step <= ops; ++step) {
        // Manage transaction boundaries
        if (!model.InTx() && gen.Percent(30)) {
            ds.BeginTx();
            model.BeginTx();
            tx_ops_remaining = static_cast<size_t>(gen.UniformInt(1, 7));
        }

        const int op = gen.UniformInt(0, 99);
        if (op < 28) {
            // INSERT (including duplicate key rejections & NULLs)
            StoreRow row = gen.RandomRow(model);
            auto wbin = EncodeStoreRow(schema, row, kPhase, step);
            auto res = ds.InsertRow(tid, wbin);
            const bool exp_ok = model.Insert(row);
            ORACLE_CHECK(res.has_value() == exp_ok, kPhase, step,
                         std::format("Insert mismatch for {}: got {}, expected {}",
                                     FormatStoreRow(row), res.has_value(), exp_ok));
        } else if (op < 50) {
            // UPDATE BY UNIQUE INDEX (across UniqueDirect, UniqueHash, UniqueBTree)
            const int which = gen.UniformInt(0, 2);
            const ColId col_id = (which == 0) ? 0 : (which == 1 ? 1 : 3);
            const IndexId iid = (which == 0) ? ids.pk_direct : (which == 1 ? ids.u_hash : ids.u_btree);

            StoreRow row = gen.RandomRow(model);
            if (!model.Active().empty() && gen.Percent(70)) {
                const auto& existing = gen.PickExisting(model);
                if (col_id == 0) row.id = existing.id;
                else if (col_id == 1) row.u_hash = existing.u_hash;
                else row.u_btree = existing.u_btree;
            }
            // Note: updating by UniqueHash/UniqueBTree may keep or change PK; keep PK when updating by PK.
            auto wbin = EncodeStoreRow(schema, row, kPhase, step);
            auto res = ds.UpdateByUniqueIndex(tid, iid, wbin);
            const StoreUpdateOutcome exp = model.UpdateByUnique(col_id, row);

            if (exp == StoreUpdateOutcome::UniqueConflict) {
                ORACLE_CHECK(!res.has_value(), kPhase, step,
                             std::format("UpdateByUniqueIndex(col={}) should have failed unique check for {}",
                                         col_id, FormatStoreRow(row)));
            } else {
                ORACLE_CHECK(res.has_value(), kPhase, step,
                             std::format("UpdateByUniqueIndex(col={}) unexpectedly errored: {}",
                                         col_id, res.error().ToString()));
                const bool exp_updated = (exp == StoreUpdateOutcome::Updated);
                ORACLE_CHECK(*res == exp_updated, kPhase, step,
                             std::format("UpdateByUniqueIndex(col={}) bool mismatch: got {}, expected {}",
                                         col_id, *res, exp_updated));
            }
        } else if (op < 64) {
            // DELETE BY INDEX POINT (across all 5 indexes, including NULL keys)
            const int which = gen.UniformInt(0, 4);
            std::string tag_storage;
            KeyView key;
            IndexId iid = ids.pk_direct;
            ColId col_id = 0;

            if (which == 0) {
                col_id = 0; iid = ids.pk_direct;
                uint64_t pk = (!model.Active().empty() && gen.Percent(65))
                                  ? gen.PickExisting(model).id
                                  : gen.RandomPk();
                key = KeyView::FromU64(pk);
            } else if (which == 1) {
                col_id = 1; iid = ids.u_hash;
                auto v = (!model.Active().empty() && gen.Percent(60))
                             ? gen.PickExisting(model).u_hash
                             : gen.RandomNullableUniqueI64();
                key = v ? KeyView::FromI64(*v) : KeyView::Null(ColumnType::I64);
            } else if (which == 2) {
                col_id = 2; iid = ids.h_tag;
                auto v = (!model.Active().empty() && gen.Percent(60))
                             ? gen.PickExisting(model).h_tag
                             : gen.RandomNullableTag();
                if (v) {
                    tag_storage = *v;
                    key = KeyView::FromString(tag_storage);
                } else {
                    key = KeyView::Null(ColumnType::String);
                }
            } else if (which == 3) {
                col_id = 3; iid = ids.u_btree;
                auto v = (!model.Active().empty() && gen.Percent(60))
                             ? gen.PickExisting(model).u_btree
                             : gen.RandomNullableUniqueI64();
                key = v ? KeyView::FromI64(*v) : KeyView::Null(ColumnType::I64);
            } else {
                col_id = 4; iid = ids.b_score;
                auto v = (!model.Active().empty() && gen.Percent(60))
                             ? gen.PickExisting(model).b_score
                             : gen.RandomNullableScore();
                key = v ? KeyView::FromI64(*v) : KeyView::Null(ColumnType::I64);
            }

            auto res = ds.DeleteByIndexPoint(tid, iid, key);
            ORACLE_CHECK(res.has_value(), kPhase, step,
                         "DeleteByIndexPoint failed: " + res.error().ToString());
            const uint32_t exp_del = model.DeleteByPoint(col_id, key);
            ORACLE_CHECK(*res == exp_del, kPhase, step,
                         std::format("DeleteByIndexPoint(col={}) count mismatch: got {}, expected {}",
                                     col_id, *res, exp_del));
        } else if (op < 72) {
            // DELETE BY INDEX RANGE (UniqueDirect, UniqueBTree, BTree)
            const int which = gen.UniformInt(0, 2);
            const ColId col_id = (which == 0) ? 0 : (which == 1 ? 3 : 4);
            const IndexId iid = (which == 0) ? ids.pk_direct : (which == 1 ? ids.u_btree : ids.b_score);

            KeyView lo_kv, hi_kv;
            const KeyView* lo_ptr = nullptr;
            const KeyView* hi_ptr = nullptr;
            const bool lo_inc = gen.Percent(50);
            const bool hi_inc = gen.Percent(50);

            if (col_id == 0) {
                const uint64_t a = gen.RandomPk();
                const uint64_t b = a + static_cast<uint64_t>(gen.UniformInt(0, 10));
                if (gen.Percent(85)) { lo_kv = KeyView::FromU64(a); lo_ptr = &lo_kv; }
                if (gen.Percent(85)) { hi_kv = KeyView::FromU64(b); hi_ptr = &hi_kv; }
            } else {
                const int64_t a = gen.UniformInt(-40, 40);
                const int64_t b = a + gen.UniformInt(0, 12);
                if (gen.Percent(85)) { lo_kv = KeyView::FromI64(a); lo_ptr = &lo_kv; }
                if (gen.Percent(85)) { hi_kv = KeyView::FromI64(b); hi_ptr = &hi_kv; }
            }

            auto res = ds.DeleteByIndexRange(tid, iid, lo_ptr, lo_inc, hi_ptr, hi_inc);
            ORACLE_CHECK(res.has_value(), kPhase, step,
                         "DeleteByIndexRange failed: " + res.error().ToString());
            const uint32_t exp_del = model.DeleteByRange(col_id, lo_ptr, lo_inc, hi_ptr, hi_inc);
            ORACLE_CHECK(*res == exp_del, kPhase, step,
                         std::format("DeleteByIndexRange(col={}) count mismatch: got {}, expected {}",
                                     col_id, *res, exp_del));
        } else if (op < 86) {
            // POINT LOOKUP (across all 5 indexes, including NULL keys)
            const int which = gen.UniformInt(0, 4);
            std::string tag_storage;
            KeyView key;
            IndexId iid = ids.pk_direct;
            ColId col_id = 0;

            if (which == 0) {
                col_id = 0; iid = ids.pk_direct;
                uint64_t pk = (!model.Active().empty() && gen.Percent(65))
                                  ? gen.PickExisting(model).id
                                  : gen.RandomPk();
                key = KeyView::FromU64(pk);
            } else if (which == 1) {
                col_id = 1; iid = ids.u_hash;
                auto v = (!model.Active().empty() && gen.Percent(60))
                             ? gen.PickExisting(model).u_hash
                             : gen.RandomNullableUniqueI64();
                key = v ? KeyView::FromI64(*v) : KeyView::Null(ColumnType::I64);
            } else if (which == 2) {
                col_id = 2; iid = ids.h_tag;
                auto v = (!model.Active().empty() && gen.Percent(60))
                             ? gen.PickExisting(model).h_tag
                             : gen.RandomNullableTag();
                if (v) {
                    tag_storage = *v;
                    key = KeyView::FromString(tag_storage);
                } else {
                    key = KeyView::Null(ColumnType::String);
                }
            } else if (which == 3) {
                col_id = 3; iid = ids.u_btree;
                auto v = (!model.Active().empty() && gen.Percent(60))
                             ? gen.PickExisting(model).u_btree
                             : gen.RandomNullableUniqueI64();
                key = v ? KeyView::FromI64(*v) : KeyView::Null(ColumnType::I64);
            } else {
                col_id = 4; iid = ids.b_score;
                auto v = (!model.Active().empty() && gen.Percent(60))
                             ? gen.PickExisting(model).b_score
                             : gen.RandomNullableScore();
                key = v ? KeyView::FromI64(*v) : KeyView::Null(ColumnType::I64);
            }

            auto got = CollectScanPoint(ds, tid, iid, key, kPhase, step);
            auto exp = model.PointLookup(col_id, key);
            ORACLE_CHECK(got == exp, kPhase, step,
                         std::format("ScanIndexPoint(col={}) mismatch: got {} rows, expected {} rows",
                                     col_id, got.size(), exp.size()));
        } else if (op < 98) {
            // RANGE SCAN (UniqueDirect, UniqueBTree, BTree)
            const int which = gen.UniformInt(0, 2);
            const ColId col_id = (which == 0) ? 0 : (which == 1 ? 3 : 4);
            const IndexId iid = (which == 0) ? ids.pk_direct : (which == 1 ? ids.u_btree : ids.b_score);

            KeyView lo_kv, hi_kv;
            const KeyView* lo_ptr = nullptr;
            const KeyView* hi_ptr = nullptr;
            const bool lo_inc = gen.Percent(50);
            const bool hi_inc = gen.Percent(50);

            if (col_id == 0) {
                const uint64_t a = gen.RandomPk();
                const uint64_t b = gen.RandomPk();
                if (gen.Percent(80)) { lo_kv = KeyView::FromU64(a); lo_ptr = &lo_kv; }
                if (gen.Percent(80)) { hi_kv = KeyView::FromU64(b); hi_ptr = &hi_kv; }
            } else {
                const int64_t a = gen.UniformInt(-50, 50);
                const int64_t b = gen.UniformInt(-50, 50);
                if (gen.Percent(80)) { lo_kv = KeyView::FromI64(a); lo_ptr = &lo_kv; }
                if (gen.Percent(80)) { hi_kv = KeyView::FromI64(b); hi_ptr = &hi_kv; }
            }

            auto got = CollectScanRangeAndCheckOrder(ds, tid, iid, col_id, lo_ptr, lo_inc, hi_ptr, hi_inc, kPhase, step);
            auto exp = model.RangeLookup(col_id, lo_ptr, lo_inc, hi_ptr, hi_inc);
            ORACLE_CHECK(got == exp, kPhase, step,
                         std::format("ScanIndexRange(col={}) mismatch: got {} rows, expected {} rows",
                                     col_id, got.size(), exp.size()));
        } else {
            // CLEAR TABLE
            auto res = ds.ClearTable(tid);
            ORACLE_CHECK(res.has_value(), kPhase, step, "ClearTable failed: " + res.error().ToString());
            model.Clear();
        }

        // Complete active transaction (commit or rollback)
        if (model.InTx()) {
            if (tx_ops_remaining > 0) --tx_ops_remaining;
            if (tx_ops_remaining == 0 || step == ops) {
                if (gen.Percent(65)) {
                    auto diff = ds.CommitTx(true);
                    ORACLE_CHECK(diff.has_value(), kPhase, step,
                                 "CommitTx failed: " + diff.error().ToString());
                    model.CommitTx();
                } else {
                    ds.RollbackTx();
                    model.RollbackTx();
                }
                VerifyFullStoreEquivalence(ds, tid, ids, model, kPhase, step);
            }
        }

        if (step % 25 == 0 || step == ops) {
            VerifyFullStoreEquivalence(ds, tid, ids, model, kPhase, step);
        }
    }
}

void RunEnginePersistenceOracle(uint64_t seed, size_t ops) {
    constexpr const char* kPhase = "engine_persistence_oracle";
    TempDirGuard tmp(seed, "store_persist");

    StoreModel model;
    StoreGenerator gen(seed ^ 0x2222222222222222ULL);
    const size_t total_ops = std::max<size_t>(ops / 2, 60);
    const size_t wal_restart_at = total_ops / 3;
    const size_t checkpoint_at = (total_ops * 2) / 3;
    const size_t mixed_restart_at = (total_ops * 5) / 6;

    auto open_engine = [&]() -> std::unique_ptr<Engine> {
        auto res = Engine::Open(EngineOptions{
            .data_dir = tmp.Path(),
            .durability = DurabilityMode::Strict,
            .checkpoint_wal_records = 0, // control checkpoints explicitly
        });
        ORACLE_CHECK(res.has_value(), kPhase, 0, "Engine::Open failed: " + res.error().ToString());
        return std::move(*res);
    };

    auto eng = open_engine();
    auto tid_res = eng->CreateTable("persist_items", MakeStoreColumns(), MakeStoreExtraIndexes());
    ORACLE_CHECK(tid_res.has_value(), kPhase, 0, "Engine::CreateTable failed: " + tid_res.error().ToString());
    const TableId tid = *tid_res;
    StoreIndexIds ids = ResolveAndVerifyStoreIndexes(eng->Store(), tid, kPhase, 0);

    for (size_t step = 1; step <= total_ops; ++step) {
        const TableSchema& schema = eng->Store().GetTable(tid)->Schema();
        const int op = gen.UniformInt(0, 99);

        if (op < 40) {
            StoreRow row = gen.RandomRow(model);
            auto wbin = EncodeStoreRow(schema, row, kPhase, step);
            auto res = eng->InsertRow(tid, wbin);
            const bool exp_ok = model.Insert(row);
            ORACLE_CHECK(res.has_value() == exp_ok, kPhase, step,
                         std::format("Engine::InsertRow mismatch for {}: got {}, expected {}",
                                     FormatStoreRow(row), res.has_value(), exp_ok));
        } else if (op < 70) {
            const int which = gen.UniformInt(0, 2);
            const ColId col_id = (which == 0) ? 0 : (which == 1 ? 1 : 3);
            const IndexId iid = (which == 0) ? ids.pk_direct : (which == 1 ? ids.u_hash : ids.u_btree);

            StoreRow row = gen.RandomRow(model);
            if (!model.Active().empty() && gen.Percent(70)) {
                const auto& existing = gen.PickExisting(model);
                if (col_id == 0) row.id = existing.id;
                else if (col_id == 1) row.u_hash = existing.u_hash;
                else row.u_btree = existing.u_btree;
            }
            auto wbin = EncodeStoreRow(schema, row, kPhase, step);
            auto res = eng->UpdateByUniqueIndex(tid, iid, wbin);
            const StoreUpdateOutcome exp = model.UpdateByUnique(col_id, row);
            if (exp == StoreUpdateOutcome::UniqueConflict) {
                ORACLE_CHECK(!res.has_value(), kPhase, step, "Engine::UpdateByUniqueIndex should have failed");
            } else {
                ORACLE_CHECK(res.has_value(), kPhase, step,
                             "Engine::UpdateByUniqueIndex failed: " + res.error().ToString());
                ORACLE_CHECK(*res == (exp == StoreUpdateOutcome::Updated), kPhase, step,
                             "Engine::UpdateByUniqueIndex return bool mismatch");
            }
        } else if (op < 96) {
            const int which = gen.UniformInt(0, 4);
            std::string tag_storage;
            KeyView key;
            IndexId iid = ids.pk_direct;
            ColId col_id = 0;

            if (which == 0) {
                col_id = 0; iid = ids.pk_direct;
                uint64_t pk = (!model.Active().empty() && gen.Percent(65))
                                  ? gen.PickExisting(model).id
                                  : gen.RandomPk();
                key = KeyView::FromU64(pk);
            } else if (which == 1) {
                col_id = 1; iid = ids.u_hash;
                auto v = (!model.Active().empty() && gen.Percent(60))
                             ? gen.PickExisting(model).u_hash
                             : gen.RandomNullableUniqueI64();
                key = v ? KeyView::FromI64(*v) : KeyView::Null(ColumnType::I64);
            } else if (which == 2) {
                col_id = 2; iid = ids.h_tag;
                auto v = (!model.Active().empty() && gen.Percent(60))
                             ? gen.PickExisting(model).h_tag
                             : gen.RandomNullableTag();
                if (v) {
                    tag_storage = *v;
                    key = KeyView::FromString(tag_storage);
                } else {
                    key = KeyView::Null(ColumnType::String);
                }
            } else if (which == 3) {
                col_id = 3; iid = ids.u_btree;
                auto v = (!model.Active().empty() && gen.Percent(60))
                             ? gen.PickExisting(model).u_btree
                             : gen.RandomNullableUniqueI64();
                key = v ? KeyView::FromI64(*v) : KeyView::Null(ColumnType::I64);
            } else {
                col_id = 4; iid = ids.b_score;
                auto v = (!model.Active().empty() && gen.Percent(60))
                             ? gen.PickExisting(model).b_score
                             : gen.RandomNullableScore();
                key = v ? KeyView::FromI64(*v) : KeyView::Null(ColumnType::I64);
            }

            auto res = eng->DeleteByIndexPoint(tid, iid, key);
            ORACLE_CHECK(res.has_value(), kPhase, step,
                         "Engine::DeleteByIndexPoint failed: " + res.error().ToString());
            const uint32_t exp_del = model.DeleteByPoint(col_id, key);
            ORACLE_CHECK(*res == exp_del, kPhase, step,
                         std::format("Engine::DeleteByIndexPoint count mismatch: got {}, expected {}",
                                     *res, exp_del));
        } else {
            auto res = eng->ClearTable(tid);
            ORACLE_CHECK(res.has_value(), kPhase, step, "Engine::ClearTable failed: " + res.error().ToString());
            model.Clear();
        }

        // Restart 1: pure WAL replay (no snapshot yet)
        if (step == wal_restart_at) {
            eng.reset();
            eng = open_engine();
            ids = ResolveAndVerifyStoreIndexes(eng->Store(), tid, kPhase, step);
            VerifyFullStoreEquivalence(eng->Store(), tid, ids, model, kPhase, step);
        }

        // Checkpoint mid-stream so subsequent mutations build a WAL tail over the snapshot
        if (step == checkpoint_at) {
            auto cp = eng->Checkpoint();
            ORACLE_CHECK(cp.has_value(), kPhase, step, "Engine::Checkpoint failed: " + cp.error().ToString());
        }

        // Restart 2: snapshot + WAL tail replay
        if (step == mixed_restart_at) {
            eng.reset();
            eng = open_engine();
            ids = ResolveAndVerifyStoreIndexes(eng->Store(), tid, kPhase, step);
            VerifyFullStoreEquivalence(eng->Store(), tid, ids, model, kPhase, step);
        }
    }

    // Restart 3: final checkpoint + reopen (pure snapshot recovery)
    auto cp = eng->Checkpoint();
    ORACLE_CHECK(cp.has_value(), kPhase, total_ops, "Final Checkpoint failed: " + cp.error().ToString());
    eng.reset();
    eng = open_engine();
    ids = ResolveAndVerifyStoreIndexes(eng->Store(), tid, kPhase, total_ops);
    VerifyFullStoreEquivalence(eng->Store(), tid, ids, model, kPhase, total_ops);
}

// ============================================================================
// Part 2: SQL Executor Differential Oracle (guarded by WHISKDB_DISABLE_SQL)
// ============================================================================

#ifndef WHISKDB_DISABLE_SQL

struct SqlRow {
    uint64_t id{0};
    std::optional<int32_t> grp;
    std::optional<int64_t> score;
    std::optional<std::string> tag;
    std::optional<int64_t> ukey;

    bool operator==(const SqlRow&) const = default;
};

std::string SqlLitI32(const std::optional<int32_t>& v) {
    return v ? std::to_string(*v) : "NULL";
}

std::string SqlLitI64(const std::optional<int64_t>& v) {
    return v ? std::to_string(*v) : "NULL";
}

std::string SqlLitStr(const std::optional<std::string>& v) {
    return v ? std::format("'{}'", *v) : "NULL";
}

enum class SqlPredKind : uint8_t {
    All,
    IdEq,
    GrpEq,
    GrpIsNull,
    GrpIsNotNull,
    ScoreCmp,
    ScoreIsNull,
    ScoreIsNotNull,
    TagEq,
    AndGrpScore,
    OrScoreNull,
};

enum class CmpOp : uint8_t { Eq, Ne, Lt, Le, Gt, Ge };

std::string_view CmpOpStr(CmpOp op) {
    switch (op) {
        case CmpOp::Eq: return "=";
        case CmpOp::Ne: return "!=";
        case CmpOp::Lt: return "<";
        case CmpOp::Le: return "<=";
        case CmpOp::Gt: return ">";
        case CmpOp::Ge: return ">=";
    }
    return "=";
}

bool EvalCmpI64(int64_t a, CmpOp op, int64_t b) {
    switch (op) {
        case CmpOp::Eq: return a == b;
        case CmpOp::Ne: return a != b;
        case CmpOp::Lt: return a < b;
        case CmpOp::Le: return a <= b;
        case CmpOp::Gt: return a > b;
        case CmpOp::Ge: return a >= b;
    }
    return false;
}

struct SqlPredicate {
    SqlPredKind kind{SqlPredKind::All};
    uint64_t id_val{0};
    int32_t grp_val{0};
    int64_t score_val{0};
    CmpOp score_op{CmpOp::Ge};
    std::string tag_val;

    bool Eval(const SqlRow& r) const {
        switch (kind) {
            case SqlPredKind::All:
                return true;
            case SqlPredKind::IdEq:
                return r.id == id_val;
            case SqlPredKind::GrpEq:
                return r.grp.has_value() && *r.grp == grp_val;
            case SqlPredKind::GrpIsNull:
                return !r.grp.has_value();
            case SqlPredKind::GrpIsNotNull:
                return r.grp.has_value();
            case SqlPredKind::ScoreCmp:
                return r.score.has_value() && EvalCmpI64(*r.score, score_op, score_val);
            case SqlPredKind::ScoreIsNull:
                return !r.score.has_value();
            case SqlPredKind::ScoreIsNotNull:
                return r.score.has_value();
            case SqlPredKind::TagEq:
                return r.tag.has_value() && *r.tag == tag_val;
            case SqlPredKind::AndGrpScore:
                return r.grp.has_value() && *r.grp == grp_val &&
                       r.score.has_value() && EvalCmpI64(*r.score, score_op, score_val);
            case SqlPredKind::OrScoreNull:
                return !r.score.has_value() || EvalCmpI64(*r.score, score_op, score_val);
        }
        return false;
    }

    std::string ToWhereClause() const {
        switch (kind) {
            case SqlPredKind::All:            return "";
            case SqlPredKind::IdEq:           return std::format("WHERE id = {}", id_val);
            case SqlPredKind::GrpEq:          return std::format("WHERE grp = {}", grp_val);
            case SqlPredKind::GrpIsNull:      return "WHERE grp IS NULL";
            case SqlPredKind::GrpIsNotNull:   return "WHERE grp IS NOT NULL";
            case SqlPredKind::ScoreCmp:       return std::format("WHERE score {} {}", CmpOpStr(score_op), score_val);
            case SqlPredKind::ScoreIsNull:    return "WHERE score IS NULL";
            case SqlPredKind::ScoreIsNotNull: return "WHERE score IS NOT NULL";
            case SqlPredKind::TagEq:          return std::format("WHERE tag = '{}'", tag_val);
            case SqlPredKind::AndGrpScore:
                return std::format("WHERE grp = {} AND score {} {}", grp_val, CmpOpStr(score_op), score_val);
            case SqlPredKind::OrScoreNull:
                return std::format("WHERE score IS NULL OR score {} {}", CmpOpStr(score_op), score_val);
        }
        return "";
    }
};

/// Reference model NULL sort order matching WhiskDB (NULL < non-NULL: NULLS FIRST for ASC, NULLS LAST for DESC).
template <typename T>
int CompareOptForSort(const std::optional<T>& a, const std::optional<T>& b, bool desc) {
    if (!a && !b) return 0;
    if (!a) return desc ? 1 : -1;
    if (!b) return desc ? -1 : 1;
    if (*a < *b) return desc ? 1 : -1;
    if (*a > *b) return desc ? -1 : 1;
    return 0;
}

SqlRow DecodeSqlResultRow(const std::vector<Value>& row, const char* phase, size_t step) {
    ORACLE_CHECK(row.size() == 5, phase, step, "SQL result row width != 5");
    SqlRow r;
    r.id = std::get<uint64_t>(row[0]);
    if (!std::holds_alternative<std::monostate>(row[1])) r.grp = std::get<int32_t>(row[1]);
    if (!std::holds_alternative<std::monostate>(row[2])) r.score = std::get<int64_t>(row[2]);
    if (!std::holds_alternative<std::monostate>(row[3])) r.tag = std::get<std::string>(row[3]);
    if (!std::holds_alternative<std::monostate>(row[4])) r.ukey = std::get<int64_t>(row[4]);
    return r;
}

int64_t ValueAsI64(const Value& v, const char* phase, size_t step) {
    if (const auto* p = std::get_if<int64_t>(&v)) return *p;
    if (const auto* p = std::get_if<uint64_t>(&v)) return static_cast<int64_t>(*p);
    if (const auto* p = std::get_if<int32_t>(&v)) return *p;
    OracleFail(phase, step, "Expected integer Value in aggregate result");
}

void RunSqlDifferentialOracle(uint64_t seed, size_t ops) {
    constexpr const char* kPhase = "sql_differential_oracle";
    TempDirGuard tmp(seed, "sql_oracle");

    auto open_engine = [&]() -> std::unique_ptr<Engine> {
        auto res = Engine::Open(EngineOptions{
            .data_dir = tmp.Path(),
            .durability = DurabilityMode::Strict,
            .checkpoint_wal_records = 0,
        });
        ORACLE_CHECK(res.has_value(), kPhase, 0, "Engine::Open failed: " + res.error().ToString());
        return std::move(*res);
    };

    auto eng = open_engine();

    // DDL: CREATE TABLE + HASH / BTREE / UNIQUE BTREE indexes
    auto ct = eng->ExecuteSql(R"SQL(
        CREATE TABLE sql_oracle (
            id U64 PRIMARY KEY,
            grp I32 NULL,
            score I64 NULL,
            tag TEXT NULL,
            ukey I64 NULL
        )
    )SQL");
    ORACLE_CHECK(ct.has_value(), kPhase, 0, "CREATE TABLE failed: " + ct.error().ToString());

    auto ci1 = eng->ExecuteSql("CREATE INDEX idx_sql_grp ON sql_oracle (grp) USING HASH");
    ORACLE_CHECK(ci1.has_value(), kPhase, 0, "CREATE HASH INDEX failed: " + ci1.error().ToString());
    auto ci2 = eng->ExecuteSql("CREATE INDEX idx_sql_score ON sql_oracle (score) USING BTREE");
    ORACLE_CHECK(ci2.has_value(), kPhase, 0, "CREATE BTREE INDEX failed: " + ci2.error().ToString());
    auto ci3 = eng->ExecuteSql("CREATE UNIQUE INDEX idx_sql_ukey ON sql_oracle (ukey) USING BTREE");
    ORACLE_CHECK(ci3.has_value(), kPhase, 0, "CREATE UNIQUE INDEX failed: " + ci3.error().ToString());

    std::map<uint64_t, SqlRow> model;
    std::mt19937_64 rng(seed ^ 0x3333333333333333ULL);

    auto pct = [&](int p) { return std::uniform_int_distribution<int>(0, 99)(rng) < p; };
    auto uni = [&](int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); };

    auto rand_grp = [&]() -> std::optional<int32_t> {
        if (pct(25)) return std::nullopt;
        return static_cast<int32_t>(uni(-5, 5));
    };
    auto rand_score = [&]() -> std::optional<int64_t> {
        if (pct(25)) return std::nullopt;
        return static_cast<int64_t>(uni(-30, 30));
    };
    auto rand_tag = [&]() -> std::optional<std::string> {
        if (pct(25)) return std::nullopt;
        static constexpr const char* kTags[] = {"red", "green", "blue", "gold", "cyan", "mint"};
        return std::string(kTags[static_cast<size_t>(uni(0, 5))]);
    };
    auto rand_ukey = [&]() -> std::optional<int64_t> {
        if (pct(25)) return std::nullopt;
        return static_cast<int64_t>(uni(-40, 40));
    };

    auto pick_existing = [&]() -> const SqlRow& {
        size_t idx = std::uniform_int_distribution<size_t>(0, model.size() - 1)(rng);
        auto it = model.begin();
        std::advance(it, static_cast<std::ptrdiff_t>(idx));
        return it->second;
    };

    auto rand_pred = [&](bool allow_all) -> SqlPredicate {
        SqlPredicate p;
        const int kind_idx = uni(allow_all ? 0 : 1, 10);
        p.kind = static_cast<SqlPredKind>(kind_idx);
        p.id_val = (!model.empty() && pct(65))
                       ? pick_existing().id
                       : static_cast<uint64_t>(uni(1, 70));
        p.grp_val = static_cast<int32_t>(uni(-5, 5));
        p.score_val = static_cast<int64_t>(uni(-30, 30));
        p.score_op = static_cast<CmpOp>(uni(0, 5));
        static constexpr const char* kTags[] = {"red", "green", "blue", "gold", "cyan", "mint"};
        p.tag_val = kTags[static_cast<size_t>(uni(0, 5))];
        return p;
    };

    auto would_violate_unique = [&](const SqlRow& cand, std::optional<uint64_t> ignore_pk) -> bool {
        for (const auto& [pk, r] : model) {
            if (ignore_pk && pk == *ignore_pk) continue;
            if (r.id == cand.id) return true;
            if (cand.ukey && r.ukey && *cand.ukey == *r.ukey) return true;
        }
        return false;
    };

    auto verify_full_sql = [&](size_t step) {
        auto sel = eng->ExecuteSql("SELECT id, grp, score, tag, ukey FROM sql_oracle ORDER BY id ASC");
        ORACLE_CHECK(sel.has_value(), kPhase, step, "Full SELECT failed: " + sel.error().ToString());
        ORACLE_CHECK(sel->rows.size() == model.size(), kPhase, step,
                     std::format("Full SELECT row count mismatch: got {}, expected {}",
                                 sel->rows.size(), model.size()));
        size_t i = 0;
        for (const auto& [pk, exp] : model) {
            (void)pk;
            const SqlRow got = DecodeSqlResultRow(sel->rows[i], kPhase, step);
            ORACLE_CHECK(got == exp, kPhase, step,
                         std::format("Full SELECT row {} mismatch (expected id={}, got id={})",
                                     i, exp.id, got.id));
            ++i;
        }
    };

    const size_t restart_step = std::max<size_t>(ops / 2, 1);

    for (size_t step = 1; step <= ops; ++step) {
        const int op = uni(0, 99);

        if (op < 30) {
            // INSERT (with NULLs and deliberate duplicate PK / ukey tests)
            SqlRow row;
            row.id = static_cast<uint64_t>(uni(1, 70));
            row.grp = rand_grp();
            row.score = rand_score();
            row.tag = rand_tag();
            row.ukey = rand_ukey();

            if (!model.empty() && pct(20)) {
                const auto& ex = pick_existing();
                if (pct(50)) row.id = ex.id;
                else if (ex.ukey) row.ukey = ex.ukey;
            }

            const std::string sql = std::format(
                "INSERT INTO sql_oracle (id, grp, score, tag, ukey) VALUES ({}, {}, {}, {}, {})",
                row.id, SqlLitI32(row.grp), SqlLitI64(row.score), SqlLitStr(row.tag), SqlLitI64(row.ukey));
            auto res = eng->ExecuteSql(sql);
            const bool conflict = would_violate_unique(row, std::nullopt);
            if (conflict) {
                ORACLE_CHECK(!res.has_value(), kPhase, step,
                             "SQL INSERT should have failed unique constraint: " + sql);
            } else {
                ORACLE_CHECK(res.has_value(), kPhase, step,
                             "SQL INSERT failed: " + sql + " -> " + res.error().ToString());
                ORACLE_CHECK(res->affected_rows == 1, kPhase, step, "SQL INSERT affected_rows != 1");
                model.emplace(row.id, std::move(row));
            }
        } else if (op < 50) {
            // UPDATE (either multi-row non-unique columns or single-row including ukey)
            if (!model.empty() && pct(35)) {
                const uint64_t target_id = pick_existing().id;
                const auto new_grp = rand_grp();
                const auto new_score = rand_score();
                const auto new_tag = rand_tag();
                const auto new_ukey = rand_ukey();

                SqlRow cand = model.at(target_id);
                cand.grp = new_grp;
                cand.score = new_score;
                cand.tag = new_tag;
                cand.ukey = new_ukey;

                const std::string sql = std::format(
                    "UPDATE sql_oracle SET grp = {}, score = {}, tag = {}, ukey = {} WHERE id = {}",
                    SqlLitI32(new_grp), SqlLitI64(new_score), SqlLitStr(new_tag), SqlLitI64(new_ukey), target_id);
                auto res = eng->ExecuteSql(sql);
                const bool conflict = would_violate_unique(cand, target_id);
                if (conflict) {
                    ORACLE_CHECK(!res.has_value(), kPhase, step,
                                 "SQL single-row UPDATE should have failed unique constraint: " + sql);
                } else {
                    ORACLE_CHECK(res.has_value(), kPhase, step,
                                 "SQL single-row UPDATE failed: " + sql + " -> " + res.error().ToString());
                    ORACLE_CHECK(res->affected_rows == 1, kPhase, step, "Single-row UPDATE affected_rows != 1");
                    model.at(target_id) = std::move(cand);
                }
            } else {
                const SqlPredicate pred = rand_pred(false);
                const auto new_grp = rand_grp();
                const auto new_score = rand_score();
                const auto new_tag = rand_tag();

                const std::string sql = std::format(
                    "UPDATE sql_oracle SET grp = {}, score = {}, tag = {} {}",
                    SqlLitI32(new_grp), SqlLitI64(new_score), SqlLitStr(new_tag), pred.ToWhereClause());
                auto res = eng->ExecuteSql(sql);
                ORACLE_CHECK(res.has_value(), kPhase, step,
                             "SQL UPDATE failed: " + sql + " -> " + res.error().ToString());

                uint64_t expected_affected = 0;
                for (auto& [pk, r] : model) {
                    (void)pk;
                    if (pred.Eval(r)) {
                        r.grp = new_grp;
                        r.score = new_score;
                        r.tag = new_tag;
                        ++expected_affected;
                    }
                }
                ORACLE_CHECK(res->affected_rows == expected_affected, kPhase, step,
                             std::format("SQL UPDATE affected_rows mismatch: got {}, expected {} for '{}'",
                                         res->affected_rows, expected_affected, sql));
            }
        } else if (op < 64) {
            // DELETE
            const SqlPredicate pred = rand_pred(false);
            const std::string sql = std::format("DELETE FROM sql_oracle {}", pred.ToWhereClause());
            auto res = eng->ExecuteSql(sql);
            ORACLE_CHECK(res.has_value(), kPhase, step,
                         "SQL DELETE failed: " + sql + " -> " + res.error().ToString());

            std::vector<uint64_t> to_del;
            for (const auto& [pk, r] : model) {
                if (pred.Eval(r)) to_del.push_back(pk);
            }
            for (uint64_t pk : to_del) model.erase(pk);

            ORACLE_CHECK(res->affected_rows == to_del.size(), kPhase, step,
                         std::format("SQL DELETE affected_rows mismatch: got {}, expected {} for '{}'",
                                     res->affected_rows, to_del.size(), sql));
        } else if (op < 88) {
            // SELECT with WHERE + ORDER BY + LIMIT (+ optional OFFSET)
            const SqlPredicate pred = rand_pred(true);
            const int order_col = uni(0, 3); // 0=id, 1=grp, 2=score, 3=tag
            const bool desc = pct(50);
            const bool use_limit = pct(70);
            const size_t limit_n = static_cast<size_t>(uni(0, 12));
            const size_t offset_n = (use_limit && pct(35)) ? static_cast<size_t>(uni(0, 4)) : 0;

            std::string order_clause;
            if (order_col == 0) {
                order_clause = std::format("ORDER BY id {}", desc ? "DESC" : "ASC");
            } else if (order_col == 1) {
                order_clause = std::format("ORDER BY grp {}, id ASC", desc ? "DESC" : "ASC");
            } else if (order_col == 2) {
                order_clause = std::format("ORDER BY score {}, id ASC", desc ? "DESC" : "ASC");
            } else {
                order_clause = std::format("ORDER BY tag {}, id ASC", desc ? "DESC" : "ASC");
            }

            std::string limit_clause;
            if (use_limit) {
                limit_clause = offset_n > 0
                                   ? std::format("LIMIT {} OFFSET {}", limit_n, offset_n)
                                   : std::format("LIMIT {}", limit_n);
            }

            const std::string sql = std::format(
                "SELECT id, grp, score, tag, ukey FROM sql_oracle {} {} {}",
                pred.ToWhereClause(), order_clause, limit_clause);
            auto res = eng->ExecuteSql(sql);
            ORACLE_CHECK(res.has_value(), kPhase, step,
                         "SQL SELECT failed: " + sql + " -> " + res.error().ToString());

            // Compute expected result via full linear scan + sort + slice
            std::vector<SqlRow> exp;
            for (const auto& [pk, r] : model) {
                (void)pk;
                if (pred.Eval(r)) exp.push_back(r);
            }
            std::sort(exp.begin(), exp.end(), [&](const SqlRow& a, const SqlRow& b) {
                int c = 0;
                if (order_col == 0) {
                    c = (a.id < b.id) ? -1 : (a.id > b.id ? 1 : 0);
                    return desc ? (c > 0) : (c < 0);
                }
                if (order_col == 1) c = CompareOptForSort(a.grp, b.grp, desc);
                else if (order_col == 2) c = CompareOptForSort(a.score, b.score, desc);
                else c = CompareOptForSort(a.tag, b.tag, desc);
                if (c != 0) return c < 0;
                return a.id < b.id;
            });

            if (use_limit) {
                if (offset_n >= exp.size()) {
                    exp.clear();
                } else {
                    exp.erase(exp.begin(), exp.begin() + static_cast<std::ptrdiff_t>(offset_n));
                    if (exp.size() > limit_n) exp.resize(limit_n);
                }
            }

            ORACLE_CHECK(res->rows.size() == exp.size(), kPhase, step,
                         std::format("SQL SELECT row count mismatch: got {}, expected {} for '{}'",
                                     res->rows.size(), exp.size(), sql));
            for (size_t i = 0; i < exp.size(); ++i) {
                const SqlRow got = DecodeSqlResultRow(res->rows[i], kPhase, step);
                ORACLE_CHECK(got == exp[i], kPhase, step,
                             std::format("SQL SELECT row {} mismatch for '{}'", i, sql));
            }
        } else {
            // AGGREGATES: COUNT(*), COUNT(score), SUM(score), MIN(score), MAX(score), AVG(score)
            const SqlPredicate pred = rand_pred(true);
            const std::string sql = std::format(
                "SELECT COUNT(*), COUNT(score), SUM(score), MIN(score), MAX(score), AVG(score) "
                "FROM sql_oracle {}",
                pred.ToWhereClause());
            auto res = eng->ExecuteSql(sql);
            ORACLE_CHECK(res.has_value(), kPhase, step,
                         "SQL aggregate failed: " + sql + " -> " + res.error().ToString());
            ORACLE_CHECK(res->rows.size() == 1 && res->rows[0].size() == 6, kPhase, step,
                         "SQL aggregate result shape mismatch");

            int64_t exp_cnt_all = 0;
            int64_t exp_cnt_score = 0;
            int64_t exp_sum = 0;
            std::optional<int64_t> exp_min;
            std::optional<int64_t> exp_max;
            for (const auto& [pk, r] : model) {
                (void)pk;
                if (!pred.Eval(r)) continue;
                ++exp_cnt_all;
                if (r.score) {
                    ++exp_cnt_score;
                    exp_sum += *r.score;
                    if (!exp_min || *r.score < *exp_min) exp_min = *r.score;
                    if (!exp_max || *r.score > *exp_max) exp_max = *r.score;
                }
            }

            const auto& agg_row = res->rows[0];
            ORACLE_CHECK(ValueAsI64(agg_row[0], kPhase, step) == exp_cnt_all, kPhase, step,
                         "COUNT(*) mismatch for " + sql);
            ORACLE_CHECK(ValueAsI64(agg_row[1], kPhase, step) == exp_cnt_score, kPhase, step,
                         "COUNT(score) mismatch for " + sql);

            if (exp_cnt_score == 0) {
                ORACLE_CHECK(std::holds_alternative<std::monostate>(agg_row[2]), kPhase, step,
                             "SUM(score) should be NULL on empty non-null set");
                ORACLE_CHECK(std::holds_alternative<std::monostate>(agg_row[3]), kPhase, step,
                             "MIN(score) should be NULL on empty non-null set");
                ORACLE_CHECK(std::holds_alternative<std::monostate>(agg_row[4]), kPhase, step,
                             "MAX(score) should be NULL on empty non-null set");
                ORACLE_CHECK(std::holds_alternative<std::monostate>(agg_row[5]), kPhase, step,
                             "AVG(score) should be NULL on empty non-null set");
            } else {
                ORACLE_CHECK(ValueAsI64(agg_row[2], kPhase, step) == exp_sum, kPhase, step,
                             "SUM(score) mismatch for " + sql);
                ORACLE_CHECK(ValueAsI64(agg_row[3], kPhase, step) == *exp_min, kPhase, step,
                             "MIN(score) mismatch for " + sql);
                ORACLE_CHECK(ValueAsI64(agg_row[4], kPhase, step) == *exp_max, kPhase, step,
                             "MAX(score) mismatch for " + sql);
                const double exp_avg = static_cast<double>(exp_sum) / static_cast<double>(exp_cnt_score);
                const double got_avg = std::get<double>(agg_row[5]);
                ORACLE_CHECK(std::abs(got_avg - exp_avg) < 1e-6, kPhase, step,
                             std::format("AVG(score) mismatch: got {}, expected {}", got_avg, exp_avg));
            }
        }

        // Mid-run persistence restart check for SQL state
        if (step == restart_step) {
            eng.reset();
            eng = open_engine();
            verify_full_sql(step);
        }
    }

    verify_full_sql(ops);

    // DDL: DROP TABLE verification
    auto dt = eng->ExecuteSql("DROP TABLE sql_oracle");
    ORACLE_CHECK(dt.has_value(), kPhase, ops, "DROP TABLE failed: " + dt.error().ToString());
    auto after_drop = eng->ExecuteSql("SELECT * FROM sql_oracle");
    ORACLE_CHECK(!after_drop.has_value(), kPhase, ops, "SELECT after DROP TABLE should fail");
}

#endif // WHISKDB_DISABLE_SQL

} // namespace

int main(int argc, char** argv) {
    const OracleConfig cfg = ParseConfig(argc, argv);
    std::cout << "[differential_oracle] seed=" << cfg.seed << " ops=" << cfg.ops << "\n";
    std::cout.flush();

    RunDatastoreTransactionOracle(cfg.seed, cfg.ops);
    RunEnginePersistenceOracle(cfg.seed, cfg.ops);

#ifndef WHISKDB_DISABLE_SQL
    RunSqlDifferentialOracle(cfg.seed, cfg.ops);
#endif

    std::cout << "[differential_oracle] PASSED (seed=" << cfg.seed << ", ops=" << cfg.ops << ")\n";
    return 0;
}
