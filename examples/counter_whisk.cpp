#include "whisk_guest.hpp"

struct Counter {
    whisk::Str name;
    int64_t value;
};

WHISK_TABLE(g_counters, "counters", Counter,
            WHISK_PK(Counter, name),
            WHISK_COL(Counter, value));

WHISK_INIT() {
    if (g_counters.ensure_exists() < 0) {
        return whisk::err("failed to create counters table");
    }
    return whisk::ok();
}

WHISK_FUNC(increment) {
    whisk::Reader args(_args_ptr, _args_len);
    whisk::Str name("default");
    int64_t delta = 1;
    if (!args.Eof()) {
        if (!args.Read(name)) return whisk::err("expected string 'name'");
        if (!args.Eof() && !args.Read(delta)) return whisk::err("expected i64 'delta'");
    }
    if (name.empty()) {
        name = whisk::Str("default");
    }

    if (auto existing = g_counters.find(name)) {
        Counter row = *existing;
        row.value += delta;
        if (g_counters.update(row) < 0) {
            return whisk::err("failed to update counter");
        }
        return whisk::ok(row.value);
    }

    Counter row{name, delta};
    if (g_counters.insert(row) < 0) {
        return whisk::err("failed to insert counter");
    }
    return whisk::ok(row.value);
}

WHISK_FUNC(get) {
    whisk::Reader args(_args_ptr, _args_len);
    whisk::Str name("default");
    if (!args.Eof() && !args.Read(name)) {
        return whisk::err("expected string 'name'");
    }
    if (name.empty()) {
        name = whisk::Str("default");
    }

    auto row = g_counters.find(name);
    if (!row) {
        return whisk::err("counter not found");
    }
    return whisk::ok(row->value);
}

WHISK_EXPORT_META(
    whisk::fn_meta<int64_t>("increment", whisk::args(
        whisk::arg<whisk::Str>("name"),
        whisk::arg<int64_t>("delta"))),
    whisk::fn_meta<int64_t>("get", whisk::args(
        whisk::arg<whisk::Str>("name")))
)

WHISK_TEST(increment_and_get) {
    Counter row{whisk::Str("clicks"), 10};
    WHISK_ASSERT_EQ(g_counters.insert(row), 0);

    auto found = g_counters.find("clicks");
    WHISK_ASSERT(found.has_value());
    WHISK_ASSERT_EQ(found->value, int64_t{10});

    found->value += 5;
    WHISK_ASSERT_EQ(g_counters.update(*found), 1);

    auto after = g_counters.find("clicks");
    WHISK_ASSERT(after.has_value());
    WHISK_ASSERT_EQ(after->value, int64_t{15});
    WHISK_ASSERT_EQ(g_counters.count(), int64_t{1});
    return whisk::ok();
}
