#include "whisk_guest.hpp"

#pragma pack(push, 1)
struct Ball {
    uint64_t id;
    float x;
    float y;
    float vx;
    float vy;
    float r;
    uint32_t color;
};
#pragma pack(pop)

WHISK_TABLE(g_balls, "balls", Ball,
            WHISK_PK_AUTO(Ball, id),
            WHISK_COL(Ball, x),
            WHISK_COL(Ball, y),
            WHISK_COL(Ball, vx),
            WHISK_COL(Ball, vy),
            WHISK_COL(Ball, r),
            WHISK_COL(Ball, color));

WHISK_INIT() {
    if (g_balls.ensure_exists() < 0) {
        return whisk::err("failed to create balls table");
    }
    return whisk::ok();
}

WHISK_FUNC(spawn_balls) {
    whisk::Reader args(_args_ptr, _args_len);
    uint32_t count = 16;
    if (!args.Eof() && !args.Read(count)) {
        return whisk::err("expected u32 'count'");
    }
    if (count == 0 || count > 512) {
        return whisk::err("count must be between 1 and 512");
    }

    uint32_t state = 0x12345678U;
    auto next_rand = [&]() -> float {
        state = state * 1664525U + 1013904223U;
        return static_cast<float>((state >> 8) & 0xFFFFU) / 65535.0f;
    };

    for (uint32_t i = 0; i < count; ++i) {
        Ball b{
            0,
            50.0f + next_rand() * 700.0f,
            50.0f + next_rand() * 500.0f,
            (next_rand() - 0.5f) * 200.0f,
            (next_rand() - 0.5f) * 200.0f,
            8.0f + next_rand() * 8.0f,
            0xFF000000U | (state & 0x00FFFFFFU)
        };
        if (g_balls.insert(b) < 0) {
            return whisk::err("failed to insert ball");
        }
    }
    return whisk::ok(count);
}

WHISK_FUNC(tick_physics) {
    whisk::Reader args(_args_ptr, _args_len);
    float dt = 0.016f;
    float width = 800.0f;
    float height = 600.0f;
    if (!args.Eof()) {
        if (!args.Read(dt)) return whisk::err("expected f32 'dt'");
        if (!args.Eof() && !args.Read(width)) return whisk::err("expected f32 'width'");
        if (!args.Eof() && !args.Read(height)) return whisk::err("expected f32 'height'");
    }

    auto batch = g_balls.load_all<512>();
    if (!batch.ok()) {
        return whisk::err("failed to scan balls");
    }

    for (size_t i = 0; i < batch.size(); ++i) {
        auto& b = batch[i];
        b.x += b.vx * dt;
        b.y += b.vy * dt;

        if (b.x - b.r < 0.0f) {
            b.x = b.r;
            b.vx = -b.vx;
        } else if (b.x + b.r > width) {
            b.x = width - b.r;
            b.vx = -b.vx;
        }

        if (b.y - b.r < 0.0f) {
            b.y = b.r;
            b.vy = -b.vy;
        } else if (b.y + b.r > height) {
            b.y = height - b.r;
            b.vy = -b.vy;
        }
    }

    // Pairwise elastic collision
    for (size_t i = 0; i < batch.size(); ++i) {
        for (size_t j = i + 1; j < batch.size(); ++j) {
            const float dx = batch[i].x - batch[j].x;
            const float dy = batch[i].y - batch[j].y;
            const float rsum = batch[i].r + batch[j].r;
            if (dx * dx + dy * dy < rsum * rsum) {
                const float tvx = batch[i].vx;
                const float tvy = batch[i].vy;
                batch[i].vx = batch[j].vx;
                batch[i].vy = batch[j].vy;
                batch[j].vx = tvx;
                batch[j].vy = tvy;
            }
        }
    }

    if (batch.commit() < 0) {
        return whisk::err("failed to commit physics batch");
    }
    return whisk::ok(static_cast<uint32_t>(batch.size()));
}

WHISK_EXPORT_META(
    whisk::fn_meta<uint32_t>("spawn_balls", whisk::args(
        whisk::arg<uint32_t>("count"))),
    whisk::fn_meta<uint32_t>("tick_physics", whisk::args(
        whisk::arg<float>("dt"),
        whisk::arg<float>("width"),
        whisk::arg<float>("height")))
)

WHISK_TEST(wall_bounce_and_collision) {
    Ball b1{0, 10.0f, 50.0f, -100.0f, 0.0f, 10.0f, 0xFF112233U};
    Ball b2{0, 15.0f, 50.0f, 100.0f, 0.0f, 10.0f, 0xFF445566U};
    WHISK_ASSERT_EQ(g_balls.insert(b1), 0);
    WHISK_ASSERT_EQ(g_balls.insert(b2), 0);
    WHISK_ASSERT(b1.id >= uint64_t{1});
    WHISK_ASSERT(b2.id > b1.id);

    auto batch = g_balls.load_all<512>();
    WHISK_ASSERT(batch.ok());
    WHISK_ASSERT_EQ(batch.size(), size_t{2});
    batch[0].x += batch[0].vx * 0.05f;
    if (batch[0].x - batch[0].r < 0.0f) {
        batch[0].x = batch[0].r;
        batch[0].vx = -batch[0].vx;
    }
    WHISK_ASSERT_EQ(batch.commit(), 2);

    auto after = g_balls.find(b1.id);
    WHISK_ASSERT(after.has_value());
    WHISK_ASSERT(after->vx > 0.0f);
    return whisk::ok();
}
