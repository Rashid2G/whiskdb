#include "whisk_guest.hpp"

#pragma pack(push, 1)
struct AuctionItem {
    uint64_t id;
    uint64_t current_bid;
    uint64_t highest_bidder;
    uint64_t bid_count;
    uint64_t updated_at_us;
};
#pragma pack(pop)

static_assert(sizeof(AuctionItem) == 40, "AuctionItem must be 40 bytes packed");

#pragma pack(push, 1)
struct BidResult {
    uint64_t accepted;
    uint64_t current_bid;
};
#pragma pack(pop)

static_assert(sizeof(BidResult) == 16, "BidResult must be 16 bytes packed");

WHISK_TABLE(g_items, "auction_items", AuctionItem,
            WHISK_PK(AuctionItem, id),
            WHISK_COL(AuctionItem, current_bid),
            WHISK_COL(AuctionItem, highest_bidder),
            WHISK_COL(AuctionItem, bid_count),
            WHISK_COL(AuctionItem, updated_at_us));

WHISK_INIT() {
    if (g_items.ensure_exists() < 0) {
        return whisk::err("failed to create auction_items table");
    }
    return whisk::ok();
}

WHISK_FUNC(init_auction) {
    whisk::Reader args(_args_ptr, _args_len);
    uint32_t num_items = 0;
    uint64_t start_price = 0;
    if (!args.ReadAll(num_items, start_price)) {
        return whisk::err("expected (u32 num_items, u64 start_price)");
    }
    if (num_items < 1 || num_items > 10000) {
        return whisk::err("num_items must be between 1 and 10000");
    }

    if (g_items.clear() < 0) {
        return whisk::err("failed to clear auction_items");
    }

    constexpr uint32_t kBatchSize = 128;
    AuctionItem batch[kBatchSize]{};
    uint32_t i = 1;
    while (i <= num_items) {
        uint32_t n = 0;
        while (n < kBatchSize && i <= num_items) {
            batch[n++] = AuctionItem{
                static_cast<uint64_t>(i),
                start_price,
                0,
                0,
                0
            };
            ++i;
        }
        if (g_items.insert_batch(batch, n) < 0) {
            return whisk::err("failed to seed auction_items");
        }
    }

    return whisk::ok(num_items);
}

WHISK_FUNC(place_bid) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t item_id = 0;
    uint64_t bidder_id = 0;
    uint64_t amount = 0;
    uint64_t client_ts_us = 0;
    if (!args.ReadAll(item_id, bidder_id, amount, client_ts_us)) {
        return whisk::err("expected (u64 item_id, u64 bidder_id, u64 amount, u64 client_ts_us)");
    }

    auto found = g_items.find(item_id);
    if (!found.has_value()) {
        return whisk::err("item not found");
    }

    AuctionItem item = *found;
    if (amount > item.current_bid) {
        item.current_bid = amount;
        item.highest_bidder = bidder_id;
        item.bid_count += 1;
        item.updated_at_us = client_ts_us;
        if (g_items.update(item) < 0) {
            return whisk::err("failed to update auction item");
        }
        return whisk::ok(BidResult{1, item.current_bid});
    }

    return whisk::ok(BidResult{0, item.current_bid});
}

WHISK_FUNC(place_bid_auto) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t item_id = 0;
    uint64_t bidder_id = 0;
    uint64_t increment = 0;
    uint64_t client_ts_us = 0;
    if (!args.ReadAll(item_id, bidder_id, increment, client_ts_us)) {
        return whisk::err("expected (u64 item_id, u64 bidder_id, u64 increment, u64 client_ts_us)");
    }

    auto found = g_items.find(item_id);
    if (!found.has_value()) {
        return whisk::err("item not found");
    }

    AuctionItem item = *found;
    item.current_bid += increment;
    item.highest_bidder = bidder_id;
    item.bid_count += 1;
    item.updated_at_us = client_ts_us;
    if (g_items.update(item) < 0) {
        return whisk::err("failed to update auction item");
    }

    return whisk::ok(item.current_bid);
}

WHISK_EXPORT_META(
    whisk::fn_meta<uint32_t>("init_auction", whisk::args(
        whisk::arg<uint32_t>("num_items"),
        whisk::arg<uint64_t>("start_price"))),
    whisk::fn_meta("place_bid", whisk::args(
        whisk::arg<uint64_t>("item_id"),
        whisk::arg<uint64_t>("bidder_id"),
        whisk::arg<uint64_t>("amount"),
        whisk::arg<uint64_t>("client_ts_us"))),
    whisk::fn_meta<uint64_t>("place_bid_auto", whisk::args(
        whisk::arg<uint64_t>("item_id"),
        whisk::arg<uint64_t>("bidder_id"),
        whisk::arg<uint64_t>("increment"),
        whisk::arg<uint64_t>("client_ts_us")))
)

namespace {

template <typename Fn, typename... Args>
int32_t CallLocal(Fn fn, Args... args) noexcept {
    uint8_t buf[64];
    whisk::Writer w(buf, sizeof(buf));
    if (!(w.Write(args) && ...)) {
        return -1;
    }
    return fn(whisk::PtrToI32(w.Data()), static_cast<int32_t>(w.Size()));
}

template <typename T>
T ReadResult() noexcept {
    T out{};
    __builtin_memcpy(&out, g_whisk_result_buf, sizeof(T));
    return out;
}

} // namespace

WHISK_TEST(auction_bid_flow) {
    // 1. Initialize 5 items with start_price = 100
    WHISK_ASSERT_EQ(CallLocal(init_auction, uint32_t{5}, uint64_t{100}), 0);
    WHISK_ASSERT_EQ(g_whisk_result_len, uint32_t{4});
    WHISK_ASSERT_EQ(ReadResult<uint32_t>(), uint32_t{5});
    WHISK_ASSERT_EQ(g_items.count(), int64_t{5});

    // 2. Place an accepted bid on item 3 (150 > 100)
    WHISK_ASSERT_EQ(CallLocal(place_bid, uint64_t{3}, uint64_t{42}, uint64_t{150}, uint64_t{1000}), 0);
    WHISK_ASSERT_EQ(g_whisk_result_len, uint32_t{sizeof(BidResult)});
    BidResult r1 = ReadResult<BidResult>();
    WHISK_ASSERT_EQ(r1.accepted, uint64_t{1});
    WHISK_ASSERT_EQ(r1.current_bid, uint64_t{150});

    // 3. Place a rejected lower/equal bid on item 3 (120 <= 150)
    WHISK_ASSERT_EQ(CallLocal(place_bid, uint64_t{3}, uint64_t{99}, uint64_t{120}, uint64_t{2000}), 0);
    WHISK_ASSERT_EQ(g_whisk_result_len, uint32_t{sizeof(BidResult)});
    BidResult r2 = ReadResult<BidResult>();
    WHISK_ASSERT_EQ(r2.accepted, uint64_t{0});
    WHISK_ASSERT_EQ(r2.current_bid, uint64_t{150});

    // Verify item 3 state was not overwritten by rejected bid
    auto item3 = g_items.find(uint64_t{3});
    WHISK_ASSERT(item3.has_value());
    WHISK_ASSERT_EQ(item3->current_bid, uint64_t{150});
    WHISK_ASSERT_EQ(item3->highest_bidder, uint64_t{42});
    WHISK_ASSERT_EQ(item3->bid_count, uint64_t{1});
    WHISK_ASSERT_EQ(item3->updated_at_us, uint64_t{1000});

    // 4. Place an auto-incrementing bid on item 3 (+25 -> 175)
    WHISK_ASSERT_EQ(CallLocal(place_bid_auto, uint64_t{3}, uint64_t{77}, uint64_t{25}, uint64_t{3000}), 0);
    WHISK_ASSERT_EQ(g_whisk_result_len, uint32_t{sizeof(uint64_t)});
    WHISK_ASSERT_EQ(ReadResult<uint64_t>(), uint64_t{175});

    auto item3_after = g_items.find(uint64_t{3});
    WHISK_ASSERT(item3_after.has_value());
    WHISK_ASSERT_EQ(item3_after->current_bid, uint64_t{175});
    WHISK_ASSERT_EQ(item3_after->highest_bidder, uint64_t{77});
    WHISK_ASSERT_EQ(item3_after->bid_count, uint64_t{2});
    WHISK_ASSERT_EQ(item3_after->updated_at_us, uint64_t{3000});

    return whisk::ok();
}
