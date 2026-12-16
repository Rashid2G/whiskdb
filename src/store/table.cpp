#include "store/table.hpp"
#include "store/wbin.hpp"

#include <cstring>

namespace database {

Table::Table(TableSchema schema, SquashedOffset state_tag, PagePool* pool, bool unique_indexes_only)
    : schema_(std::move(schema)),
      state_tag_(state_tag),
      pool_(pool),
      unique_indexes_only_(unique_indexes_only),
      non_unique_built_(!unique_indexes_only) {
    indexes_.reserve(schema_.indexes.size());
    for (const auto& def : schema_.indexes) {
        indexes_.push_back(TypedIndex::Create(def, schema_.columns[def.col_id].type));
    }
    RefreshPrimaryKeyPtr();
}

Table::~Table() {
    if (pool_) {
        for (auto& p : pages_) {
            if (p) pool_->Release(std::move(p));
        }
    }
}

void Table::RefreshPrimaryKeyPtr() noexcept {
    pk_index_ = nullptr;
    if (schema_.primary_key_index) {
        for (auto& idx : indexes_) {
            if (idx.Def().id == *schema_.primary_key_index) {
                pk_index_ = &idx;
                break;
            }
        }
    }
}

uint16_t Table::EstimateGranules(std::span<const uint8_t> wbin) const noexcept {
    if (!schema_.has_varlen) return 0;
    uint16_t total = 0;
    size_t pos = schema_.null_bitmap_bytes;
    for (ColId i = 0; i < static_cast<ColId>(schema_.columns.size()); ++i) {
        const ColumnType t = schema_.columns[i].type;
        if (IsVarLenType(t)) {
            uint32_t len = 0;
            std::memcpy(&len, wbin.data() + pos, sizeof(uint32_t));
            total = static_cast<uint16_t>(total + Page::GranulesNeeded(len));
            pos += sizeof(uint32_t) + len;
        } else {
            pos += FixedTypeSize(t);
        }
    }
    return total;
}

PageIndex Table::AcquirePageForRow(uint16_t needed_granules) {
    // Fast path: check cached active insert page first (O(1))
    if (active_insert_page_ < pages_.size() && pages_[active_insert_page_] &&
        pages_[active_insert_page_]->CanFitRow(needed_granules)) {
        return active_insert_page_;
    }

    // Check existing pages from back (most likely to have free space)
    for (size_t i = pages_.size(); i > 0; --i) {
        const PageIndex pi = static_cast<PageIndex>(i - 1);
        if (pages_[pi] && pages_[pi]->CanFitRow(needed_granules)) {
            active_insert_page_ = pi;
            return pi;
        }
    }

    // Allocate new page from pool
    std::unique_ptr<Page> p = pool_ ? pool_->Acquire(schema_.fixed_row_size) : std::make_unique<Page>();
    if (!pool_) p->Reset(schema_.fixed_row_size);

    PageIndex pi = 0;
    if (!free_page_slots_.empty()) {
        pi = free_page_slots_.back();
        free_page_slots_.pop_back();
        pages_[pi] = std::move(p);
    } else {
        pi = static_cast<PageIndex>(pages_.size());
        pages_.push_back(std::move(p));
    }
    active_insert_page_ = pi;
    return pi;
}

Result<RowPointer> Table::InsertWbin(std::span<const uint8_t> wbin, BlobStore& blobs,
                                     bool update_indexes, bool skip_unique_precheck) {
    // Fast uniqueness pre-check only needed when there are multiple indexes (avoids double lookup on 1-index tables!)
    if (update_indexes && !skip_unique_precheck && indexes_.size() > 1) {
        for (const auto& idx : indexes_) {
            if (!non_unique_built_ && !idx.IsUnique()) continue;
            if (idx.IsUnique()) {
                const KeyView k = ExtractKeyFromWbin(schema_, idx.Def().col_id, wbin);
                if (!k.is_null && !idx.FindUnique(k).IsNull()) {
                    return MAKE_ERROR(ErrorCode::AlreadyExists,
                                      "Unique constraint violation on table '{}' index '{}'",
                                      schema_.name, idx.Def().name);
                }
            }
        }
    }

    const uint16_t granules = EstimateGranules(wbin);
    const PageIndex pi = AcquirePageForRow(granules);
    const PageOffset off = pages_[pi]->InsertRowWbin(schema_, wbin, blobs);
    if (off == Page::kPageEnd) {
        return MAKE_ERROR(ErrorCode::OutOfMemory, "Row too large to fit in a 64 KiB page for table '{}'", schema_.name);
    }

    const RowPointer ptr = RowPointer::Make(state_tag_, pi, off);
    if (update_indexes) {
        for (size_t i = 0; i < indexes_.size(); ++i) {
            if (!non_unique_built_ && !indexes_[i].IsUnique()) continue;
            const KeyView k = ExtractKeyFromWbin(schema_, indexes_[i].Def().col_id, wbin);
            if (auto res = indexes_[i].Insert(k, ptr); !res) {
                // Rollback previously inserted indexes + page slot
                for (size_t j = 0; j < i; ++j) {
                    if (!non_unique_built_ && !indexes_[j].IsUnique()) continue;
                    const KeyView kj = ExtractKeyFromWbin(schema_, indexes_[j].Def().col_id, wbin);
                    indexes_[j].Erase(kj, ptr);
                }
                pages_[pi]->DeleteRow(schema_, off, blobs);
                return std::unexpected(res.error());
            }
        }
    } else {
        replay_pk_synced_ = false;
    }

    ++row_count_;
    return ptr;
}

Result<RowPointer> Table::InsertWbinRaw(std::span<const uint8_t> wbin, BlobStore& blobs) {
    return InsertWbin(wbin, blobs, false);
}

bool Table::TryUpdateFixedInPlace(RowPointer ptr, std::span<const uint8_t> wbin, BlobStore& /*blobs*/) noexcept {
    if (!schema_.static_layout.has_value()) return false;
    const PageIndex pi = ptr.GetPageIndex();
    const PageOffset off = ptr.GetPageOffset();
    if (pi >= pages_.size() || !pages_[pi]) return false;

    // Only valid if all indexed columns are unchanged (including nullness)
    Page* p = pages_[pi].get();
    const uint8_t* old_slot = p->RowSlotPtr(off);
    for (const auto& idx : indexes_) {
        const ColId col = idx.Def().col_id;
        if (schema_.has_nullable && schema_.null_bitmap_bytes > 0) {
            const uint8_t bit = static_cast<uint8_t>(1U << (col & 7));
            const bool old_null = (old_slot[col >> 3] & bit) != 0;
            const bool new_null = (wbin[col >> 3] & bit) != 0;
            if (old_null != new_null) return false;
            if (old_null) continue;
        }
        const uint16_t sz = FixedTypeSize(schema_.columns[col].type);
        const uint8_t* old_p = old_slot + schema_.col_page_offsets[col];
        const uint8_t* new_p = wbin.data() + schema_.col_wbin_offsets[col];
        if (std::memcmp(old_p, new_p, sz) != 0) {
            return false;
        }
    }

    schema_.static_layout->WriteWbinToPage(wbin.data(), p->RowSlotPtr(off));
    p->header.has_hash = 0;
    return true;
}

void Table::DeleteByPtr(RowPointer ptr, BlobStore& blobs, bool update_indexes) {
    const PageIndex pi = ptr.GetPageIndex();
    const PageOffset off = ptr.GetPageOffset();
    if (pi >= pages_.size() || !pages_[pi]) return;
    Page* p = pages_[pi].get();
    if (!p->IsSlotPresent(off)) return;

    if (update_indexes) {
        for (auto& idx : indexes_) {
            if (!non_unique_built_ && !idx.IsUnique()) continue;
            const KeyView k = p->ExtractKey(schema_, off, idx.Def().col_id, blobs, key_scratch_);
            idx.Erase(k, ptr);
        }
    }

    p->DeleteRow(schema_, off, blobs);
    --row_count_;

    // Keep at least one page around if active; recycle completely empty non-first pages
    if (p->IsEmpty() && pages_.size() > 1) {
        if (active_insert_page_ == pi) {
            active_insert_page_ = std::numeric_limits<PageIndex>::max();
        }
        if (pool_) pool_->Release(std::move(pages_[pi]));
        else pages_[pi].reset();
        free_page_slots_.push_back(pi);
    } else if (active_insert_page_ == std::numeric_limits<PageIndex>::max()) {
        active_insert_page_ = pi;
    }
}

void Table::Clear(BlobStore& blobs) {
    if (schema_.has_varlen) {
        for (auto& p : pages_) {
            if (!p || p->IsEmpty()) continue;
            p->ForEachSlot([&](PageOffset off) {
                const uint8_t* slot = p->RowSlotPtr(off);
                for (ColId vc : schema_.varlen_cols) {
                    VarLenRef ref{};
                    std::memcpy(&ref, slot + schema_.col_page_offsets[vc], sizeof(VarLenRef));
                    if (ref.IsBlob()) {
                        p->FreeVarLen(ref, blobs);
                    }
                }
            });
        }
    }
    if (pool_) {
        for (auto& p : pages_) {
            if (p) pool_->Release(std::move(p));
        }
    }
    pages_.clear();
    free_page_slots_.clear();
    active_insert_page_ = std::numeric_limits<PageIndex>::max();
    for (auto& idx : indexes_) {
        idx.Clear();
    }
    row_count_ = 0;
    replay_pk_synced_ = false;
}

const TypedIndex* Table::GetIndexById(IndexId id) const noexcept {
    for (const auto& idx : indexes_) {
        if (idx.Def().id == id) return &idx;
    }
    return nullptr;
}

TypedIndex* Table::GetIndexById(IndexId id) noexcept {
    for (auto& idx : indexes_) {
        if (idx.Def().id == id) return &idx;
    }
    return nullptr;
}

Result<IndexId> Table::AddIndex(IndexDef def, const BlobStore& blobs) {
    if (def.name.empty()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Index name cannot be empty");
    }
    if (def.col_id >= schema_.columns.size()) {
        return MAKE_ERROR(ErrorCode::InvalidArgument, "Column {} out of range", def.col_id);
    }
    if (schema_.FindIndexSlotByName(def.name).has_value()) {
        return MAKE_ERROR(ErrorCode::AlreadyExists, "Index '{}' already exists on table '{}'",
                          def.name, schema_.name);
    }
    TypedIndex idx = TypedIndex::Create(def, schema_.columns[def.col_id].type);
    if (non_unique_built_ || idx.IsUnique()) {
        for (PageIndex pi = 0; pi < static_cast<PageIndex>(pages_.size()); ++pi) {
            const Page* p = pages_[pi].get();
            if (!p || p->IsEmpty()) continue;
            Result<void> err_res{};
            p->ForEachSlot([&](PageOffset off) {
                if (!err_res) return;
                const KeyView k = p->ExtractKey(schema_, off, def.col_id, blobs, key_scratch_);
                auto r = idx.Insert(k, RowPointer::Make(state_tag_, pi, off));
                if (!r) err_res = std::unexpected(r.error());
            });
            if (!err_res) return std::unexpected(err_res.error());
        }
    }

    const IndexId id = def.id;
    schema_.indexes.push_back(std::move(def));
    indexes_.push_back(std::move(idx));
    RefreshPrimaryKeyPtr();
    return id;
}

Result<IndexDef> Table::DropIndex(IndexId index_id) {
    if (schema_.primary_key_index.has_value() && *schema_.primary_key_index == index_id) {
        return MAKE_ERROR(ErrorCode::InvalidArgument,
                          "Cannot drop primary key index {} on table '{}'", index_id, schema_.name);
    }
    auto slot = schema_.FindIndexSlot(index_id);
    if (!slot) {
        return MAKE_ERROR(ErrorCode::NotFound,
                          "Index {} not found on table '{}'", index_id, schema_.name);
    }
    IndexDef removed = std::move(schema_.indexes[*slot]);
    schema_.indexes.erase(schema_.indexes.begin() + static_cast<std::ptrdiff_t>(*slot));

    for (auto it = indexes_.begin(); it != indexes_.end(); ++it) {
        if (it->Def().id == index_id) {
            indexes_.erase(it);
            break;
        }
    }
    RefreshPrimaryKeyPtr();
    return removed;
}

Result<void> Table::RebuildAllIndexes(const BlobStore& blobs) {
    bool need_recreate = (indexes_.size() != schema_.indexes.size());
    if (!need_recreate) {
        for (size_t i = 0; i < indexes_.size(); ++i) {
            const auto& d1 = indexes_[i].Def();
            const auto& d2 = schema_.indexes[i];
            if (d1.id != d2.id || d1.col_id != d2.col_id || d1.name != d2.name ||
                indexes_[i].ColType() != schema_.columns[d2.col_id].type) {
                need_recreate = true;
                break;
            }
            const ColumnType ct = schema_.columns[d2.col_id].type;
            const IndexKind expected_kind =
                (d2.kind == IndexKind::UniqueDirect &&
                 ct != ColumnType::U32 && ct != ColumnType::U64)
                    ? IndexKind::UniqueHash
                    : d2.kind;
            if (d1.kind != expected_kind) {
                need_recreate = true;
                break;
            }
        }
    }

    if (need_recreate) {
        indexes_.clear();
        indexes_.reserve(schema_.indexes.size());
        for (const auto& def : schema_.indexes) {
            indexes_.push_back(TypedIndex::Create(def, schema_.columns[def.col_id].type));
        }
    } else {
        for (auto& idx : indexes_) {
            idx.Clear();
        }
    }
    RefreshPrimaryKeyPtr();

    row_count_ = 0;
    free_page_slots_.clear();
    active_insert_page_ = std::numeric_limits<PageIndex>::max();

    for (PageIndex pi = 0; pi < static_cast<PageIndex>(pages_.size()); ++pi) {
        Page* p = pages_[pi].get();
        if (!p) {
            free_page_slots_.push_back(pi);
            continue;
        }
        if (p->IsEmpty()) {
            if (pages_.size() > 1) {
                if (pool_) pool_->Release(std::move(pages_[pi]));
                else pages_[pi].reset();
                free_page_slots_.push_back(pi);
            } else {
                active_insert_page_ = pi;
            }
            continue;
        }
        row_count_ += p->RowCount();
        Result<void> err_res{};
        p->ForEachSlot([&](PageOffset off) {
            if (!err_res) return;
            const RowPointer ptr = RowPointer::Make(state_tag_, pi, off);
            for (auto& idx : indexes_) {
                const KeyView k = p->ExtractKey(schema_, off, idx.Def().col_id, blobs, key_scratch_);
                auto r = idx.Insert(k, ptr);
                if (!r) {
                    err_res = std::unexpected(r.error());
                    return;
                }
            }
        });
        if (!err_res) return err_res;
    }
    non_unique_built_ = true;
    replay_pk_synced_ = false;
    return {};
}

Result<void> Table::RebuildPrimaryKeyIndex(const BlobStore& blobs) {
    if (!pk_index_) {
        replay_pk_synced_ = false;
        return {};
    }
    pk_index_->Clear();
    const ColId pk_col = pk_index_->Def().col_id;
    for (PageIndex pi = 0; pi < static_cast<PageIndex>(pages_.size()); ++pi) {
        const Page* p = pages_[pi].get();
        if (!p || p->IsEmpty()) continue;
        Result<void> err_res{};
        p->ForEachSlot([&](PageOffset off) {
            if (!err_res) return;
            const KeyView k = p->ExtractKey(schema_, off, pk_col, blobs, key_scratch_);
            auto r = pk_index_->Insert(k, RowPointer::Make(state_tag_, pi, off));
            if (!r) err_res = std::unexpected(r.error());
        });
        if (!err_res) return err_res;
    }
    replay_pk_synced_ = true;
    return {};
}

Result<RowPointer> Table::InsertWbinPkOnly(std::span<const uint8_t> wbin, BlobStore& blobs) {
    const uint16_t granules = EstimateGranules(wbin);
    const PageIndex pi = AcquirePageForRow(granules);
    const PageOffset off = pages_[pi]->InsertRowWbin(schema_, wbin, blobs);
    if (off == Page::kPageEnd) {
        return MAKE_ERROR(ErrorCode::OutOfMemory, "Row too large to fit in a 64 KiB page for table '{}'", schema_.name);
    }

    const RowPointer ptr = RowPointer::Make(state_tag_, pi, off);
    if (pk_index_) {
        const KeyView k = ExtractKeyFromWbin(schema_, pk_index_->Def().col_id, wbin);
        if (auto r = pk_index_->Insert(k, ptr); !r) {
            pages_[pi]->DeleteRow(schema_, off, blobs);
            return std::unexpected(r.error());
        }
    }

    ++row_count_;
    return ptr;
}

void Table::DeleteByPtrPkOnly(RowPointer ptr, BlobStore& blobs) {
    const PageIndex pi = ptr.GetPageIndex();
    const PageOffset off = ptr.GetPageOffset();
    if (pi >= pages_.size() || !pages_[pi]) return;
    Page* p = pages_[pi].get();
    if (!p->IsSlotPresent(off)) return;

    if (pk_index_) {
        const KeyView k = p->ExtractKey(schema_, off, pk_index_->Def().col_id, blobs, key_scratch_);
        pk_index_->Erase(k, ptr);
    }

    p->DeleteRow(schema_, off, blobs);
    --row_count_;

    if (p->IsEmpty() && pages_.size() > 1) {
        if (active_insert_page_ == pi) {
            active_insert_page_ = std::numeric_limits<PageIndex>::max();
        }
        if (pool_) pool_->Release(std::move(pages_[pi]));
        else pages_[pi].reset();
        free_page_slots_.push_back(pi);
    } else if (active_insert_page_ == std::numeric_limits<PageIndex>::max()) {
        active_insert_page_ = pi;
    }
}

void Table::ReadRowWbinAppend(RowPointer ptr, const BlobStore& blobs, std::vector<uint8_t>& out) const {
    const Page* p = GetPage(ptr.GetPageIndex());
    if (!p) return;
    p->ReadRowWbinAppend(schema_, ptr.GetPageOffset(), blobs, out);
}

size_t Table::ReadRowWbinInto(RowPointer ptr, const BlobStore& blobs, uint8_t* dst, size_t cap) const noexcept {
    const Page* p = GetPage(ptr.GetPageIndex());
    if (!p) return 0;
    return p->ReadRowWbinInto(schema_, ptr.GetPageOffset(), blobs, dst, cap);
}

size_t Table::RowWbinByteSize(RowPointer ptr, const BlobStore& blobs) const noexcept {
    const Page* p = GetPage(ptr.GetPageIndex());
    if (!p) return 0;
    return p->RowWbinByteSize(schema_, ptr.GetPageOffset(), blobs);
}

void Table::ClearRetainCapacity(BlobStore& blobs) {
    const bool already_clean =
        (row_count_ == 0) && free_page_slots_.empty() &&
        (pages_.empty() ||
         (pages_.size() == 1 && pages_[0] &&
          pages_[0]->header.fixed_hwm == 0 && pages_[0]->header.var_hwm == Page::kDataSize));
    if (already_clean) {
        non_unique_built_ = !unique_indexes_only_;
        replay_pk_synced_ = false;
        return;
    }
    if (row_count_ > 0 && schema_.has_varlen) {
        for (auto& p : pages_) {
            if (!p || p->IsEmpty()) continue;
            p->ForEachSlot([&](PageOffset off) {
                const uint8_t* slot = p->RowSlotPtr(off);
                for (ColId vc : schema_.varlen_cols) {
                    VarLenRef ref{};
                    std::memcpy(&ref, slot + schema_.col_page_offsets[vc], sizeof(VarLenRef));
                    if (ref.IsBlob()) p->FreeVarLen(ref, blobs);
                }
            });
        }
    }
    // Retain at most one non-null page at slot 0; return all other pages to pool
    std::unique_ptr<Page> kept;
    for (auto& p : pages_) {
        if (!p) continue;
        if (!kept) {
            kept = std::move(p);
        } else if (pool_) {
            pool_->Release(std::move(p));
        }
    }
    pages_.clear();
    if (kept) {
        kept->Reset(schema_.fixed_row_size);
        pages_.push_back(std::move(kept));
        active_insert_page_ = 0;
    } else {
        active_insert_page_ = std::numeric_limits<PageIndex>::max();
    }
    free_page_slots_.clear();
    for (auto& idx : indexes_) {
        if (!non_unique_built_ && !idx.IsUnique()) continue;
        idx.ClearRetainCapacity();
    }
    row_count_ = 0;
    non_unique_built_ = !unique_indexes_only_;
    replay_pk_synced_ = false;
}

void Table::EnsureAllIndexesBuilt(const BlobStore& blobs) {
    if (non_unique_built_) return;
    non_unique_built_ = true;
    for (auto& idx : indexes_) {
        if (idx.IsUnique()) continue;
        idx.Clear();
    }
    for (PageIndex pi = 0; pi < static_cast<PageIndex>(pages_.size()); ++pi) {
        const Page* p = pages_[pi].get();
        if (!p || p->IsEmpty()) continue;
        p->ForEachSlot([&](PageOffset off) {
            const RowPointer ptr = RowPointer::Make(state_tag_, pi, off);
            for (auto& idx : indexes_) {
                if (idx.IsUnique()) continue;
                const KeyView k = p->ExtractKey(schema_, off, idx.Def().col_id, blobs, key_scratch_);
                (void)idx.Insert(k, ptr);
            }
        });
    }
}

uint32_t Table::ScanAllToWbin(const BlobStore& blobs, std::vector<uint8_t>& out) const {
    if (row_count_ == 0) return 0;
    const uint16_t stride = schema_.fixed_row_size;
    uint32_t count = 0;

    if (schema_.static_layout.has_value()) {
        const StaticLayout& layout = *schema_.static_layout;
        const size_t wlen = layout.wbin_size;
        const size_t old_sz = out.size();
        out.resize(old_sz + static_cast<size_t>(row_count_) * wlen);
        uint8_t* dst = out.data() + old_sz;

        if (layout.is_identity) {
            for (const auto& p_ptr : pages_) {
                const Page* p = p_ptr.get();
                if (!p || p->IsEmpty()) continue;
                const uint8_t* pdata = p->data.data();
                // Ultra-fast contiguous page fast path when no holes exist!
                if (p->header.fixed_free_head == Page::kPageEnd && stride == wlen) {
                    const size_t bytes = static_cast<size_t>(p->header.row_count) * wlen;
                    std::memcpy(dst, pdata, bytes);
                    dst += bytes;
                    count += p->header.row_count;
                    continue;
                }
                for (size_t wi = 0; wi < p->present_bits.size(); ++wi) {
                    uint64_t word = p->present_bits[wi];
                    while (word != 0) {
                        const unsigned b = static_cast<unsigned>(std::countr_zero(word));
                        std::memcpy(dst, pdata + (wi * 64 + b) * stride, wlen);
                        dst += wlen;
                        ++count;
                        word &= (word - 1);
                    }
                }
            }
        } else {
            for (const auto& p_ptr : pages_) {
                const Page* p = p_ptr.get();
                if (!p || p->IsEmpty()) continue;
                const uint8_t* pdata = p->data.data();
                for (size_t wi = 0; wi < p->present_bits.size(); ++wi) {
                    uint64_t word = p->present_bits[wi];
                    while (word != 0) {
                        const unsigned b = static_cast<unsigned>(std::countr_zero(word));
                        layout.ReadPageToWbin(pdata + (wi * 64 + b) * stride, dst);
                        dst += wlen;
                        ++count;
                        word &= (word - 1);
                    }
                }
            }
        }
        out.resize(old_sz + static_cast<size_t>(count) * wlen);
        return count;
    }

    // Variable-length table hoisted scan
    for (const auto& p_ptr : pages_) {
        const Page* p = p_ptr.get();
        if (!p || p->IsEmpty()) continue;
        p->ForEachSlot([&](PageOffset off) {
            p->ReadRowWbinAppend(schema_, off, blobs, out);
            ++count;
        });
    }
    return count;
}

void Table::InstallRestoredPage(PageIndex page_idx, std::unique_ptr<Page> page) {
    if (page_idx >= pages_.size()) {
        pages_.resize(page_idx + 1);
    }
    if (pages_[page_idx]) {
        row_count_ -= pages_[page_idx]->RowCount();
        if (pool_) pool_->Release(std::move(pages_[page_idx]));
        else pages_[page_idx].reset();
    }
    if (page) {
        row_count_ += page->RowCount();
    }
    pages_[page_idx] = std::move(page);
    active_insert_page_ = std::numeric_limits<PageIndex>::max();
    replay_pk_synced_ = false;
}

} // namespace database
