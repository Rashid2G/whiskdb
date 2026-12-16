#include "wasm/host_abi.hpp"
#include "logger.hpp"
#include "store/wbin.hpp"
#include "wasm/wasm_runtime.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <limits>

namespace database {

namespace {

inline bool CheckBounds(WhiskCallContext* ctx, wasmtime_context_t* store_ctx,
                        int32_t ptr, int32_t len) noexcept {
    if (ptr < 0 || len < 0) return false;
    const uint64_t end = static_cast<uint64_t>(ptr) + static_cast<uint64_t>(len);
    if (end <= ctx->mem_size) [[likely]] {
        return true;
    }
    // Re-query in case guest called memory.grow
    ctx->RefreshMemory(store_ctx);
    return end <= ctx->mem_size;
}

inline WhiskCallContext* GetCtx(wasmtime_caller_t* caller, wasmtime_context_t*& out_store_ctx) noexcept {
    out_store_ctx = wasmtime_caller_context(caller);
    return static_cast<WhiskCallContext*>(wasmtime_context_get_data(out_store_ctx));
}

inline bool IsValidColumnTypeU8(uint8_t v) noexcept {
    return v >= static_cast<uint8_t>(ColumnType::Bool) && v <= static_cast<uint8_t>(ColumnType::Bytes);
}

inline bool IsValidIndexKindU8(uint8_t v) noexcept {
    return v <= static_cast<uint8_t>(IndexKind::BTree);
}

inline bool AppendRowBounded(const Table& t, RowPointer p, const Datastore& db,
                             RowIterState& it, size_t max_bytes) {
    const BlobStore& bs = (t.StateTag() == SquashedOffset::TxState) ? db.TxBlobs() : db.Blobs();
    const size_t row_sz = t.RowWbinByteSize(p, bs);
    if (row_sz > max_bytes || it.data.size() > max_bytes - row_sz) {
        return false;
    }
    t.ReadRowWbinAppend(p, bs, it.data);
    it.row_ends.push_back(static_cast<uint32_t>(it.data.size()));
    return true;
}

inline size_t ComputeIterByteBudget(const WhiskCallContext* ctx) noexcept {
    const size_t used = ctx->TotalIterMaterializedBytes();
    if (used >= kMaxTotalIterMaterializedBytes) return 0;
    return std::min(kMaxIterMaterializedBytes, kMaxTotalIterMaterializedBytes - used);
}

// -----------------------------------------------------------------------------
// Unchecked Host Callbacks (wasmtime_val_raw_t* directly -> zero tagging overhead!)
// -----------------------------------------------------------------------------

// table_id(name_ptr: i32, name_len: i32) -> i32
wasm_trap_t* AbiTableId(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const int32_t ptr = vals[0].i32;
    const int32_t len = vals[1].i32;
    if (!ctx || !ctx->db || !CheckBounds(ctx, sctx, ptr, len)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    std::string_view name(reinterpret_cast<const char*>(ctx->mem_data + ptr), static_cast<size_t>(len));
    auto tid = ctx->db->FindTableId(name);
    vals[0].i32 = tid ? static_cast<int32_t>(*tid) : -static_cast<int32_t>(ErrorCode::TableDoesNotExist);
    return nullptr;
}

// index_id(table_id: i32, name_ptr: i32, name_len: i32) -> i32
wasm_trap_t* AbiIndexId(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const TableId tid = static_cast<TableId>(vals[0].i32);
    const int32_t ptr = vals[1].i32;
    const int32_t len = vals[2].i32;
    if (!ctx || !ctx->db || !CheckBounds(ctx, sctx, ptr, len)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    std::string_view name(reinterpret_cast<const char*>(ctx->mem_data + ptr), static_cast<size_t>(len));
    auto iid = ctx->db->FindIndexId(tid, name);
    vals[0].i32 = iid ? static_cast<int32_t>(*iid) : -static_cast<int32_t>(ErrorCode::NotFound);
    return nullptr;
}

// create_table(schema_ptr: i32, schema_len: i32) -> i32
// Payload: WBIN [str name][u16 ncols]([str cname][u8 type][u8 flags])*[u16 nidx]([str iname][u16 col][u8 kind])*
// Idempotent: if table `name` already exists, returns its existing TableId!
wasm_trap_t* AbiCreateTable(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const int32_t ptr = vals[0].i32;
    const int32_t len = vals[1].i32;
    if (!ctx || !ctx->db || !CheckBounds(ctx, sctx, ptr, len)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }

    WbinReader r(ctx->mem_data + ptr, static_cast<size_t>(len));
    std::string_view tname;
    uint16_t col_count = 0;
    if (!r.ReadStringView(tname) || tname.empty() || !r.ReadU16(col_count) || col_count == 0 || col_count > 256) {
        ctx->last_error = Error(ErrorCode::InvalidArgument, "Malformed create_table schema payload");
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::InvalidArgument);
        return nullptr;
    }

    std::vector<ColumnDef> cols;
    cols.reserve(col_count);
    for (uint16_t i = 0; i < col_count; ++i) {
        std::string_view cname;
        uint8_t ctype = 0;
        uint8_t flags = 0;
        if (!r.ReadStringView(cname) || cname.empty() || !r.ReadU8(ctype) || !r.ReadU8(flags) ||
            !IsValidColumnTypeU8(ctype)) {
            ctx->last_error = Error(ErrorCode::InvalidArgument, "Invalid column definition in create_table");
            vals[0].i32 = -static_cast<int32_t>(ErrorCode::InvalidArgument);
            return nullptr;
        }
        cols.push_back(ColumnDef{
            .name = std::string(cname),
            .type = static_cast<ColumnType>(ctype),
            .nullable = (flags & 0x01) != 0,
            .primary_key = (flags & 0x02) != 0,
            .auto_inc = (flags & 0x04) != 0,
        });
    }

    std::vector<IndexDef> idxs;
    if (r.Remaining() >= 2) {
        uint16_t extra_idx = 0;
        if (!r.ReadU16(extra_idx) || extra_idx > 64) {
            ctx->last_error = Error(ErrorCode::InvalidArgument, "Invalid index count in create_table");
            vals[0].i32 = -static_cast<int32_t>(ErrorCode::InvalidArgument);
            return nullptr;
        }
        idxs.reserve(extra_idx);
        for (uint16_t i = 0; i < extra_idx; ++i) {
            std::string_view iname;
            ColId cid = 0;
            uint8_t ikind = 0;
            if (!r.ReadStringView(iname) || iname.empty() || !r.ReadU16(cid) || !r.ReadU8(ikind) ||
                cid >= col_count || !IsValidIndexKindU8(ikind)) {
                ctx->last_error = Error(ErrorCode::InvalidArgument, "Invalid index definition in create_table");
                vals[0].i32 = -static_cast<int32_t>(ErrorCode::InvalidArgument);
                return nullptr;
            }
            idxs.push_back(IndexDef{kInvalidIndexId, std::string(iname), cid, static_cast<IndexKind>(ikind)});
        }
    }

    // Idempotent ensure_exists(): return existing TableId if table already exists
    if (auto existing = ctx->db->FindTableId(tname)) {
        vals[0].i32 = static_cast<int32_t>(*existing);
        return nullptr;
    }

    auto res = ctx->db->CreateTable(std::string(tname), std::move(cols), std::move(idxs));
    if (!res) {
        ctx->last_error = res.error();
        vals[0].i32 = -static_cast<int32_t>(res.error().Code());
        return nullptr;
    }
    vals[0].i32 = static_cast<int32_t>(*res);
    return nullptr;
}

// create_index(table_id: i32, name_ptr: i32, name_len: i32, col_id: i32, kind: i32) -> i32
// Idempotent: if index with `name` already exists on `table_id`, returns its existing IndexId!
wasm_trap_t* AbiCreateIndex(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const TableId tid = static_cast<TableId>(vals[0].i32);
    const int32_t ptr = vals[1].i32;
    const int32_t len = vals[2].i32;
    const int32_t col_id_i32 = vals[3].i32;
    const int32_t kind_i32 = vals[4].i32;
    if (!ctx || !ctx->db || !CheckBounds(ctx, sctx, ptr, len)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    std::string_view name(reinterpret_cast<const char*>(ctx->mem_data + ptr), static_cast<size_t>(len));
    if (name.empty() || col_id_i32 < 0 || col_id_i32 > std::numeric_limits<ColId>::max() ||
        kind_i32 < 0 || !IsValidIndexKindU8(static_cast<uint8_t>(kind_i32))) {
        ctx->last_error = Error(ErrorCode::InvalidArgument, "Invalid arguments to create_index");
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::InvalidArgument);
        return nullptr;
    }
    if (!ctx->db->GetTable(tid)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::TableDoesNotExist);
        return nullptr;
    }
    if (auto existing = ctx->db->FindIndexId(tid, name)) {
        vals[0].i32 = static_cast<int32_t>(*existing);
        return nullptr;
    }
    auto res = ctx->db->CreateIndex(tid, std::string(name),
                                    static_cast<ColId>(col_id_i32),
                                    static_cast<IndexKind>(kind_i32));
    if (!res) {
        ctx->last_error = res.error();
        vals[0].i32 = -static_cast<int32_t>(res.error().Code());
        return nullptr;
    }
    vals[0].i32 = static_cast<int32_t>(*res);
    return nullptr;
}

// table_count(table_id: i32) -> i64
wasm_trap_t* AbiTableCount(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    if (!ctx || !ctx->db) {
        vals[0].i64 = -1;
        return nullptr;
    }
    vals[0].i64 = static_cast<int64_t>(ctx->db->TableRowCount(static_cast<TableId>(vals[0].i32)));
    return nullptr;
}

// row_get_pk(table_id: i32, pk_u64: i64, dst_ptr: i32, dst_cap: i32) -> i32
wasm_trap_t* AbiRowGetPk(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const TableId tid = static_cast<TableId>(vals[0].i32);
    const uint64_t pk = static_cast<uint64_t>(vals[1].i64);
    const int32_t dst_ptr = vals[2].i32;
    const int32_t dst_cap = vals[3].i32;
    if (!ctx || !ctx->db || !CheckBounds(ctx, sctx, dst_ptr, dst_cap)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    const size_t n = ctx->db->GetRowByPkU64(tid, pk, ctx->mem_data + dst_ptr, static_cast<size_t>(dst_cap));
    vals[0].i32 = static_cast<int32_t>(n);
    return nullptr;
}

// table_scan_into(table_id: i32, dst_ptr: i32, dst_cap: i32) -> i32
// Zero-copy 1-call scan straight from 64 KiB page into guest RAM! Returns bytes written, or -1 to fall back.
wasm_trap_t* AbiTableScanInto(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const TableId tid = static_cast<TableId>(vals[0].i32);
    const int32_t dst_ptr = vals[1].i32;
    const int32_t dst_cap = vals[2].i32;
    if (!ctx || !ctx->db || !CheckBounds(ctx, sctx, dst_ptr, dst_cap)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    const int64_t n = ctx->db->ScanTableDirectInto(tid, ctx->mem_data + dst_ptr, static_cast<size_t>(dst_cap));
    vals[0].i32 = static_cast<int32_t>(n);
    return nullptr;
}

// table_scan(table_id: i32) -> i32 (iter_id)
wasm_trap_t* AbiTableScan(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const TableId tid = static_cast<TableId>(vals[0].i32);
    if (!ctx || !ctx->db) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::Internal);
        return nullptr;
    }
    const Table* tbl = ctx->db->GetTable(tid);
    if (!tbl) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::TableDoesNotExist);
        return nullptr;
    }
    const int32_t handle = ctx->AllocIterator();
    if (handle < 0) {
        ctx->last_error = Error(ErrorCode::OutOfMemory, "Maximum open iterators (64) exceeded");
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::OutOfMemory);
        return nullptr;
    }
    RowIterState* it = ctx->GetIterator(handle);

    // Zero-allocation lazy page streaming whenever this table has no uncommitted overlay writes
    if (!ctx->db->HasUncommittedOverlayWrites(tid)) {
        it->kind = RowIterState::Kind::LazyTableScan;
        it->tid = tid;
        vals[0].i32 = handle;
        return nullptr;
    }

    // Inside an active transaction: materialize visible view (committed - deletes + tx inserts)
    // with strict host RAM cap and per-row boundaries so varlen rows are never split across chunks.
    it->kind = RowIterState::Kind::Materialized;
    const size_t budget = ComputeIterByteBudget(ctx);
    bool limit_exceeded = false;
    auto res = ctx->db->ScanTable(tid, [&](const Table& t, RowPointer p) {
        if (!AppendRowBounded(t, p, *ctx->db, *it, budget)) {
            limit_exceeded = true;
            return false;
        }
        return true;
    });
    if (limit_exceeded) {
        ctx->last_error = Error(ErrorCode::OutOfMemory, "Table scan exceeded iterator memory limit");
        it->Reset();
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::OutOfMemory);
        return nullptr;
    }
    if (!res) {
        ctx->last_error = res.error();
        it->Reset();
        vals[0].i32 = -static_cast<int32_t>(res.error().Code());
        return nullptr;
    }
    vals[0].i32 = handle;
    return nullptr;
}

// index_scan_point(table_id: i32, index_id: i32, key_ptr: i32, key_len: i32) -> i32 (iter_id)
wasm_trap_t* AbiIndexScanPoint(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const TableId tid = static_cast<TableId>(vals[0].i32);
    const IndexId iid = static_cast<IndexId>(vals[1].i32);
    const int32_t kptr = vals[2].i32;
    const int32_t klen = vals[3].i32;
    if (!ctx || !ctx->db || !CheckBounds(ctx, sctx, kptr, klen)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    const Table* tbl = ctx->db->GetTable(tid);
    if (!tbl) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::TableDoesNotExist);
        return nullptr;
    }
    const TypedIndex* idx = tbl->GetIndexById(iid);
    if (!idx) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::NotFound);
        return nullptr;
    }
    auto key_res = DecodeWbinKey(idx->ColType(),
                                 std::span<const uint8_t>(ctx->mem_data + kptr, static_cast<size_t>(klen)));
    if (!key_res) {
        ctx->last_error = key_res.error();
        vals[0].i32 = -static_cast<int32_t>(key_res.error().Code());
        return nullptr;
    }
    const int32_t handle = ctx->AllocIterator();
    if (handle < 0) {
        ctx->last_error = Error(ErrorCode::OutOfMemory, "Maximum open iterators (64) exceeded");
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::OutOfMemory);
        return nullptr;
    }
    RowIterState* it = ctx->GetIterator(handle);
    it->kind = RowIterState::Kind::Materialized;
    const size_t budget = ComputeIterByteBudget(ctx);
    bool limit_exceeded = false;
    auto res = ctx->db->ScanIndexPoint(tid, iid, *key_res, [&](const Table& t, RowPointer p) {
        if (!AppendRowBounded(t, p, *ctx->db, *it, budget)) {
            limit_exceeded = true;
            return false;
        }
        return true;
    });
    if (limit_exceeded) {
        ctx->last_error = Error(ErrorCode::OutOfMemory, "Index scan exceeded 16 MiB iterator memory limit");
        it->Reset();
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::OutOfMemory);
        return nullptr;
    }
    if (!res) {
        ctx->last_error = res.error();
        it->Reset();
        vals[0].i32 = -static_cast<int32_t>(res.error().Code());
        return nullptr;
    }
    vals[0].i32 = handle;
    return nullptr;
}

// index_scan_range(table_id: i32, index_id: i32, lo_ptr: i32, lo_len: i32, hi_ptr: i32, hi_len: i32, flags: i32) -> i32
wasm_trap_t* AbiIndexScanRange(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const TableId tid = static_cast<TableId>(vals[0].i32);
    const IndexId iid = static_cast<IndexId>(vals[1].i32);
    const int32_t lo_ptr = vals[2].i32;
    const int32_t lo_len = vals[3].i32;
    const int32_t hi_ptr = vals[4].i32;
    const int32_t hi_len = vals[5].i32;
    const int32_t flags  = vals[6].i32;
    if (!ctx || !ctx->db) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::Internal);
        return nullptr;
    }
    const Table* tbl = ctx->db->GetTable(tid);
    if (!tbl) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::TableDoesNotExist);
        return nullptr;
    }
    const TypedIndex* idx = tbl->GetIndexById(iid);
    if (!idx) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::NotFound);
        return nullptr;
    }

    const bool has_lo = (flags & 0x01) != 0;
    const bool lo_inc = (flags & 0x02) != 0;
    const bool has_hi = (flags & 0x04) != 0;
    const bool hi_inc = (flags & 0x08) != 0;

    if (has_lo && !CheckBounds(ctx, sctx, lo_ptr, lo_len)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    if (has_hi && !CheckBounds(ctx, sctx, hi_ptr, hi_len)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }

    std::optional<KeyView> lo_key;
    std::optional<KeyView> hi_key;
    if (has_lo) {
        auto kr = DecodeWbinKey(idx->ColType(),
                                std::span<const uint8_t>(ctx->mem_data + lo_ptr, static_cast<size_t>(lo_len)));
        if (!kr) {
            ctx->last_error = kr.error();
            vals[0].i32 = -static_cast<int32_t>(kr.error().Code());
            return nullptr;
        }
        lo_key = *kr;
    }
    if (has_hi) {
        auto kr = DecodeWbinKey(idx->ColType(),
                                std::span<const uint8_t>(ctx->mem_data + hi_ptr, static_cast<size_t>(hi_len)));
        if (!kr) {
            ctx->last_error = kr.error();
            vals[0].i32 = -static_cast<int32_t>(kr.error().Code());
            return nullptr;
        }
        hi_key = *kr;
    }

    const int32_t handle = ctx->AllocIterator();
    if (handle < 0) {
        ctx->last_error = Error(ErrorCode::OutOfMemory, "Maximum open iterators (64) exceeded");
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::OutOfMemory);
        return nullptr;
    }
    RowIterState* it = ctx->GetIterator(handle);
    it->kind = RowIterState::Kind::Materialized;
    const size_t budget = ComputeIterByteBudget(ctx);
    bool limit_exceeded = false;
    auto res = ctx->db->ScanIndexRange(
        tid, iid, lo_key ? &*lo_key : nullptr, lo_inc, hi_key ? &*hi_key : nullptr, hi_inc,
        [&](const Table& t, RowPointer p) {
            if (!AppendRowBounded(t, p, *ctx->db, *it, budget)) {
                limit_exceeded = true;
                return false;
            }
            return true;
        });
    if (limit_exceeded) {
        ctx->last_error = Error(ErrorCode::OutOfMemory, "Index range scan exceeded 16 MiB iterator memory limit");
        it->Reset();
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::OutOfMemory);
        return nullptr;
    }
    if (!res) {
        ctx->last_error = res.error();
        it->Reset();
        vals[0].i32 = -static_cast<int32_t>(res.error().Code());
        return nullptr;
    }
    vals[0].i32 = handle;
    return nullptr;
}

// iter_advance(iter_id: i32, dst_ptr: i32, dst_cap: i32) -> i32
// Returns complete WBIN rows bytes_copied (with kIterEofBit set if exhausted & auto-closed!).
wasm_trap_t* AbiIterAdvance(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const int32_t handle = vals[0].i32;
    const int32_t dst_ptr = vals[1].i32;
    const int32_t dst_cap = vals[2].i32;
    if (!ctx || !CheckBounds(ctx, sctx, dst_ptr, dst_cap)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    RowIterState* it = ctx->GetIterator(handle);
    if (!it) {
        vals[0].i32 = kIterEofBit;
        return nullptr;
    }

    const size_t effective_cap = std::min<size_t>(
        static_cast<size_t>(dst_cap), static_cast<size_t>(kIterLenMask));

    // Lazy streaming table scan: copies complete WBIN rows directly from pages into guest RAM
    if (it->kind == RowIterState::Kind::LazyTableScan) {
        const Table* tbl = ctx->db ? ctx->db->GetTable(it->tid) : nullptr;
        if (!tbl) {
            it->Reset();
            vals[0].i32 = kIterEofBit;
            return nullptr;
        }
        const auto& pages = tbl->Pages();
        const BlobStore& bs = ctx->db->Blobs();
        const auto& sch = tbl->Schema();
        const uint16_t stride = sch.fixed_row_size;
        const bool fast_fixed = sch.static_layout.has_value() &&
                                sch.static_layout->is_identity &&
                                stride == sch.static_layout->wbin_size;
        uint8_t* dst = ctx->mem_data + dst_ptr;
        size_t written = 0;

        while (it->page_idx < pages.size()) {
            const Page* p = pages[it->page_idx].get();
            if (!p || p->IsEmpty() || stride == 0) {
                ++it->page_idx;
                it->word_idx = 0;
                it->word_loaded = false;
                it->remaining_bits = 0;
                continue;
            }
            while (it->word_idx < p->present_bits.size()) {
                if (!it->word_loaded) {
                    it->remaining_bits = p->present_bits[it->word_idx];
                    it->word_loaded = true;
                }
                while (it->remaining_bits != 0) {
                    const unsigned bit = static_cast<unsigned>(std::countr_zero(it->remaining_bits));
                    const PageOffset off = static_cast<PageOffset>((it->word_idx * 64 + bit) * stride);
                    if (!p->IsSlotPresent(off)) {
                        it->remaining_bits &= (it->remaining_bits - 1);
                        continue;
                    }
                    if (fast_fixed) {
                        if (written + stride > effective_cap) {
                            if (written == 0) {
                                ctx->last_error = Error(ErrorCode::InvalidArgument,
                                                        "Row exceeds iterator destination buffer capacity");
                                vals[0].i32 = -static_cast<int32_t>(ErrorCode::InvalidArgument);
                                return nullptr;
                            }
                            vals[0].i32 = static_cast<int32_t>(written);
                            return nullptr;
                        }
                        std::memcpy(dst + written, p->data.data() + off, stride);
                        written += stride;
                    } else {
                        const RowPointer rptr = RowPointer::Make(
                            SquashedOffset::CommittedState, static_cast<PageIndex>(it->page_idx), off);
                        const size_t row_sz = tbl->RowWbinByteSize(rptr, bs);
                        if (written + row_sz > effective_cap) {
                            if (written == 0) {
                                ctx->last_error = Error(ErrorCode::InvalidArgument,
                                                        "Row exceeds iterator destination buffer capacity");
                                vals[0].i32 = -static_cast<int32_t>(ErrorCode::InvalidArgument);
                                return nullptr;
                            }
                            // Keep current bit set so the next iter_advance resumes at this exact row
                            vals[0].i32 = static_cast<int32_t>(written);
                            return nullptr;
                        }
                        const size_t copied = tbl->ReadRowWbinInto(rptr, bs, dst + written, effective_cap - written);
                        written += copied;
                    }
                    it->remaining_bits &= (it->remaining_bits - 1);
                }
                ++it->word_idx;
                it->word_loaded = false;
            }
            ++it->page_idx;
            it->word_idx = 0;
            it->word_loaded = false;
            it->remaining_bits = 0;
        }

        it->Reset();
        vals[0].i32 = static_cast<int32_t>(written) | kIterEofBit;
        return nullptr;
    }

    // Materialized iterator: always copy on exact WBIN row boundaries using row_ends
    if (it->row_idx >= it->row_ends.size()) {
        it->Reset();
        vals[0].i32 = kIterEofBit;
        return nullptr;
    }

    const size_t first_len = static_cast<size_t>(it->row_ends[it->row_idx]) - it->read_pos;
    if (first_len > effective_cap) {
        ctx->last_error = Error(ErrorCode::InvalidArgument,
                                "Row exceeds iterator destination buffer capacity");
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::InvalidArgument);
        return nullptr;
    }

    const uint32_t max_end = static_cast<uint32_t>(
        std::min<uint64_t>(static_cast<uint64_t>(it->read_pos) + effective_cap,
                           static_cast<uint64_t>(it->data.size())));
    auto begin_it = it->row_ends.begin() + static_cast<ptrdiff_t>(it->row_idx);
    auto upper = std::upper_bound(begin_it, it->row_ends.end(), max_end);
    const size_t next_row_idx = static_cast<size_t>(upper - it->row_ends.begin());
    const size_t end_off = it->row_ends[next_row_idx - 1];
    const size_t n = end_off - it->read_pos;
    if (n > 0) {
        std::memcpy(ctx->mem_data + dst_ptr, it->data.data() + it->read_pos, n);
    }
    it->read_pos = end_off;
    it->row_idx = next_row_idx;
    if (it->row_idx >= it->row_ends.size()) {
        it->Reset(); // Auto-close on EOF!
        vals[0].i32 = static_cast<int32_t>(n) | kIterEofBit;
    } else {
        vals[0].i32 = static_cast<int32_t>(n);
    }
    return nullptr;
}

// iter_close(iter_id: i32) -> void
wasm_trap_t* AbiIterClose(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    if (ctx) {
        if (RowIterState* it = ctx->GetIterator(vals[0].i32)) {
            it->Reset();
        }
    }
    return nullptr;
}

// row_insert(table_id: i32, row_ptr: i32, row_len: i32) -> i32
wasm_trap_t* AbiRowInsert(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const TableId tid = static_cast<TableId>(vals[0].i32);
    const int32_t ptr = vals[1].i32;
    const int32_t len = vals[2].i32;
    if (!ctx || !ctx->db || !CheckBounds(ctx, sctx, ptr, len)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    auto res = ctx->db->InsertRowMut(tid, std::span<uint8_t>(ctx->mem_data + ptr, static_cast<size_t>(len)));
    if (!res) {
        ctx->last_error = res.error();
        vals[0].i32 = -static_cast<int32_t>(res.error().Code());
        return nullptr;
    }
    vals[0].i32 = 0;
    return nullptr;
}

// rows_insert_batch(table_id: i32, buf_ptr: i32, buf_len: i32) -> i32
wasm_trap_t* AbiRowsInsertBatch(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const TableId tid = static_cast<TableId>(vals[0].i32);
    const int32_t ptr = vals[1].i32;
    const int32_t len = vals[2].i32;
    if (!ctx || !ctx->db || !CheckBounds(ctx, sctx, ptr, len)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    auto res = ctx->db->InsertBatch(tid, std::span<const uint8_t>(ctx->mem_data + ptr, static_cast<size_t>(len)));
    if (!res) {
        ctx->last_error = res.error();
        vals[0].i32 = -static_cast<int32_t>(res.error().Code());
        return nullptr;
    }
    vals[0].i32 = static_cast<int32_t>(*res);
    return nullptr;
}

// row_update_by_index(table_id: i32, index_id: i32, row_ptr: i32, row_len: i32) -> i32
wasm_trap_t* AbiRowUpdateByIndex(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const TableId tid = static_cast<TableId>(vals[0].i32);
    const IndexId iid = static_cast<IndexId>(vals[1].i32);
    const int32_t ptr = vals[2].i32;
    const int32_t len = vals[3].i32;
    if (!ctx || !ctx->db || !CheckBounds(ctx, sctx, ptr, len)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    auto res = ctx->db->UpdateByUniqueIndex(
        tid, iid, std::span<const uint8_t>(ctx->mem_data + ptr, static_cast<size_t>(len)));
    if (!res) {
        ctx->last_error = res.error();
        vals[0].i32 = -static_cast<int32_t>(res.error().Code());
        return nullptr;
    }
    vals[0].i32 = *res ? 1 : 0;
    return nullptr;
}

// rows_update_batch(table_id: i32, index_id: i32, buf_ptr: i32, buf_len: i32) -> i32
wasm_trap_t* AbiRowsUpdateBatch(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const TableId tid = static_cast<TableId>(vals[0].i32);
    const IndexId iid = static_cast<IndexId>(vals[1].i32);
    const int32_t ptr = vals[2].i32;
    const int32_t len = vals[3].i32;
    if (!ctx || !ctx->db || !CheckBounds(ctx, sctx, ptr, len)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    auto res = ctx->db->UpdateBatchByUniqueIndex(
        tid, iid, std::span<const uint8_t>(ctx->mem_data + ptr, static_cast<size_t>(len)));
    if (!res) {
        ctx->last_error = res.error();
        vals[0].i32 = -static_cast<int32_t>(res.error().Code());
        return nullptr;
    }
    vals[0].i32 = static_cast<int32_t>(*res);
    return nullptr;
}

// row_delete_by_index(table_id: i32, index_id: i32, key_ptr: i32, key_len: i32) -> i32
wasm_trap_t* AbiRowDeleteByIndex(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const TableId tid = static_cast<TableId>(vals[0].i32);
    const IndexId iid = static_cast<IndexId>(vals[1].i32);
    const int32_t kptr = vals[2].i32;
    const int32_t klen = vals[3].i32;
    if (!ctx || !ctx->db || !CheckBounds(ctx, sctx, kptr, klen)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    const Table* tbl = ctx->db->GetTable(tid);
    if (!tbl) { vals[0].i32 = -static_cast<int32_t>(ErrorCode::TableDoesNotExist); return nullptr; }
    const TypedIndex* idx = tbl->GetIndexById(iid);
    if (!idx) { vals[0].i32 = -static_cast<int32_t>(ErrorCode::NotFound); return nullptr; }
    auto kr = DecodeWbinKey(idx->ColType(),
                            std::span<const uint8_t>(ctx->mem_data + kptr, static_cast<size_t>(klen)));
    if (!kr) {
        ctx->last_error = kr.error();
        vals[0].i32 = -static_cast<int32_t>(kr.error().Code());
        return nullptr;
    }
    auto res = ctx->db->DeleteByIndexPoint(tid, iid, *kr);
    if (!res) {
        ctx->last_error = res.error();
        vals[0].i32 = -static_cast<int32_t>(res.error().Code());
        return nullptr;
    }
    vals[0].i32 = static_cast<int32_t>(*res);
    return nullptr;
}

// row_delete_range(table_id: i32, index_id: i32, lo_ptr: i32, lo_len: i32, hi_ptr: i32, hi_len: i32, flags: i32) -> i32
wasm_trap_t* AbiRowDeleteRange(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const TableId tid = static_cast<TableId>(vals[0].i32);
    const IndexId iid = static_cast<IndexId>(vals[1].i32);
    const int32_t lo_ptr = vals[2].i32;
    const int32_t lo_len = vals[3].i32;
    const int32_t hi_ptr = vals[4].i32;
    const int32_t hi_len = vals[5].i32;
    const int32_t flags  = vals[6].i32;
    if (!ctx || !ctx->db) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::Internal);
        return nullptr;
    }
    const Table* tbl = ctx->db->GetTable(tid);
    if (!tbl) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::TableDoesNotExist);
        return nullptr;
    }
    const TypedIndex* idx = tbl->GetIndexById(iid);
    if (!idx) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::NotFound);
        return nullptr;
    }

    const bool has_lo = (flags & 0x01) != 0;
    const bool lo_inc = (flags & 0x02) != 0;
    const bool has_hi = (flags & 0x04) != 0;
    const bool hi_inc = (flags & 0x08) != 0;

    if (has_lo && !CheckBounds(ctx, sctx, lo_ptr, lo_len)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    if (has_hi && !CheckBounds(ctx, sctx, hi_ptr, hi_len)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }

    std::optional<KeyView> lo_key;
    std::optional<KeyView> hi_key;
    if (has_lo) {
        auto kr = DecodeWbinKey(idx->ColType(),
                                std::span<const uint8_t>(ctx->mem_data + lo_ptr, static_cast<size_t>(lo_len)));
        if (!kr) {
            ctx->last_error = kr.error();
            vals[0].i32 = -static_cast<int32_t>(kr.error().Code());
            return nullptr;
        }
        lo_key = *kr;
    }
    if (has_hi) {
        auto kr = DecodeWbinKey(idx->ColType(),
                                std::span<const uint8_t>(ctx->mem_data + hi_ptr, static_cast<size_t>(hi_len)));
        if (!kr) {
            ctx->last_error = kr.error();
            vals[0].i32 = -static_cast<int32_t>(kr.error().Code());
            return nullptr;
        }
        hi_key = *kr;
    }

    auto res = ctx->db->DeleteByIndexRange(
        tid, iid, lo_key ? &*lo_key : nullptr, lo_inc, hi_key ? &*hi_key : nullptr, hi_inc);
    if (!res) {
        ctx->last_error = res.error();
        vals[0].i32 = -static_cast<int32_t>(res.error().Code());
        return nullptr;
    }
    vals[0].i32 = static_cast<int32_t>(*res);
    return nullptr;
}

// table_clear(table_id: i32) -> i32
wasm_trap_t* AbiTableClear(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const TableId tid = static_cast<TableId>(vals[0].i32);
    if (!ctx || !ctx->db) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::Internal);
        return nullptr;
    }
    auto res = ctx->db->ClearTable(tid);
    if (!res) {
        ctx->last_error = res.error();
        vals[0].i32 = -static_cast<int32_t>(res.error().Code());
        return nullptr;
    }
    vals[0].i32 = 0;
    return nullptr;
}

// log(level: i32, msg_ptr: i32, msg_len: i32) -> void
wasm_trap_t* AbiLog(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const int32_t level = vals[0].i32;
    const int32_t ptr = vals[1].i32;
    const int32_t len = vals[2].i32;
    if (!ctx || !CheckBounds(ctx, sctx, ptr, len)) return nullptr;
    const size_t n = std::min<size_t>(static_cast<size_t>(len), kMaxGuestErrorMsgBytes);
    std::string_view msg(reinterpret_cast<const char*>(ctx->mem_data + ptr), n);
    const uint8_t norm_level = (level >= 0 && level <= 4) ? static_cast<uint8_t>(level) : uint8_t{2};
    if (ctx->logs != nullptr) {
        const auto now_ms = std::chrono::time_point_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now())
                                .time_since_epoch()
                                .count();
        ctx->logs->Push(now_ms, norm_level, msg);
    }
    switch (level) {
        case 0: LOG_TRACE("[whisk:{}] {}", ctx->module_name, msg); break;
        case 1: LOG_DEBUG("[whisk:{}] {}", ctx->module_name, msg); break;
        case 3: LOG_WARN("[whisk:{}] {}", ctx->module_name, msg); break;
        case 4: LOG_ERROR("[whisk:{}] {}", ctx->module_name, msg); break;
        default: LOG_INFO("[whisk:{}] {}", ctx->module_name, msg); break;
    }
    return nullptr;
}

// caller_id() -> i64 (u64 SessionId)
wasm_trap_t* AbiCallerId(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    vals[0].i64 = ctx ? static_cast<int64_t>(ctx->session_id) : int64_t{0};
    return nullptr;
}

// schedule_tick(interval_ms: i64) -> i32
wasm_trap_t* AbiScheduleTick(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const int64_t interval_ms = vals[0].i64;
    if (!ctx) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::Internal);
        return nullptr;
    }
    if (interval_ms < 0) {
        ctx->last_error = Error(ErrorCode::InvalidArgument, "schedule_tick interval_ms must be non-negative");
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::InvalidArgument);
        return nullptr;
    }
    if (interval_ms > 0 && !ctx->has_tick_fn) {
        ctx->last_error = Error(ErrorCode::NotFound, "Module does not export __tick__");
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::NotFound);
        return nullptr;
    }
    ctx->pending_tick_interval_ms = static_cast<uint64_t>(interval_ms);
    vals[0].i32 = 0;
    return nullptr;
}

// now_ms() -> i64
wasm_trap_t* AbiNowMs(void*, wasmtime_caller_t*, wasmtime_val_raw_t* vals, size_t) {
    const auto now = std::chrono::time_point_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now());
    vals[0].i64 = now.time_since_epoch().count();
    return nullptr;
}

// last_error(dst_ptr: i32, dst_cap: i32) -> i32
wasm_trap_t* AbiLastError(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const int32_t dst_ptr = vals[0].i32;
    const int32_t dst_cap = vals[1].i32;
    if (!ctx || !CheckBounds(ctx, sctx, dst_ptr, dst_cap)) {
        vals[0].i32 = -static_cast<int32_t>(ErrorCode::WasmMemoryOutOfBounds);
        return nullptr;
    }
    if (!ctx->last_error.has_value()) {
        vals[0].i32 = 0;
        return nullptr;
    }
    const std::string& msg = ctx->last_error->Message();
    const size_t n = std::min(msg.size(), static_cast<size_t>(dst_cap));
    if (n > 0) std::memcpy(ctx->mem_data + dst_ptr, msg.data(), n);
    vals[0].i32 = static_cast<int32_t>(n);
    return nullptr;
}

// set_error(msg_ptr: i32, msg_len: i32) -> void
wasm_trap_t* AbiSetError(void*, wasmtime_caller_t* caller, wasmtime_val_raw_t* vals, size_t) {
    wasmtime_context_t* sctx = nullptr;
    WhiskCallContext* ctx = GetCtx(caller, sctx);
    const int32_t ptr = vals[0].i32;
    const int32_t len = vals[1].i32;
    if (!ctx || !CheckBounds(ctx, sctx, ptr, len)) return nullptr;
    const size_t n = std::min<size_t>(static_cast<size_t>(len), kMaxGuestErrorMsgBytes);
    std::string_view msg(reinterpret_cast<const char*>(ctx->mem_data + ptr), n);
    ctx->last_error = Error(ErrorCode::WasmError, std::string(msg));
    return nullptr;
}

Result<void> DefineUnchecked(wasmtime_linker_t* linker, std::string_view name,
                             std::vector<wasm_valtype_t*> params,
                             std::vector<wasm_valtype_t*> results,
                             wasmtime_func_unchecked_callback_t cb) {
    wasm_valtype_vec_t pv{};
    if (params.empty()) wasm_valtype_vec_new_empty(&pv);
    else wasm_valtype_vec_new(&pv, params.size(), params.data());

    wasm_valtype_vec_t rv{};
    if (results.empty()) wasm_valtype_vec_new_empty(&rv);
    else wasm_valtype_vec_new(&rv, results.size(), results.data());

    wasm_functype_t* ty = wasm_functype_new(&pv, &rv);
    wasmtime_error_t* err = wasmtime_linker_define_func_unchecked(
        linker, "whisk", 5, name.data(), name.size(), ty, cb, nullptr, nullptr);
    wasm_functype_delete(ty);
    if (err) {
        return std::unexpected(WasmRuntime::TranslateError(err));
    }
    return {};
}

} // namespace

Result<void> RegisterHostAbi(wasmtime_linker_t* linker) {
    D_ASSERT(linker != nullptr);
    auto i32 = []() { return wasm_valtype_new_i32(); };
    auto i64 = []() { return wasm_valtype_new_i64(); };

    if (auto r = DefineUnchecked(linker, "table_id", {i32(), i32()}, {i32()}, AbiTableId); !r) return r;
    if (auto r = DefineUnchecked(linker, "index_id", {i32(), i32(), i32()}, {i32()}, AbiIndexId); !r) return r;
    if (auto r = DefineUnchecked(linker, "create_table", {i32(), i32()}, {i32()}, AbiCreateTable); !r) return r;
    if (auto r = DefineUnchecked(linker, "create_index", {i32(), i32(), i32(), i32(), i32()}, {i32()}, AbiCreateIndex); !r) return r;
    if (auto r = DefineUnchecked(linker, "table_count", {i32()}, {i64()}, AbiTableCount); !r) return r;

    if (auto r = DefineUnchecked(linker, "row_get_pk", {i32(), i64(), i32(), i32()}, {i32()}, AbiRowGetPk); !r) return r;
    if (auto r = DefineUnchecked(linker, "table_scan_into", {i32(), i32(), i32()}, {i32()}, AbiTableScanInto); !r) return r;
    if (auto r = DefineUnchecked(linker, "table_scan", {i32()}, {i32()}, AbiTableScan); !r) return r;
    if (auto r = DefineUnchecked(linker, "index_scan_point", {i32(), i32(), i32(), i32()}, {i32()}, AbiIndexScanPoint); !r) return r;
    if (auto r = DefineUnchecked(linker, "index_scan_range",
                                 {i32(), i32(), i32(), i32(), i32(), i32(), i32()}, {i32()}, AbiIndexScanRange); !r) return r;
    if (auto r = DefineUnchecked(linker, "iter_advance", {i32(), i32(), i32()}, {i32()}, AbiIterAdvance); !r) return r;
    if (auto r = DefineUnchecked(linker, "iter_close", {i32()}, {}, AbiIterClose); !r) return r;

    if (auto r = DefineUnchecked(linker, "row_insert", {i32(), i32(), i32()}, {i32()}, AbiRowInsert); !r) return r;
    if (auto r = DefineUnchecked(linker, "rows_insert_batch", {i32(), i32(), i32()}, {i32()}, AbiRowsInsertBatch); !r) return r;
    if (auto r = DefineUnchecked(linker, "row_update_by_index", {i32(), i32(), i32(), i32()}, {i32()}, AbiRowUpdateByIndex); !r) return r;
    if (auto r = DefineUnchecked(linker, "rows_update_batch", {i32(), i32(), i32(), i32()}, {i32()}, AbiRowsUpdateBatch); !r) return r;
    if (auto r = DefineUnchecked(linker, "row_delete_by_index", {i32(), i32(), i32(), i32()}, {i32()}, AbiRowDeleteByIndex); !r) return r;
    if (auto r = DefineUnchecked(linker, "row_delete_range",
                                 {i32(), i32(), i32(), i32(), i32(), i32(), i32()}, {i32()}, AbiRowDeleteRange); !r) return r;
    if (auto r = DefineUnchecked(linker, "table_clear", {i32()}, {i32()}, AbiTableClear); !r) return r;

    if (auto r = DefineUnchecked(linker, "log", {i32(), i32(), i32()}, {}, AbiLog); !r) return r;
    if (auto r = DefineUnchecked(linker, "now_ms", {}, {i64()}, AbiNowMs); !r) return r;
    if (auto r = DefineUnchecked(linker, "last_error", {i32(), i32()}, {i32()}, AbiLastError); !r) return r;
    if (auto r = DefineUnchecked(linker, "set_error", {i32(), i32()}, {}, AbiSetError); !r) return r;
    if (auto r = DefineUnchecked(linker, "caller_id", {}, {i64()}, AbiCallerId); !r) return r;
    if (auto r = DefineUnchecked(linker, "schedule_tick", {i64()}, {i32()}, AbiScheduleTick); !r) return r;

    return {};
}

} // namespace database
