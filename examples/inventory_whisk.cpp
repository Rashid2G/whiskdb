#include "whisk_guest.hpp"

struct Product {
    uint64_t id;
    whisk::Str name;
    int64_t stock;
    int64_t price_cents;
};

struct Order {
    uint64_t id;
    uint64_t user_id;
    uint64_t product_id;
    int64_t qty;
    int64_t total_cents;
};

WHISK_TABLE(g_products, "products", Product,
            WHISK_PK(Product, id),
            WHISK_COL(Product, name),
            WHISK_COL(Product, stock),
            WHISK_COL(Product, price_cents));

WHISK_TABLE(g_orders, "orders", Order,
            WHISK_PK_AUTO(Order, id),
            WHISK_COL(Order, user_id),
            WHISK_COL(Order, product_id),
            WHISK_COL(Order, qty),
            WHISK_COL(Order, total_cents));

WHISK_INIT() {
    if (g_products.ensure_exists() < 0) {
        return whisk::err("failed to create products table");
    }
    if (g_orders.ensure_exists(
            WHISK_INDEX("idx_orders_product", "product_id", whisk::IndexKind::BTree)) < 0) {
        return whisk::err("failed to create orders table");
    }
    return whisk::ok();
}

WHISK_FUNC(create_product) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t id = 0;
    whisk::Str name;
    int64_t stock = 0;
    int64_t price_cents = 0;
    if (!args.ReadAll(id, name, stock, price_cents)) {
        return whisk::err("expected (u64 id, string name, i64 stock, i64 price_cents)");
    }
    if (name.empty()) {
        return whisk::err("name must not be empty");
    }
    if (stock < 0 || price_cents < 0) {
        return whisk::err("stock and price_cents must be non-negative");
    }

    Product p{id, name, stock, price_cents};
    if (g_products.insert(p) < 0) {
        return whisk::err("failed to create product");
    }
    return whisk::ok(id);
}

WHISK_FUNC(place_order) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t user_id = 0;
    uint64_t product_id = 0;
    int64_t qty = 0;
    if (!args.ReadAll(user_id, product_id, qty)) {
        return whisk::err("expected (u64 user_id, u64 product_id, i64 qty)");
    }
    if (qty <= 0) {
        return whisk::err("qty must be positive");
    }

    auto prod = g_products.find(product_id);
    if (!prod) {
        return whisk::err("product not found");
    }
    if (prod->stock < qty) {
        return whisk::err("insufficient stock");
    }

    prod->stock -= qty;
    if (g_products.update(*prod) < 0) {
        return whisk::err("failed to decrement stock");
    }

    const int64_t total_cents = qty * prod->price_cents;
    Order ord{0, user_id, product_id, qty, total_cents};
    if (g_orders.insert(ord) < 0) {
        return whisk::err("failed to insert order");
    }

    whisk::LogInfo("order placed");
    return whisk::ok(ord.id);
}

WHISK_FUNC(get_product) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t id = 0;
    if (!args.Read(id)) {
        return whisk::err("expected u64 'id'");
    }

    auto prod = g_products.find(id);
    if (!prod) {
        return whisk::err("product not found");
    }
    return whisk::ok(prod->stock);
}

WHISK_EXPORT_META(
    whisk::fn_meta<uint64_t>("create_product", whisk::args(
        whisk::arg<uint64_t>("id"),
        whisk::arg<whisk::Str>("name"),
        whisk::arg<int64_t>("stock"),
        whisk::arg<int64_t>("price_cents"))),
    whisk::fn_meta<uint64_t>("place_order", whisk::args(
        whisk::arg<uint64_t>("user_id"),
        whisk::arg<uint64_t>("product_id"),
        whisk::arg<int64_t>("qty"))),
    whisk::fn_meta<int64_t>("get_product", whisk::args(
        whisk::arg<uint64_t>("id")))
)

WHISK_TEST(create_and_order) {
    Product p{101, whisk::Str("Mechanical Keyboard"), 20, 12900};
    WHISK_ASSERT_EQ(g_products.insert(p), 0);

    p.stock -= 3;
    WHISK_ASSERT_EQ(g_products.update(p), 1);

    Order o{0, 7, 101, 3, 3 * 12900};
    WHISK_ASSERT_EQ(g_orders.insert(o), 0);
    WHISK_ASSERT(o.id >= uint64_t{1});

    auto after = g_products.find(uint64_t{101});
    WHISK_ASSERT(after.has_value());
    WHISK_ASSERT_EQ(after->name, "Mechanical Keyboard");
    WHISK_ASSERT_EQ(after->stock, int64_t{17});
    return whisk::ok();
}
