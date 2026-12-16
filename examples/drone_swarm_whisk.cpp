#include "whisk_guest.hpp"

#pragma pack(push, 1)
struct Drone {
    uint64_t id;
    double x;
    double y;
    double vx;
    double vy;
    float battery;
};
#pragma pack(pop)

struct Alert {
    uint64_t id;
    uint64_t drone_id;
    whisk::Str kind;
    whisk::Str message;
    int64_t ts_ms;
};

WHISK_TABLE(g_drones, "drones", Drone,
            WHISK_PK(Drone, id),
            WHISK_COL(Drone, x),
            WHISK_COL(Drone, y),
            WHISK_COL(Drone, vx),
            WHISK_COL(Drone, vy),
            WHISK_COL(Drone, battery));

WHISK_TABLE(g_alerts, "alerts", Alert,
            WHISK_PK_AUTO(Alert, id),
            WHISK_COL(Alert, drone_id),
            WHISK_COL(Alert, kind),
            WHISK_COL(Alert, message),
            WHISK_COL(Alert, ts_ms));

WHISK_INIT() {
    if (g_drones.ensure_exists() < 0) {
        return whisk::err("failed to create drones table");
    }
    if (g_alerts.ensure_exists(
            WHISK_INDEX("idx_alerts_drone", "drone_id", whisk::IndexKind::BTree)) < 0) {
        return whisk::err("failed to create alerts table");
    }
    return whisk::ok();
}

WHISK_FUNC(update_telemetry) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t id = 0;
    double x = 0.0;
    double y = 0.0;
    double vx = 0.0;
    double vy = 0.0;
    float battery = 100.0f;
    if (!args.ReadAll(id, x, y, vx, vy, battery)) {
        return whisk::err("expected (u64 id, f64 x, f64 y, f64 vx, f64 vy, f32 battery)");
    }

    Drone d{id, x, y, vx, vy, battery};
    if (g_drones.find(id)) {
        if (g_drones.update(d) < 0) {
            return whisk::err("failed to update drone telemetry");
        }
    } else {
        if (g_drones.insert(d) < 0) {
            return whisk::err("failed to insert drone telemetry");
        }
    }
    return whisk::ok(id);
}

WHISK_FUNC(tick_swarm) {
    whisk::Reader args(_args_ptr, _args_len);
    double dt = 1.0;
    if (!args.Eof() && !args.Read(dt)) {
        return whisk::err("expected f64 'dt'");
    }
    if (dt <= 0.0) {
        return whisk::err("dt must be positive");
    }

    auto batch = g_drones.load_all<256>();
    if (!batch.ok()) {
        return whisk::err("failed to scan drones");
    }

    const int64_t now = whisk::NowMs();
    uint32_t alert_count = 0;

    for (size_t i = 0; i < batch.size(); ++i) {
        auto& d = batch[i];
        d.x += d.vx * dt;
        d.y += d.vy * dt;
        const float drain = static_cast<float>(0.25 * dt);
        d.battery = (d.battery > drain) ? (d.battery - drain) : 0.0f;

        if (d.x < -100.0 || d.x > 100.0 || d.y < -100.0 || d.y > 100.0) {
            Alert a{0, d.id, whisk::Str("geofence"), whisk::Str("drone outside [-100, 100] bounds"), now};
            if (g_alerts.insert(a) < 0) return whisk::err("failed to record geofence alert");
            ++alert_count;
        }
        if (d.battery < 20.0f) {
            Alert a{0, d.id, whisk::Str("low_battery"), whisk::Str("battery below 20%"), now};
            if (g_alerts.insert(a) < 0) return whisk::err("failed to record low_battery alert");
            ++alert_count;
        }
    }

    // Pairwise proximity collision check (distance < 2.0)
    for (size_t i = 0; i < batch.size(); ++i) {
        for (size_t j = i + 1; j < batch.size(); ++j) {
            const double dx = batch[i].x - batch[j].x;
            const double dy = batch[i].y - batch[j].y;
            if (dx * dx + dy * dy < 4.0) {
                Alert a{0, batch[i].id, whisk::Str("proximity"), whisk::Str("collision risk within 2m"), now};
                if (g_alerts.insert(a) < 0) return whisk::err("failed to record proximity alert");
                ++alert_count;
            }
        }
    }

    if (batch.commit() < 0) {
        return whisk::err("failed to commit drone swarm batch");
    }
    return whisk::ok(alert_count);
}

WHISK_FUNC(buggy_trap) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t id = 1;
    if (!args.Eof() && !args.Read(id)) {
        return whisk::err("expected u64 'id'");
    }

    if (auto found = g_drones.find(id)) {
        Drone d = *found;
        d.battery = 0.0f;
        (void)g_drones.update(d);
    }
    __builtin_trap();
}

WHISK_FUNC(infinite_loop) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t id = 1;
    if (!args.Eof() && !args.Read(id)) {
        return whisk::err("expected u64 'id'");
    }

    if (auto found = g_drones.find(id)) {
        Drone d = *found;
        d.battery = 0.0f;
        (void)g_drones.update(d);
    }

    volatile int x = 0;
    while (true) {
        x = x + 1;
    }
    return whisk::ok();
}

WHISK_EXPORT_META(
    whisk::fn_meta<uint64_t>("update_telemetry", whisk::args(
        whisk::arg<uint64_t>("id"),
        whisk::arg<double>("x"),
        whisk::arg<double>("y"),
        whisk::arg<double>("vx"),
        whisk::arg<double>("vy"),
        whisk::arg<float>("battery"))),
    whisk::fn_meta<uint32_t>("tick_swarm", whisk::args(
        whisk::arg<double>("dt"))),
    whisk::fn_meta<void>("buggy_trap", whisk::args(
        whisk::arg<uint64_t>("id"))),
    whisk::fn_meta<void>("infinite_loop", whisk::args(
        whisk::arg<uint64_t>("id")))
)

WHISK_TEST(swarm_tick_and_alerts) {
    Drone d1{1, 99.0, 0.0, 2.0, 0.0, 15.0f};
    Drone d2{2, 101.5, 0.0, 0.0, 0.0, 90.0f};
    WHISK_ASSERT_EQ(g_drones.insert(d1), 0);
    WHISK_ASSERT_EQ(g_drones.insert(d2), 0);

    auto batch = g_drones.load_all<16>();
    WHISK_ASSERT(batch.ok());
    WHISK_ASSERT_EQ(batch.size(), size_t{2});
    for (auto& d : batch) {
        d.x += d.vx;
        d.y += d.vy;
    }
    WHISK_ASSERT_EQ(batch.commit(), 2);

    auto after = g_drones.find(uint64_t{1});
    WHISK_ASSERT(after.has_value());
    WHISK_ASSERT(after->x > 100.9 && after->x < 101.1);

    Alert a{0, d1.id, whisk::Str("geofence"), whisk::Str("out of bounds"), 1234};
    WHISK_ASSERT_EQ(g_alerts.insert(a), 0);
    WHISK_ASSERT(a.id >= uint64_t{1});
    WHISK_ASSERT_EQ(g_alerts.count(), int64_t{1});
    return whisk::ok();
}
