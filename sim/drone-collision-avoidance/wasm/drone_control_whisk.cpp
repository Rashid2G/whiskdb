#include "whisk_guest.hpp"

// =============================================================================
// WhiskDB 3D Drone Swarm Flight Controller & Collision-Avoidance WASM Module
//
// Strict Client/Server Split:
//   - Each drone client ONLY sends its live 3D pose (x, y, z, qw, qx, qy, qz)
//     and simulation clock `sim_t` — zero flight math on the drone.
//   - WhiskDB performs ALL calculations co-located in memory:
//       1. Linear & angular velocity estimation (filtered finite differences)
//       2. Multi-scenario mission & choreography engine:
//            - Scenario 0 (`falling_plane`): tight formation plane evading
//              falling / failing top drone(s) with ballistic trajectory prediction
//            - Scenario 1 (`sky_crossings`): high-density mega-swarm 3D
//              multi-wave crossings (Antipodal Vortex Swap -> 4-Squadron Highway
//              Crossfire -> 3D Double-Helix Altitude Inversion -> Return Swap)
//       3. 3D Predictive Closest-Point-of-Approach (CPA / Velocity-Obstacle)
//          collision avoidance + Right-Hand-Rule vortex swirl + short-range
//          hard safety barrier + ballistic falling-threat evasion
//       4. SE(3) geometric attitude controller + priority airmode X-quadrotor
//          4-motor mixing with exact per-vehicle yaw torque chirality
//   - Returns exact 4-rotor thrust commands (m0, m1, m2, m3 in Newtons) to
//     drive both MuJoCo (Skydio X2) and Gazebo Harmonic (X3 UAV) identically.
// =============================================================================

namespace {

inline constexpr uint32_t kMaxDrones = 2048;

inline constexpr uint32_t kScenarioFallingPlane = 0;
inline constexpr uint32_t kScenarioSkyCrossings = 1;

inline constexpr uint32_t kRoleActive = 0;
inline constexpr uint32_t kRoleFailing = 1;

inline constexpr uint32_t kStatusHovering = 0;
inline constexpr uint32_t kStatusEvading = 1;
inline constexpr uint32_t kStatusReforming = 2;
inline constexpr uint32_t kStatusFailing = 3;
inline constexpr uint32_t kStatusCrashed = 4;

// Shared physical constants & vehicle profiles:
//   Profile 0: Google DeepMind MuJoCo Menagerie Skydio X2 (1.325 kg, lx=0.14, ly=0.18)
//   Profile 1: Open Robotics Gazebo Fuel X3 UAV (1.520 kg, lx=0.13, ly=0.21)
inline constexpr uint32_t kProfileSkydioX2 = 0;
inline constexpr uint32_t kProfileGazeboX3 = 1;

inline constexpr float kGravity = 9.81f;
inline constexpr float kCollisionSep = 0.52f; // center-to-center physical collision threshold (m)
inline constexpr float kPi = 3.14159265358979323846f;
inline constexpr float kTwoPi = 6.28318530717958647692f;

struct VehicleParams {
    float mass;
    float arm_x;
    float arm_y;
    float yaw_coeff;
    float yaw_sign; // +1 for MuJoCo Skydio X2 gear signs, -1 for Gazebo X3 MulticopterMotorModel drag signs
    float max_motor_n;
    float max_horiz_accel;
    float kr_x;
    float kr_y;
    float kr_z;
    float kw_x;
    float kw_y;
    float kw_z;
    float max_tx;
    float max_ty;
    float max_tz;
};

inline VehicleParams GetVehicleParams(uint32_t profile) noexcept {
    if (profile == kProfileGazeboX3) {
        // Open Robotics X3 UAV: mass=1.52 kg, I=(0.0348, 0.070, 0.0977), lx=0.13, ly=0.21
        // In Gazebo MulticopterMotorModel:
        //   rotor_0 (FR, m1) & rotor_1 (RL, m3) spin CCW (+1) -> apply -Z drag reaction torque on body
        //   rotor_2 (FL, m0) & rotor_3 (RR, m2) spin CW  (-1) -> apply +Z drag reaction torque on body
        // Therefore yaw_sign = -1.0f gives true negative-feedback yaw stabilization!
        // Gains tuned for high phase margin with Gazebo motor lag (timeConstantUp=12.5ms, Down=25ms).
        return VehicleParams{1.52f, 0.13f, 0.21f, 0.016f, -1.0f, 15.0f, 8.8f,  1.85f,
                             3.10f, 0.45f, 0.40f, 0.70f,  0.20f, 1.35f, 1.85f, 0.12f};
    }
    // Default Profile 0: DeepMind Skydio X2: mass=1.325 kg, lx=0.14, ly=0.18, gear=±0.0201, max=13 N
    return VehicleParams{1.325f, 0.14f, 0.18f, 0.0201f, 1.0f,  13.0f, 10.5f, 2.60f,
                         2.40f,  0.60f, 0.38f, 0.35f,   0.18f, 1.90f, 1.90f, 0.24f};
}

inline float SqrtF(float x) noexcept {
    return x > 0.0f ? __builtin_sqrtf(x) : 0.0f;
}

inline float AbsF(float x) noexcept {
    return x < 0.0f ? -x : x;
}

inline float ClampF(float v, float lo, float hi) noexcept {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

inline float MaxF(float a, float b) noexcept {
    return a > b ? a : b;
}

inline float MinF(float a, float b) noexcept {
    return a < b ? a : b;
}

// Standalone -nostdlib trig approximations (accurate to < 2e-6 across all angles)
inline float WrapPi(float x) noexcept {
    while (x > kPi)
        x -= kTwoPi;
    while (x < -kPi)
        x += kTwoPi;
    return x;
}

inline float SinF(float x) noexcept {
    x = WrapPi(x);
    if (x > 0.5f * kPi)
        x = kPi - x;
    else if (x < -0.5f * kPi)
        x = -kPi - x;
    const float x2 = x * x;
    return x * (1.0f + x2 * (-0.16666667f + x2 * (0.0083333310f + x2 * (-0.0001984090f + x2 * 2.7526e-6f))));
}

inline float CosF(float x) noexcept {
    return SinF(x + 0.5f * kPi);
}

struct Vec3 {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};
};

inline Vec3 operator+(Vec3 a, Vec3 b) noexcept {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
}
inline Vec3 operator-(Vec3 a, Vec3 b) noexcept {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}
inline Vec3 operator*(Vec3 a, float s) noexcept {
    return {a.x * s, a.y * s, a.z * s};
}

inline float Dot(Vec3 a, Vec3 b) noexcept {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

inline Vec3 Cross(Vec3 a, Vec3 b) noexcept {
    return {
        a.y * b.z - a.z * b.y,
        a.z * b.x - a.x * b.z,
        a.x * b.y - a.y * b.x,
    };
}

inline float Norm(Vec3 a) noexcept {
    return SqrtF(Dot(a, a));
}

inline Vec3 Normalize(Vec3 a, Vec3 fallback) noexcept {
    const float n = Norm(a);
    if (n < 1e-6f) return fallback;
    const float inv = 1.0f / n;
    return {a.x * inv, a.y * inv, a.z * inv};
}

// Deterministic unit direction in XY for symmetry breaking
inline Vec3 EscapeDirectionForId(uint64_t id) noexcept {
    static constexpr float kDirX[8] = {1.0f, 0.70710678f, 0.0f, -0.70710678f, -1.0f, -0.70710678f, 0.0f, 0.70710678f};
    static constexpr float kDirY[8] = {0.0f, 0.70710678f, 1.0f, 0.70710678f, 0.0f, -0.70710678f, -1.0f, -0.70710678f};
    const uint32_t idx = static_cast<uint32_t>(id % 8ULL);
    return {kDirX[idx], kDirY[idx], 0.0f};
}

} // namespace

// =============================================================================
// WhiskDB Tables (Identity-Packed Fixed Structs -> Zero-Copy Host ABI!)
// =============================================================================

#pragma pack(push, 1)
struct SimConfig {
    uint64_t id;
    uint32_t scenario_mode; // 0 = falling_plane, 1 = sky_crossings
    uint32_t plane_rows;
    uint32_t plane_cols;
    uint32_t failing_count;
    uint32_t swarm_count;  // active drones in sky_crossings
    uint32_t swarm_layers; // altitude layers in sky_crossings
    uint32_t wave_index;   // current choreography wave in sky_crossings
    uint32_t auto_cycle;   // auto-advance waves in sky_crossings
    float plane_spacing;
    float plane_altitude;
    float failing_altitude;
    float arena_radius;
    float cruise_speed;
    float wave_start_t;
    uint32_t reform_enabled;
    uint32_t failure_triggered;
    uint32_t avoidance_enabled;
    uint32_t vehicle_profile;
    float failure_trigger_t;
    float avoidance_radius;
    float threat_radius;
    uint64_t total_steps;
    uint64_t collision_count;
    uint64_t evasion_events;
    float min_separation;
};

struct Drone {
    uint64_t id;
    uint32_t role;     // 0 = active swarm/plane, 1 = failing top drone
    uint32_t group_id; // 0..3 squadron color tag
    uint32_t status;
    float home_x;
    float home_y;
    float home_z;
    float x;
    float y;
    float z;
    float qw;
    float qx;
    float qy;
    float qz;
    float vx;
    float vy;
    float vz;
    float wx;
    float wy;
    float wz;
    float cmd_x;
    float cmd_y;
    float cmd_z;
    float m0;
    float m1;
    float m2;
    float m3;
    float last_sim_t;
    float nearest_dist;
    uint64_t update_count;
};

struct MotorCommand {
    float m0;
    float m1;
    float m2;
    float m3;
    uint32_t status;
    float nearest_dist;
    float cmd_x;
    float cmd_y;
};

struct SimMetrics {
    uint32_t total_drones;
    uint32_t plane_count;
    uint32_t failing_count;
    uint32_t evading_count;
    uint32_t reforming_count;
    uint32_t crashed_count;
    uint32_t reform_enabled;
    uint32_t failure_triggered;
    uint32_t scenario_mode;
    uint32_t wave_index;
    uint64_t total_steps;
    uint64_t collision_count;
    uint64_t evasion_events;
    float min_separation;
};
#pragma pack(pop)

static_assert(sizeof(SimConfig) == 120, "SimConfig must be 120 bytes");
static_assert(sizeof(Drone) == 128, "Drone row must be 128 bytes");
static_assert(sizeof(MotorCommand) == 32, "MotorCommand must be 32 bytes");
static_assert(sizeof(SimMetrics) == 68, "SimMetrics must be 68 bytes");

WHISK_TABLE(g_config, "sim_config", SimConfig, WHISK_PK(SimConfig, id), WHISK_COL(SimConfig, scenario_mode),
            WHISK_COL(SimConfig, plane_rows), WHISK_COL(SimConfig, plane_cols), WHISK_COL(SimConfig, failing_count),
            WHISK_COL(SimConfig, swarm_count), WHISK_COL(SimConfig, swarm_layers), WHISK_COL(SimConfig, wave_index),
            WHISK_COL(SimConfig, auto_cycle), WHISK_COL(SimConfig, plane_spacing), WHISK_COL(SimConfig, plane_altitude),
            WHISK_COL(SimConfig, failing_altitude), WHISK_COL(SimConfig, arena_radius),
            WHISK_COL(SimConfig, cruise_speed), WHISK_COL(SimConfig, wave_start_t),
            WHISK_COL(SimConfig, reform_enabled), WHISK_COL(SimConfig, failure_triggered),
            WHISK_COL(SimConfig, avoidance_enabled), WHISK_COL(SimConfig, vehicle_profile),
            WHISK_COL(SimConfig, failure_trigger_t), WHISK_COL(SimConfig, avoidance_radius),
            WHISK_COL(SimConfig, threat_radius), WHISK_COL(SimConfig, total_steps),
            WHISK_COL(SimConfig, collision_count), WHISK_COL(SimConfig, evasion_events),
            WHISK_COL(SimConfig, min_separation));

WHISK_TABLE(g_drones, "drones", Drone, WHISK_PK(Drone, id), WHISK_COL(Drone, role), WHISK_COL(Drone, group_id),
            WHISK_COL(Drone, status), WHISK_COL(Drone, home_x), WHISK_COL(Drone, home_y), WHISK_COL(Drone, home_z),
            WHISK_COL(Drone, x), WHISK_COL(Drone, y), WHISK_COL(Drone, z), WHISK_COL(Drone, qw), WHISK_COL(Drone, qx),
            WHISK_COL(Drone, qy), WHISK_COL(Drone, qz), WHISK_COL(Drone, vx), WHISK_COL(Drone, vy),
            WHISK_COL(Drone, vz), WHISK_COL(Drone, wx), WHISK_COL(Drone, wy), WHISK_COL(Drone, wz),
            WHISK_COL(Drone, cmd_x), WHISK_COL(Drone, cmd_y), WHISK_COL(Drone, cmd_z), WHISK_COL(Drone, m0),
            WHISK_COL(Drone, m1), WHISK_COL(Drone, m2), WHISK_COL(Drone, m3), WHISK_COL(Drone, last_sim_t),
            WHISK_COL(Drone, nearest_dist), WHISK_COL(Drone, update_count));

// Static BSS scan buffer (262 KiB in WASM linear memory) so we NEVER blow the 64 KiB WASM stack!
static Drone g_scan_drones[kMaxDrones];

namespace {

inline size_t ScanAllDronesIntoStatic() noexcept {
    const int32_t tid = g_drones.id();
    if (tid < 0) return 0;
    const int32_t nbytes =
        whisk_table_scan_into(tid, whisk::PtrToI32(g_scan_drones), static_cast<int32_t>(sizeof(g_scan_drones)));
    if (nbytes >= 0) {
        return static_cast<size_t>(nbytes) / sizeof(Drone);
    }
    size_t count = 0;
    g_drones.for_each([&](const Drone& d) -> bool {
        if (count >= kMaxDrones) return false;
        g_scan_drones[count++] = d;
        return true;
    });
    return count;
}

inline SimConfig DefaultConfig() noexcept {
    SimConfig c{};
    c.id = 1;
    c.scenario_mode = kScenarioFallingPlane;
    c.plane_rows = 3;
    c.plane_cols = 3;
    c.failing_count = 1;
    c.swarm_count = 64;
    c.swarm_layers = 2;
    c.wave_index = 0;
    c.auto_cycle = 1;
    c.plane_spacing = 1.45f;
    c.plane_altitude = 4.0f;
    c.failing_altitude = 10.0f;
    c.arena_radius = 10.0f;
    c.cruise_speed = 3.4f;
    c.wave_start_t = 0.0f;
    c.reform_enabled = 1;
    c.failure_triggered = 0;
    c.avoidance_enabled = 1;
    c.vehicle_profile = kProfileSkydioX2;
    c.failure_trigger_t = -1.0f;
    c.avoidance_radius = 1.33f;
    c.threat_radius = 2.85f;
    c.total_steps = 0;
    c.collision_count = 0;
    c.evasion_events = 0;
    c.min_separation = 999.0f;
    return c;
}

// Compute goal coordinates for every active drone in `sky_crossings` for `wave_index`:
//   Wave % 4 == 0: Antipodal Vortex Swap — every drone crosses dead-center to (-hx, -hy, hz)
//   Wave % 4 == 1: 4-Squadron Highway Crossfire — 4 phalanxes charge head-on & perpendicular through (0,0)
//   Wave % 4 == 2: 3D Double-Helix Altitude Inversion — upper & lower layers invert vertically + 135° twist
//   Wave % 4 == 3: Return Vortex Implosion — every drone returns through center to exact (hx, hy, hz)
inline void AssignCrossingWaveTargets(const SimConfig& cfg, size_t n) noexcept {
    const uint32_t wave = cfg.wave_index % 4U;
    const uint32_t layers = cfg.swarm_layers > 0 ? cfg.swarm_layers : 1U;
    const float base_z = ClampF(cfg.plane_altitude, 2.5f, 12.0f);
    const float layer_dz = 2.6f;
    const float R = MaxF(cfg.arena_radius, 5.5f);

    // Count drones per squadron for Wave 1 clean phalanx slots
    uint32_t grp_counts[4] = {0, 0, 0, 0};
    for (size_t i = 0; i < n; ++i) {
        if (g_scan_drones[i].role == kRoleActive) {
            grp_counts[g_scan_drones[i].group_id & 3U] += 1;
        }
    }
    uint32_t grp_cursor[4] = {0, 0, 0, 0};

    // Precomputed 135 deg rotation (cos = -0.7071, sin = +0.7071)
    constexpr float kCos135 = -0.70710678f;
    constexpr float kSin135 = 0.70710678f;

    uint32_t active_idx = 0;
    for (size_t i = 0; i < n; ++i) {
        Drone& d = g_scan_drones[i];
        if (d.role != kRoleActive) continue;

        const uint32_t layer_id = active_idx % layers;
        const uint32_t inv_layer = (layers - 1U) - layer_id;
        const float z_inv = base_z + static_cast<float>(inv_layer) * layer_dz;
        const uint32_t g = d.group_id & 3U;

        if (wave == 0) {
            // Antipodal Ring Implosion: straight through (0, 0) to exact opposite side!
            d.cmd_x = -d.home_x;
            d.cmd_y = -d.home_y;
            d.cmd_z = d.home_z;
        } else if (wave == 1) {
            // 4-Squadron Aerial Highway Intersection:
            //   Group 0 (East  -> West), Group 2 (West  -> East)
            //   Group 1 (North -> South), Group 3 (South -> North)
            // Placed in compact phalanx columns so all 4 squadrons intersect simultaneously at (0,0)!
            const uint32_t idx_in_grp = grp_cursor[g]++;
            const uint32_t total_g = grp_counts[g] > 0 ? grp_counts[g] : 1U;
            const uint32_t per_layer_g = (total_g + layers - 1U) / layers;
            const uint32_t glayer = idx_in_grp % layers;
            const uint32_t pos_in_layer = idx_in_grp / layers;

            uint32_t cols = 1;
            while (cols * cols < per_layer_g)
                ++cols;
            const uint32_t rows = (per_layer_g + cols - 1U) / cols;
            const uint32_t r = pos_in_layer / cols;
            const uint32_t c = pos_in_layer % cols;

            const float lane_sp = 1.65f;
            const float lat = (static_cast<float>(c) - 0.5f * static_cast<float>(cols - 1U)) * lane_sp;
            const float depth = R * 0.85f + (static_cast<float>(r) - 0.5f * static_cast<float>(rows - 1U)) * lane_sp;
            const float gz = base_z + static_cast<float>(glayer) * layer_dz;

            if (g == 0) { // Fly to +X East staging (coming from -X after Wave 0!)
                d.cmd_x = depth;
                d.cmd_y = lat;
            } else if (g == 2) { // Fly to -X West staging (coming from +X!)
                d.cmd_x = -depth;
                d.cmd_y = lat;
            } else if (g == 1) { // Fly to +Y North staging (coming from -Y!)
                d.cmd_x = lat;
                d.cmd_y = depth;
            } else { // Fly to -Y South staging (coming from +Y!)
                d.cmd_x = lat;
                d.cmd_y = -depth;
            }
            d.cmd_z = gz;
        } else if (wave == 2) {
            // 3D Double-Helix Vertical Altitude Inversion:
            //   Upper layers dive through lower layers climbing up + 135° cross-arena rotation!
            d.cmd_x = d.home_x * kCos135 - d.home_y * kSin135;
            d.cmd_y = d.home_x * kSin135 + d.home_y * kCos135;
            d.cmd_z = (layers > 1U) ? z_inv : (base_z + ((active_idx & 1U) ? 2.2f : -0.6f));
        } else {
            // Wave 3: Return through center back to exact concentric rings
            d.cmd_x = d.home_x;
            d.cmd_y = d.home_y;
            d.cmd_z = d.home_z;
        }
        ++active_idx;
    }
}

inline int32_t PopulateFormation(const SimConfig& cfg) noexcept {
    if (g_drones.clear() < 0) {
        return whisk::err("failed to clear drones table");
    }

    const VehicleParams vp = GetVehicleParams(cfg.vehicle_profile);
    const float hover_m = (vp.mass * kGravity) * 0.25f;

    if (cfg.scenario_mode == kScenarioSkyCrossings) {
        const uint32_t active_n = cfg.swarm_count;
        const uint32_t total = active_n + cfg.failing_count;
        if (active_n < 4 || total > kMaxDrones) {
            return whisk::err("sky_crossings requires swarm_count >= 4 and total <= 2048");
        }

        const uint32_t layers = cfg.swarm_layers > 0 ? cfg.swarm_layers : 1U;
        const float base_z = ClampF(cfg.plane_altitude, 2.5f, 12.0f);
        const float layer_dz = 2.6f;
        const float R = MaxF(cfg.arena_radius, 5.5f);

        // Compute per-layer ring distribution so drones always spawn with >= 1.55m clearance
        size_t idx = 0;
        for (uint32_t i = 0; i < active_n; ++i) {
            const uint32_t layer_id = i % layers;
            const uint32_t idx_in_layer = i / layers;
            const uint32_t count_in_layer = (active_n - 1U - layer_id) / layers + 1U;

            // Split large layers (> 28 drones) into 2 or 3 concentric rings
            uint32_t num_rings = 1;
            if (count_in_layer > 56)
                num_rings = 3;
            else if (count_in_layer > 26)
                num_rings = 2;

            // Distribute proportionally to ring radius (outer ring holds more drones)
            uint32_t ring_id = 0;
            uint32_t ring_slot = idx_in_layer;
            uint32_t ring_count = count_in_layer;
            float ring_r = R;

            if (num_rings == 2) {
                const uint32_t outer_n = (count_in_layer * 62U + 50U) / 100U;
                const uint32_t inner_n = count_in_layer - outer_n;
                if (idx_in_layer < outer_n) {
                    ring_id = 0;
                    ring_slot = idx_in_layer;
                    ring_count = outer_n;
                    ring_r = R;
                } else {
                    ring_id = 1;
                    ring_slot = idx_in_layer - outer_n;
                    ring_count = inner_n > 0 ? inner_n : 1U;
                    ring_r = R * 0.64f;
                }
            } else if (num_rings == 3) {
                const uint32_t r0_n = (count_in_layer * 46U + 50U) / 100U;
                const uint32_t r1_n = (count_in_layer * 32U + 50U) / 100U;
                const uint32_t r2_n = count_in_layer - r0_n - r1_n;
                if (idx_in_layer < r0_n) {
                    ring_id = 0;
                    ring_slot = idx_in_layer;
                    ring_count = r0_n;
                    ring_r = R;
                } else if (idx_in_layer < r0_n + r1_n) {
                    ring_id = 1;
                    ring_slot = idx_in_layer - r0_n;
                    ring_count = r1_n;
                    ring_r = R * 0.72f;
                } else {
                    ring_id = 2;
                    ring_slot = idx_in_layer - r0_n - r1_n;
                    ring_count = r2_n > 0 ? r2_n : 1U;
                    ring_r = R * 0.44f;
                }
            }

            // Slight angular offset per layer/ring for aesthetic 3D lattice staggering
            const float phase_off = (static_cast<float>(layer_id) * 0.5f + static_cast<float>(ring_id) * 0.5f) *
                                    (kTwoPi / static_cast<float>(ring_count));
            const float theta = kTwoPi * (static_cast<float>(ring_slot) / static_cast<float>(ring_count)) + phase_off;
            const float hx = ring_r * CosF(theta);
            const float hy = ring_r * SinF(theta);
            const float hz = base_z + static_cast<float>(layer_id) * layer_dz;

            // Assign 4 vivid visual squadrons by compass quadrant
            float norm_ang = theta;
            while (norm_ang < 0.0f)
                norm_ang += kTwoPi;
            while (norm_ang >= kTwoPi)
                norm_ang -= kTwoPi;
            uint32_t grp = 0;
            if (norm_ang >= 0.25f * kPi && norm_ang < 0.75f * kPi)
                grp = 1;
            else if (norm_ang >= 0.75f * kPi && norm_ang < 1.25f * kPi)
                grp = 2;
            else if (norm_ang >= 1.25f * kPi && norm_ang < 1.75f * kPi)
                grp = 3;

            Drone d{};
            d.id = static_cast<uint64_t>(idx + 1);
            d.role = kRoleActive;
            d.group_id = grp;
            d.status = kStatusHovering;
            d.home_x = hx;
            d.home_y = hy;
            d.home_z = hz;
            d.x = hx;
            d.y = hy;
            d.z = hz;
            d.qw = 1.0f;
            d.cmd_x = -hx;
            d.cmd_y = -hy;
            d.cmd_z = hz;
            d.m0 = hover_m;
            d.m1 = hover_m;
            d.m2 = hover_m;
            d.m3 = hover_m;
            d.last_sim_t = 0.0f;
            d.nearest_dist = 99.0f;
            d.update_count = 0;
            g_scan_drones[idx++] = d;
        }

        // Optional rogue failing drones hovering above the central crossing hub
        const float top_z = MaxF(cfg.failing_altitude, base_z + static_cast<float>(layers) * layer_dz + 3.5f);
        for (uint32_t f = 0; f < cfg.failing_count; ++f) {
            float fx = 0.0f;
            float fy = 0.0f;
            if (cfg.failing_count > 1) {
                const float ang = kTwoPi * (static_cast<float>(f) / static_cast<float>(cfg.failing_count));
                const float fr = MinF(2.2f, R * 0.25f);
                fx = fr * CosF(ang);
                fy = fr * SinF(ang);
            }
            const float fz = top_z + 0.7f * static_cast<float>(f % 3U);

            Drone d{};
            d.id = static_cast<uint64_t>(idx + 1);
            d.role = kRoleFailing;
            d.group_id = 0;
            d.status = kStatusHovering;
            d.home_x = fx;
            d.home_y = fy;
            d.home_z = fz;
            d.x = fx;
            d.y = fy;
            d.z = fz;
            d.qw = 1.0f;
            d.cmd_x = fx;
            d.cmd_y = fy;
            d.cmd_z = fz;
            d.m0 = hover_m;
            d.m1 = hover_m;
            d.m2 = hover_m;
            d.m3 = hover_m;
            d.last_sim_t = 0.0f;
            d.nearest_dist = 99.0f;
            d.update_count = 0;
            g_scan_drones[idx++] = d;
        }

        AssignCrossingWaveTargets(cfg, idx);

        if (g_drones.insert_batch(g_scan_drones, idx) < 0) {
            return whisk::err("failed to batch-insert sky_crossings swarm");
        }
        return static_cast<int32_t>(idx);
    }

    // Scenario 0: Classic `falling_plane` (tight rows x cols plane + failing top drones)
    const uint32_t plane_total = cfg.plane_rows * cfg.plane_cols;
    const uint32_t total = plane_total + cfg.failing_count;
    if (total == 0 || total > kMaxDrones) {
        return whisk::err("total drone count must be in [1, 2048]");
    }

    size_t idx = 0;
    const float half_r = 0.5f * static_cast<float>(cfg.plane_rows - 1);
    const float half_c = 0.5f * static_cast<float>(cfg.plane_cols - 1);

    for (uint32_t r = 0; r < cfg.plane_rows; ++r) {
        for (uint32_t c = 0; c < cfg.plane_cols; ++c) {
            const float hx = (static_cast<float>(c) - half_c) * cfg.plane_spacing;
            const float hy = (static_cast<float>(r) - half_r) * cfg.plane_spacing;
            const float hz = cfg.plane_altitude;

            Drone d{};
            d.id = static_cast<uint64_t>(idx + 1);
            d.role = kRoleActive;
            d.group_id = 0;
            d.status = kStatusHovering;
            d.home_x = hx;
            d.home_y = hy;
            d.home_z = hz;
            d.x = hx;
            d.y = hy;
            d.z = hz;
            d.qw = 1.0f;
            d.cmd_x = hx;
            d.cmd_y = hy;
            d.cmd_z = hz;
            d.m0 = hover_m;
            d.m1 = hover_m;
            d.m2 = hover_m;
            d.m3 = hover_m;
            d.last_sim_t = 0.0f;
            d.nearest_dist = cfg.plane_spacing;
            d.update_count = 0;
            g_scan_drones[idx++] = d;
        }
    }

    const float span_x = MaxF(0.6f * static_cast<float>(cfg.plane_cols - 1) * cfg.plane_spacing, 0.0f);
    const float span_y = MaxF(0.6f * static_cast<float>(cfg.plane_rows - 1) * cfg.plane_spacing, 0.0f);

    uint32_t fcols = 1;
    while (fcols * fcols < cfg.failing_count)
        ++fcols;
    const uint32_t frows = (cfg.failing_count + fcols - 1) / fcols;

    for (uint32_t f = 0; f < cfg.failing_count; ++f) {
        float fx = 0.0f;
        float fy = 0.0f;
        if (cfg.failing_count > 1) {
            const uint32_t fr = f / fcols;
            const uint32_t fc = f % fcols;
            const float u = (fcols > 1) ? (static_cast<float>(fc) / static_cast<float>(fcols - 1) - 0.5f) : 0.0f;
            const float v = (frows > 1) ? (static_cast<float>(fr) / static_cast<float>(frows - 1) - 0.5f) : 0.0f;
            fx = u * span_x;
            fy = v * span_y;
        }
        const float fz = cfg.failing_altitude + 0.6f * static_cast<float>(f % 3);

        Drone d{};
        d.id = static_cast<uint64_t>(idx + 1);
        d.role = kRoleFailing;
        d.group_id = 0;
        d.status = kStatusHovering;
        d.home_x = fx;
        d.home_y = fy;
        d.home_z = fz;
        d.x = fx;
        d.y = fy;
        d.z = fz;
        d.qw = 1.0f;
        d.cmd_x = fx;
        d.cmd_y = fy;
        d.cmd_z = fz;
        d.m0 = hover_m;
        d.m1 = hover_m;
        d.m2 = hover_m;
        d.m3 = hover_m;
        d.last_sim_t = 0.0f;
        d.nearest_dist = 99.0f;
        d.update_count = 0;
        g_scan_drones[idx++] = d;
    }

    if (g_drones.insert_batch(g_scan_drones, idx) < 0) {
        return whisk::err("failed to batch-insert drone formation");
    }
    return static_cast<int32_t>(idx);
}

// SE(3) Geometric Attitude + Position Controller -> 4 X-Quadrotor Motor Thrusts [N]
// Includes:
//   - Per-vehicle yaw torque chirality (`vp.yaw_sign`) so Gazebo X3 & MuJoCo X2 both have true negative feedback!
//   - Priority airmode mixing: roll/pitch authority is preserved over yaw and collective saturation.
inline void ComputeSe3Motors(const VehicleParams& vp, Vec3 a_des, float qw, float qx, float qy, float qz, Vec3 omega,
                             float& m0, float& m1, float& m2, float& m3) noexcept {

    // Clamp desired horizontal acceleration so tilt stays within safe controllable cone
    const float axy = SqrtF(a_des.x * a_des.x + a_des.y * a_des.y);
    if (axy > vp.max_horiz_accel) {
        const float s = vp.max_horiz_accel / axy;
        a_des.x *= s;
        a_des.y *= s;
    }
    a_des.z = ClampF(a_des.z, -5.0f, 10.5f);

    // Desired total force in world frame
    const Vec3 f_des{vp.mass * a_des.x, vp.mass * a_des.y, vp.mass * (a_des.z + kGravity)};

    // Normalize quaternion
    const float qn = SqrtF(qw * qw + qx * qx + qy * qy + qz * qz);
    if (qn > 1e-6f) {
        const float inv = 1.0f / qn;
        qw *= inv;
        qx *= inv;
        qy *= inv;
        qz *= inv;
    } else {
        qw = 1.0f;
        qx = qy = qz = 0.0f;
    }

    // Current rotation matrix R columns b1, b2, b3 (body->world)
    const Vec3 b1{
        1.0f - 2.0f * (qy * qy + qz * qz),
        2.0f * (qx * qy + qw * qz),
        2.0f * (qx * qz - qw * qy),
    };
    const Vec3 b2{
        2.0f * (qx * qy - qw * qz),
        1.0f - 2.0f * (qx * qx + qz * qz),
        2.0f * (qy * qz + qw * qx),
    };
    const Vec3 b3{
        2.0f * (qx * qz + qw * qy),
        2.0f * (qy * qz - qw * qx),
        1.0f - 2.0f * (qx * qx + qy * qy),
    };

    // Collective thrust projection onto current body +Z
    const float thrust = ClampF(Dot(f_des, b3), 0.4f, 4.0f * vp.max_motor_n);

    // Desired rotation matrix Rd (yaw = 0 -> b1c = (1, 0, 0))
    const Vec3 b3d = Normalize(f_des, {0.0f, 0.0f, 1.0f});
    const Vec3 b2d = Normalize(Cross(b3d, {1.0f, 0.0f, 0.0f}), {0.0f, 1.0f, 0.0f});
    const Vec3 b1d = Cross(b2d, b3d);

    // Matrix M = Rd^T * R
    const float m01 = Dot(b1d, b2);
    const float m02 = Dot(b1d, b3);
    const float m10 = Dot(b2d, b1);
    const float m12 = Dot(b2d, b3);
    const float m20 = Dot(b3d, b1);
    const float m21 = Dot(b3d, b2);

    // SO(3) attitude error eR = 0.5 * vee(Rd^T * R - R^T * Rd)
    const Vec3 eR{
        0.5f * (m21 - m12),
        0.5f * (m02 - m20),
        0.5f * (m10 - m01),
    };

    const float tx = ClampF(-vp.kr_x * eR.x - vp.kw_x * omega.x, -vp.max_tx, vp.max_tx);
    const float ty = ClampF(-vp.kr_y * eR.y - vp.kw_y * omega.y, -vp.max_ty, vp.max_ty);
    const float tz = ClampF(-vp.kr_z * eR.z - vp.kw_z * omega.z, -vp.max_tz, vp.max_tz);

    // Exact orthogonal rectangular X-quadrotor inverse mixing:
    //   m0=FL(+arm_x,+arm_y), m1=FR(+arm_x,-arm_y),
    //   m2=RR(-arm_x,-arm_y), m3=RL(-arm_x,+arm_y)
    const float f_term = thrust * 0.25f;
    const float tx_term = tx / (4.0f * vp.arm_y);
    const float ty_term = ty / (4.0f * vp.arm_x);
    float tz_term = (vp.yaw_sign * tz) / (4.0f * vp.yaw_coeff);

    // Priority airmode mixing: first mix collective + roll + pitch
    float b0 = f_term + tx_term - ty_term;
    float b1m = f_term - tx_term - ty_term;
    float b2m = f_term - tx_term + ty_term;
    float b3m = f_term + tx_term + ty_term;

    // Collective desaturation shift preserves roll/pitch differential torque even at high maneuvers
    const float max_b = MaxF(MaxF(b0, b1m), MaxF(b2m, b3m));
    const float min_b = MinF(MinF(b0, b1m), MinF(b2m, b3m));
    if (max_b > vp.max_motor_n) {
        const float shift = max_b - vp.max_motor_n;
        b0 -= shift;
        b1m -= shift;
        b2m -= shift;
        b3m -= shift;
    } else if (min_b < 0.0f) {
        const float shift = -min_b;
        const float headroom = vp.max_motor_n - max_b;
        const float apply = MinF(shift, MaxF(headroom, 0.0f));
        b0 += apply;
        b1m += apply;
        b2m += apply;
        b3m += apply;
    }

    // Limit yaw term so yaw can NEVER saturate roll/pitch authority!
    const float min_after = MinF(MinF(b0, b1m), MinF(b2m, b3m));
    const float max_after = MaxF(MaxF(b0, b1m), MaxF(b2m, b3m));
    const float yaw_room = MaxF(MinF(min_after, vp.max_motor_n - max_after), 0.25f);
    tz_term = ClampF(tz_term, -yaw_room, yaw_room);

    m0 = ClampF(b0 - tz_term, 0.0f, vp.max_motor_n);
    m1 = ClampF(b1m + tz_term, 0.0f, vp.max_motor_n);
    m2 = ClampF(b2m - tz_term, 0.0f, vp.max_motor_n);
    m3 = ClampF(b3m + tz_term, 0.0f, vp.max_motor_n);
}

inline int32_t StepDronePose(uint64_t id, float x, float y, float z, float qw, float qx, float qy, float qz,
                             float sim_t) noexcept {

    auto cfg_opt = g_config.find(uint64_t{1});
    if (!cfg_opt) {
        return whisk::err("sim_config not initialized");
    }
    SimConfig cfg = *cfg_opt;

    const size_t n = ScanAllDronesIntoStatic();
    size_t self_idx = n;
    for (size_t i = 0; i < n; ++i) {
        if (g_scan_drones[i].id == id) {
            self_idx = i;
            break;
        }
    }
    if (self_idx == n) {
        return whisk::err("unknown drone id");
    }

    Drone self = g_scan_drones[self_idx];

    // 1. Estimate linear & angular velocities purely inside WhiskDB from live pose stream
    if (self.update_count > 0) {
        const float raw_dt = sim_t - self.last_sim_t;
        if (raw_dt > 1e-4f) {
            const float dt = ClampF(raw_dt, 0.002f, 0.10f);
            const float inv_dt = 1.0f / dt;

            const float rvx = (x - self.x) * inv_dt;
            const float rvy = (y - self.y) * inv_dt;
            const float rvz = (z - self.z) * inv_dt;
            constexpr float kAlphaV = 0.48f;
            self.vx = kAlphaV * rvx + (1.0f - kAlphaV) * self.vx;
            self.vy = kAlphaV * rvy + (1.0f - kAlphaV) * self.vy;
            self.vz = kAlphaV * rvz + (1.0f - kAlphaV) * self.vz;

            // Body angular velocity from q_prev^* * q_curr
            float dq_w = self.qw * qw + self.qx * qx + self.qy * qy + self.qz * qz;
            float dq_x = self.qw * qx - self.qx * qw - self.qy * qz + self.qz * qy;
            float dq_y = self.qw * qy + self.qx * qz - self.qy * qw - self.qz * qx;
            float dq_z = self.qw * qz - self.qx * qy + self.qy * qx - self.qz * qw;
            if (dq_w < 0.0f) {
                dq_x = -dq_x;
                dq_y = -dq_y;
                dq_z = -dq_z;
            }
            const float two_inv_dt = 2.0f * inv_dt;
            constexpr float kAlphaW = 0.55f;
            self.wx = kAlphaW * (dq_x * two_inv_dt) + (1.0f - kAlphaW) * self.wx;
            self.wy = kAlphaW * (dq_y * two_inv_dt) + (1.0f - kAlphaW) * self.wy;
            self.wz = kAlphaW * (dq_z * two_inv_dt) + (1.0f - kAlphaW) * self.wz;
        }
    } else {
        self.vx = self.vy = self.vz = 0.0f;
        self.wx = self.wy = self.wz = 0.0f;
    }

    self.x = x;
    self.y = y;
    self.z = z;
    self.qw = qw;
    self.qx = qx;
    self.qy = qy;
    self.qz = qz;
    self.last_sim_t = sim_t;
    self.update_count += 1;
    // Reflect self's updated pose in static scan buffer for consistent wave checks
    g_scan_drones[self_idx] = self;

    const VehicleParams vp = GetVehicleParams(cfg.vehicle_profile);

    // 2. Latch failure trigger timestamp on first failing observation
    bool config_dirty = false;
    cfg.total_steps += 1;

    if (cfg.failure_triggered != 0 && cfg.failure_trigger_t < 0.0f) {
        cfg.failure_trigger_t = sim_t;
        config_dirty = true;
    }

    // 3. Dedicated failing drone(s) behavior (works in BOTH scenarios!)
    if (self.role == kRoleFailing) {
        if (cfg.failure_triggered != 0 || self.status == kStatusFailing) {
            if (self.z <= 0.32f) {
                self.status = kStatusCrashed;
                self.m0 = self.m1 = self.m2 = self.m3 = 0.0f;
            } else {
                self.status = kStatusFailing;
                const float since_fail = (cfg.failure_trigger_t >= 0.0f) ? (sim_t - cfg.failure_trigger_t) : 1.0f;
                if (since_fail >= 0.0f && since_fail < 0.08f) {
                    self.m0 = 1.6f;
                    self.m1 = 0.0f;
                    self.m2 = 0.0f;
                    self.m3 = 0.0f;
                } else {
                    self.m0 = self.m1 = self.m2 = self.m3 = 0.0f;
                }
            }
        } else {
            self.status = kStatusHovering;
            self.cmd_x = self.home_x;
            self.cmd_y = self.home_y;
            self.cmd_z = self.home_z;
            const Vec3 pos_err{self.cmd_x - self.x, self.cmd_y - self.y, self.cmd_z - self.z};
            const Vec3 a_des{
                4.0f * pos_err.x - 3.0f * self.vx,
                4.0f * pos_err.y - 3.0f * self.vy,
                6.0f * pos_err.z - 3.8f * self.vz,
            };
            ComputeSe3Motors(vp, a_des, qw, qx, qy, qz, {self.wx, self.wy, self.wz}, self.m0, self.m1, self.m2,
                             self.m3);
        }

        if (g_drones.update(self) < 0) {
            return whisk::err("failed to update failing drone state");
        }
        if (config_dirty || (cfg.total_steps % 20ULL) == 0ULL) {
            (void)g_config.update(cfg);
        }
        MotorCommand out{self.m0, self.m1, self.m2, self.m3, self.status, self.nearest_dist, self.cmd_x, self.cmd_y};
        return whisk::ok(out);
    }

    // 4. Automatic crippled-drone detection OR explicit per-drone kill on an active drone
    const float up_z = 1.0f - 2.0f * (qx * qx + qy * qy);
    if (self.status == kStatusCrashed || self.z <= 0.30f) {
        self.status = kStatusCrashed;
        self.m0 = self.m1 = self.m2 = self.m3 = 0.0f;
        (void)g_drones.update(self);
        MotorCommand out{0.0f, 0.0f, 0.0f, 0.0f, self.status, self.nearest_dist, self.cmd_x, self.cmd_y};
        return whisk::ok(out);
    }
    if (self.status == kStatusFailing) {
        self.m0 = self.m1 = self.m2 = self.m3 = 0.0f;
        (void)g_drones.update(self);
        MotorCommand out{0.0f, 0.0f, 0.0f, 0.0f, self.status, self.nearest_dist, self.cmd_x, self.cmd_y};
        return whisk::ok(out);
    }
    if (self.update_count > 12 && (up_z < 0.15f || (up_z < 0.45f && self.vz < -5.5f))) {
        // Truly flipped/tumbling drone (e.g. broken prop) — mark as falling threat!
        self.status = kStatusFailing;
    }

    // 5. Auto-advance wave choreography in `sky_crossings` (checked once per tick by drone #1)
    if (cfg.scenario_mode == kScenarioSkyCrossings && cfg.auto_cycle != 0 && self_idx == 0 &&
        (sim_t - cfg.wave_start_t) >= 4.0f) {
        uint32_t active_cnt = 0;
        uint32_t arrived_cnt = 0;
        for (size_t k = 0; k < n; ++k) {
            const Drone& dk = g_scan_drones[k];
            if (dk.role == kRoleActive && dk.status != kStatusFailing && dk.status != kStatusCrashed) {
                ++active_cnt;
                const float ex = dk.cmd_x - dk.x;
                const float ey = dk.cmd_y - dk.y;
                const float ez = dk.cmd_z - dk.z;
                if (ex * ex + ey * ey + ez * ez < 1.15f * 1.15f) {
                    ++arrived_cnt;
                }
            }
        }
        const float wave_elapsed = sim_t - cfg.wave_start_t;
        const bool most_arrived = (active_cnt > 0 && arrived_cnt * 100U >= active_cnt * 84U);
        if (most_arrived || wave_elapsed >= 13.5f) {
            cfg.wave_index += 1U;
            cfg.wave_start_t = sim_t;
            config_dirty = true;
            AssignCrossingWaveTargets(cfg, n);
            (void)g_drones.update_batch(g_scan_drones, n);
            self.cmd_x = g_scan_drones[self_idx].cmd_x;
            self.cmd_y = g_scan_drones[self_idx].cmd_y;
            self.cmd_z = g_scan_drones[self_idx].cmd_z;
        }
    }

    // =========================================================================
    // 6. Scenario-Specific Collision Avoidance + Motion Planning (100% in DB!)
    // =========================================================================
    Vec3 a_threat{0.0f, 0.0f, 0.0f};
    Vec3 a_peer{0.0f, 0.0f, 0.0f};
    bool under_threat = false;
    bool any_airborne_falling = false;
    float nearest_dist = 999.0f;
    bool hit_collision = false;

    const float r_threat = MaxF(cfg.threat_radius, 1.5f);
    const float r_avoid = MaxF(cfg.avoidance_radius, 0.9f);
    const bool avoid_on = (cfg.avoidance_enabled != 0);
    const bool is_crossing = (cfg.scenario_mode == kScenarioSkyCrossings);

    Vec3 a_swirl{0.0f, 0.0f, 0.0f};
    Vec3 a_hard{0.0f, 0.0f, 0.0f};
    float nearest_active_dist = 999.0f;

    const float r_predict = MaxF(r_avoid * 1.65f, 2.80f);
    const float r_hard = MaxF(r_avoid * 1.24f, 2.05f);

    for (size_t j = 0; j < n; ++j) {
        if (j == self_idx) continue;
        const Drone& other = g_scan_drones[j];

        const float dx = self.x - other.x;
        const float dy = self.y - other.y;
        const float dz = self.z - other.z;
        const float dist3 = SqrtF(dx * dx + dy * dy + dz * dz);

        if (other.status != kStatusCrashed) {
            if (dist3 < nearest_dist) {
                nearest_dist = dist3;
            }
            if (other.role == kRoleActive && dist3 < nearest_active_dist) {
                nearest_active_dist = dist3;
            }
            if (dist3 < kCollisionSep && self.z > 0.6f && other.z > 0.6f) {
                hit_collision = true;
            }
        }

        if (!avoid_on) continue;

        // A. Falling / crippled drone threat prediction & radial XY parting force
        if (other.status == kStatusFailing && other.z > 0.45f) {
            any_airborne_falling = true;
            if (other.z > self.z - 1.8f) {
                float t_cross = 0.0f;
                const float h = other.z - self.z;
                if (h > 0.0f) {
                    const float disc = other.vz * other.vz + 2.0f * kGravity * h;
                    t_cross = (other.vz + SqrtF(MaxF(disc, 0.0f))) / kGravity;
                    t_cross = ClampF(t_cross, 0.0f, 1.8f);
                }
                const float pred_x = other.x + other.vx * t_cross;
                const float pred_y = other.y + other.vy * t_cross;

                const float ex = self.x - pred_x;
                const float ey = self.y - pred_y;
                const float r_xy = SqrtF(ex * ex + ey * ey);

                if (r_xy < r_threat) {
                    under_threat = true;
                    Vec3 dir{};
                    if (r_xy > 0.08f) {
                        dir = {ex / r_xy, ey / r_xy, 0.0f};
                    } else {
                        const float hx = self.home_x - pred_x;
                        const float hy = self.home_y - pred_y;
                        const float hr = SqrtF(hx * hx + hy * hy);
                        dir = (hr > 0.08f) ? Vec3{hx / hr, hy / hr, 0.0f} : EscapeDirectionForId(self.id);
                    }

                    const float ratio = 1.0f - (r_xy / r_threat);
                    const float urgency = (t_cross < 0.7f) ? 1.35f : 1.0f;
                    const float mag = 15.5f * urgency * (0.28f + 0.72f * ratio) * ratio;
                    a_threat.x += dir.x * mag;
                    a_threat.y += dir.y * mag;

                    const float v_rad = self.vx * dir.x + self.vy * dir.y;
                    if (v_rad < 0.0f) {
                        a_threat.x -= dir.x * v_rad * 2.4f;
                        a_threat.y -= dir.y * v_rad * 2.4f;
                    }
                }
            }
            continue;
        }

        if (other.role != kRoleActive || other.status == kStatusCrashed) continue;

        if (is_crossing) {
            // -----------------------------------------------------------------
            // B1. Sky-Crossings: Decoupled Predictive CPA Vortex Swirl +
            //     Un-diluted Hard Rotor-Tip Safety Barrier + Closing Brake
            // -----------------------------------------------------------------
            if (dist3 > 7.0f) continue;

            const float rvx = self.vx - other.vx;
            const float rvy = self.vy - other.vy;
            const float rvz = self.vz - other.vz;

            // Keep vertical separation generous (0.85 scale -> 1.85m horizontal = 2.18m vertical)
            const float z_w = 0.85f;
            const float dist_e = SqrtF(dx * dx + dy * dy + (dz * z_w) * (dz * z_w));
            const float xy_d = SqrtF(dx * dx + dy * dy);
            const Vec3 sep_xy = (xy_d > 0.04f) ? Vec3{dx / xy_d, dy / xy_d, 0.0f} : EscapeDirectionForId(self.id);
            const Vec3 sep3 = Normalize({dx, dy, dz}, sep_xy);
            // Consistent Right-Hand-Rule passing tangent -> deadlock-free CCW vortex!
            const Vec3 rhr_xy{-sep_xy.y, sep_xy.x, 0.0f};

            // 1) Long-range Predictive CPA Right-Hand-Rule Swirl (kept separate so it never dilutes a_hard!)
            const float p_dot_v = dx * rvx + dy * rvy + dz * rvz;
            if (p_dot_v < -0.05f) {
                const float v_sq = rvx * rvx + rvy * rvy + rvz * rvz + 1e-4f;
                const float t_cpa = ClampF(-p_dot_v / v_sq, 0.0f, 1.8f);
                const float cx = dx + rvx * t_cpa;
                const float cy = dy + rvy * t_cpa;
                const float cz = dz + rvz * t_cpa;
                const float d_cpa = SqrtF(cx * cx + cy * cy + (cz * z_w) * (cz * z_w));

                if (d_cpa < r_predict) {
                    const float pen = 1.0f - (d_cpa / r_predict);
                    const float urgency = 1.0f / (0.35f + t_cpa);
                    const float mag = ClampF(4.2f * pen * urgency, 0.0f, 5.5f);
                    const float cxy = SqrtF(cx * cx + cy * cy);
                    const Vec3 cpa_xy = (cxy > 0.08f) ? Vec3{cx / cxy, cy / cxy, 0.0f} : rhr_xy;

                    a_swirl.x += (0.40f * cpa_xy.x + 0.85f * rhr_xy.x) * mag;
                    a_swirl.y += (0.40f * cpa_xy.y + 0.85f * rhr_xy.y) * mag;
                }
            }

            // 2) Short-range Hard Rotor-Tip Safety Barrier (NEVER diluted by swirl or goal!)
            if (dist_e < r_hard) {
                const float pen = r_hard - dist_e;
                // Physical Skydio X2 & Gazebo X3 tip-to-tip contact is 0.72m -> asymptote at 0.88m!
                const float denom = MaxF(dist_e - 0.88f, 0.04f);
                const float rep_mag = ClampF(8.0f * (pen / denom), 0.0f, 24.0f);

                a_hard.x += sep_xy.x * rep_mag;
                a_hard.y += sep_xy.y * rep_mag;

                // 3D Vertical Escape: ALWAYS break co-planar pinches when tightly squeezed (< 1.38m)
                if (AbsF(dz) > 0.14f) {
                    a_hard.z += ((dz > 0.0f) ? 1.0f : -1.0f) * ClampF(0.48f * rep_mag, 0.0f, 5.8f);
                } else if (dist_e < 1.38f) {
                    const float z_tie = (self.id > other.id) ? 1.0f : -1.0f;
                    a_hard.z += z_tie * ClampF(0.26f * rep_mag, 0.0f, 3.6f);
                }

                // Gentle local swirl only inside hard bubble to prevent symmetric stalling
                if (dist_e < 1.50f) {
                    const float sw = ClampF(0.30f * rep_mag, 0.0f, 4.0f);
                    a_swirl.x += rhr_xy.x * sw;
                    a_swirl.y += rhr_xy.y * sw;
                }

                // Strong relative closing-velocity brake along 3D separation line (stops rear-ending & head-on!)
                const float v_close = -(rvx * sep3.x + rvy * sep3.y + rvz * sep3.z);
                if (v_close > 0.0f) {
                    const float damp = ClampF(6.5f * v_close, 0.0f, 16.0f);
                    a_hard.x += sep3.x * damp;
                    a_hard.y += sep3.y * damp;
                    a_hard.z += sep3.z * damp * 0.80f;
                }
            }
        } else {
            // -----------------------------------------------------------------
            // B2. Falling-Plane Pure Planar XY Ripple Avoidance
            // -----------------------------------------------------------------
            if (dist3 < r_avoid) {
                const float xy_d = SqrtF(dx * dx + dy * dy);
                Vec3 sep_dir = (xy_d > 0.03f) ? Vec3{dx / xy_d, dy / xy_d, 0.0f} : EscapeDirectionForId(self.id);

                const float pen = r_avoid - dist3;
                const float denom = MaxF(dist3 - 0.76f, 0.06f);
                const float rep_mag = ClampF(12.0f * (pen / denom), 0.0f, 20.0f);
                a_peer.x += sep_dir.x * rep_mag;
                a_peer.y += sep_dir.y * rep_mag;

                if (dist3 < 1.12f) {
                    const float swirl = ClampF(0.35f * rep_mag, 0.0f, 4.8f);
                    a_peer.x += (-sep_dir.y) * swirl;
                    a_peer.y += (sep_dir.x) * swirl;
                }

                const float rvx = self.vx - other.vx;
                const float rvy = self.vy - other.vy;
                const float v_close = -(rvx * sep_dir.x + rvy * sep_dir.y);
                if (v_close > 0.0f) {
                    const float damp = ClampF(4.2f * v_close, 0.0f, 12.0f);
                    a_peer.x += sep_dir.x * damp;
                    a_peer.y += sep_dir.y * damp;
                }
            }
        }
    }

    Vec3 a_des{0.0f, 0.0f, 0.0f};

    if (is_crossing) {
        // 1. Congestion-regulated speed + central aerial roundabout swirl:
        //    Fast in open air, silky-smooth in the dense core; drones approaching (0,0)
        //    naturally enter a shared CCW roundabout around the 2.0m vortex eye so
        //    100+ drones never jam at a single mathematical point!
        const float base_v = ClampF(cfg.cruise_speed, 1.0f, 6.0f);
        float traffic_scale = 1.0f;
        if (avoid_on && nearest_active_dist < 3.0f) {
            traffic_scale = ClampF((nearest_active_dist - 0.90f) / 2.10f, 0.18f, 1.0f);
        }
        const float v_max = base_v * traffic_scale;

        const Vec3 to_goal{self.cmd_x - self.x, self.cmd_y - self.y, self.cmd_z - self.z};
        Vec3 v_des{to_goal.x * 1.15f, to_goal.y * 1.15f, to_goal.z * 1.10f};
        if (avoid_on) {
            const float r_center = SqrtF(self.x * self.x + self.y * self.y);
            const float g_dist_xy = SqrtF(to_goal.x * to_goal.x + to_goal.y * to_goal.y);
            // Active when transiting through the central 4.8m hub toward a distant goal
            if (r_center > 0.15f && r_center < 4.8f && g_dist_xy > 2.2f) {
                const float hub_w = (1.0f - r_center / 4.8f);
                const float tx = -self.y / r_center;
                const float ty = self.x / r_center;
                const float swirl_v = base_v * 0.52f * hub_w;
                v_des.x += tx * swirl_v;
                v_des.y += ty * swirl_v;
                // Keep a clean 1.8m eye in the dead center so drones orbit smoothly around it
                if (r_center < 1.8f) {
                    const float out_v = (1.8f - r_center) * 1.4f;
                    v_des.x += (self.x / r_center) * out_v;
                    v_des.y += (self.y / r_center) * out_v;
                }
            }
        }
        const float v_xy = SqrtF(v_des.x * v_des.x + v_des.y * v_des.y);
        if (v_xy > v_max) {
            const float s = v_max / v_xy;
            v_des.x *= s;
            v_des.y *= s;
        }
        v_des.z = ClampF(v_des.z, -2.0f, 2.0f);

        // 2. Clamp vortex swirl independently so it NEVER overwhelms radial safety barrier
        const float sw_xy = SqrtF(a_swirl.x * a_swirl.x + a_swirl.y * a_swirl.y);
        if (sw_xy > 4.8f) {
            const float s = 4.8f / sw_xy;
            a_swirl.x *= s;
            a_swirl.y *= s;
        }

        // 3. Yield goal pull when inside tight safety zone so hard barrier ALWAYS wins
        const float hard_xy = SqrtF(a_hard.x * a_hard.x + a_hard.y * a_hard.y);
        float goal_w = under_threat ? 0.10f : ClampF(1.0f - (hard_xy / 8.0f), 0.10f, 1.0f);
        if (avoid_on && nearest_active_dist < 1.25f) {
            goal_w = MinF(goal_w, 0.12f);
        }

        Vec3 a_soft{
            2.8f * goal_w * (v_des.x - self.vx) - (1.0f - goal_w) * 2.2f * self.vx + a_swirl.x,
            2.8f * goal_w * (v_des.y - self.vy) - (1.0f - goal_w) * 2.2f * self.vy + a_swirl.y,
            3.6f * (v_des.z - self.vz),
        };
        const float soft_xy = SqrtF(a_soft.x * a_soft.x + a_soft.y * a_soft.y);
        if (soft_xy > 6.0f) {
            const float s = 6.0f / soft_xy;
            a_soft.x *= s;
            a_soft.y *= s;
        }

        // Clamp hard barrier generously so emergency braking always has full vehicle authority
        if (hard_xy > 14.0f) {
            const float s = 14.0f / hard_xy;
            a_hard.x *= s;
            a_hard.y *= s;
        }
        a_hard.z = ClampF(a_hard.z, -4.5f, 4.5f);

        a_des.x = a_soft.x + a_hard.x + a_threat.x;
        a_des.y = a_soft.y + a_hard.y + a_threat.y;
        a_des.z = a_soft.z + a_hard.z;

        // Soft floor & ceiling safety cushion
        if (self.z < 2.0f) {
            a_des.z += 7.5f * (2.0f - self.z);
        } else if (self.z > 16.0f) {
            a_des.z -= 4.0f * (self.z - 16.0f);
        }

        const bool actively_avoiding = (under_threat || sw_xy > 1.0f || hard_xy > 1.0f);
        if (actively_avoiding) {
            if (self.status != kStatusEvading) {
                cfg.evasion_events += 1;
                config_dirty = true;
            }
            self.status = kStatusEvading;
        } else {
            const float gdist = Norm(to_goal);
            self.status = (gdist > 0.45f) ? kStatusReforming : kStatusHovering;
        }
    } else {
        // Classic `falling_plane` status & formation hold/reform logic
        const float peer_mag = SqrtF(a_peer.x * a_peer.x + a_peer.y * a_peer.y);
        const bool being_pushed = (peer_mag > 1.2f);

        if (under_threat) {
            if (self.status != kStatusEvading) {
                cfg.evasion_events += 1;
                config_dirty = true;
            }
            self.status = kStatusEvading;
        }

        if (cfg.reform_enabled != 0) {
            self.cmd_x = self.home_x;
            self.cmd_y = self.home_y;
            self.cmd_z = self.home_z;
            if (!under_threat) {
                const float home_err = SqrtF((self.home_x - self.x) * (self.home_x - self.x) +
                                             (self.home_y - self.y) * (self.home_y - self.y));
                if (home_err > 0.22f) {
                    self.status = any_airborne_falling && being_pushed ? kStatusEvading : kStatusReforming;
                } else {
                    self.status = kStatusHovering;
                }
            }
        } else {
            self.cmd_z = self.home_z;
            if (under_threat || (any_airborne_falling && being_pushed)) {
                self.cmd_x = self.x;
                self.cmd_y = self.y;
                if (!under_threat) {
                    self.status = kStatusEvading;
                }
            } else {
                self.status = kStatusHovering;
            }
        }

        float kp_xy = 3.8f;
        if (under_threat) {
            kp_xy = (cfg.reform_enabled != 0) ? 0.25f : 0.0f;
        } else if (being_pushed) {
            kp_xy = (cfg.reform_enabled != 0) ? 0.40f : 0.0f;
        } else if (self.status == kStatusReforming) {
            kp_xy = 1.8f;
        }

        a_des = {
            kp_xy * (self.cmd_x - self.x) - 3.3f * self.vx + a_threat.x + a_peer.x,
            kp_xy * (self.cmd_y - self.y) - 3.3f * self.vy + a_threat.y + a_peer.y,
            6.5f * (self.cmd_z - self.z) - 4.0f * self.vz,
        };
    }

    ComputeSe3Motors(vp, a_des, qw, qx, qy, qz, {self.wx, self.wy, self.wz}, self.m0, self.m1, self.m2, self.m3);

    self.nearest_dist = nearest_dist;

    if (nearest_dist < cfg.min_separation) {
        cfg.min_separation = nearest_dist;
        config_dirty = true;
    }
    if (hit_collision) {
        cfg.collision_count += 1;
        config_dirty = true;
    }

    if (g_drones.update(self) < 0) {
        return whisk::err("failed to update active drone state");
    }
    if (config_dirty || (cfg.total_steps % 20ULL) == 0ULL) {
        (void)g_config.update(cfg);
    }

    MotorCommand out{self.m0, self.m1, self.m2, self.m3, self.status, self.nearest_dist, self.cmd_x, self.cmd_y};
    return whisk::ok(out);
}

} // namespace

// =============================================================================
// Exported WhiskDB Lifecycle & RPC Functions
// =============================================================================

WHISK_INIT() {
    if (g_config.ensure_exists() < 0) {
        return whisk::err("failed to create sim_config table");
    }
    if (g_drones.ensure_exists() < 0) {
        return whisk::err("failed to create drones table");
    }
    if (!g_config.find(uint64_t{1})) {
        SimConfig def = DefaultConfig();
        if (g_config.insert(def) < 0) {
            return whisk::err("failed to insert default sim_config");
        }
        if (PopulateFormation(def) < 0) {
            return whisk::err("failed to populate default 9+1 formation");
        }
    }
    whisk::LogInfo("drone_control_whisk initialized (supports falling_plane & sky_crossings)");
    return whisk::ok();
}

WHISK_FUNC(configure_swarm) {
    whisk::Reader args(_args_ptr, _args_len);
    uint32_t plane_rows = 3;
    uint32_t plane_cols = 3;
    uint32_t failing_count = 1;
    float plane_spacing = 1.45f;
    float plane_altitude = 4.0f;
    float failing_altitude = 10.0f;
    uint32_t reform_enabled = 1;

    if (!args.ReadAll(plane_rows, plane_cols, failing_count, plane_spacing, plane_altitude, failing_altitude,
                      reform_enabled)) {
        return whisk::err(
            "expected (u32 rows, u32 cols, u32 failing, f32 spacing, f32 plane_alt, f32 failing_alt, u32 reform)");
    }
    if (plane_rows == 0 || plane_cols == 0 || plane_rows * plane_cols + failing_count > kMaxDrones) {
        return whisk::err("invalid swarm dimensions (max 2048 drones)");
    }

    auto prev = g_config.find(uint64_t{1});
    SimConfig cfg = DefaultConfig();
    if (prev) {
        cfg.avoidance_enabled = prev->avoidance_enabled;
        cfg.vehicle_profile = prev->vehicle_profile;
    }
    cfg.scenario_mode = kScenarioFallingPlane;
    cfg.plane_rows = plane_rows;
    cfg.plane_cols = plane_cols;
    cfg.failing_count = failing_count;
    cfg.plane_spacing = ClampF(plane_spacing, 0.75f, 5.0f);
    cfg.plane_altitude = ClampF(plane_altitude, 2.0f, 30.0f);
    cfg.failing_altitude = MaxF(failing_altitude, cfg.plane_altitude + 3.0f);
    cfg.reform_enabled = reform_enabled ? 1U : 0U;
    cfg.avoidance_radius = MaxF(cfg.plane_spacing * 0.92f, 1.05f);
    cfg.threat_radius = MaxF(cfg.plane_spacing * 2.25f, 2.85f);

    if (g_config.upsert(cfg) < 0) {
        return whisk::err("failed to upsert sim_config");
    }
    const int32_t spawned = PopulateFormation(cfg);
    if (spawned < 0) {
        return spawned;
    }

    whisk::FmtBuf<128> msg;
    msg.str("configured falling_plane: ")
        .u64(plane_rows)
        .ch('x')
        .u64(plane_cols)
        .str(" + ")
        .u64(failing_count)
        .str(" failing");
    whisk::LogInfo(msg.view());

    return whisk::ok(static_cast<uint32_t>(spawned));
}

WHISK_FUNC(configure_crossing) {
    whisk::Reader args(_args_ptr, _args_len);
    uint32_t swarm_count = 64;
    float arena_radius = 10.0f;
    float cruise_speed = 3.4f;
    uint32_t layers = 2;
    uint32_t failing_count = 0;
    uint32_t auto_cycle = 1;

    if (!args.ReadAll(swarm_count, arena_radius, cruise_speed, layers, failing_count, auto_cycle)) {
        return whisk::err("expected (u32 swarm_count, f32 arena_radius, f32 cruise_speed, u32 layers, u32 "
                          "failing_count, u32 auto_cycle)");
    }
    if (swarm_count < 4 || swarm_count + failing_count > kMaxDrones) {
        return whisk::err("sky_crossings swarm_count must be >= 4 and total <= 2048");
    }

    auto prev = g_config.find(uint64_t{1});
    SimConfig cfg = DefaultConfig();
    if (prev) {
        cfg.avoidance_enabled = prev->avoidance_enabled;
        cfg.vehicle_profile = prev->vehicle_profile;
    }
    cfg.scenario_mode = kScenarioSkyCrossings;
    cfg.swarm_count = swarm_count;
    cfg.swarm_layers = ClampF(static_cast<float>(layers), 1.0f, 5.0f) >= 1.0f
                           ? static_cast<uint32_t>(ClampF(static_cast<float>(layers), 1.0f, 5.0f))
                           : 1U;
    cfg.failing_count = failing_count;
    cfg.auto_cycle = auto_cycle ? 1U : 0U;
    cfg.wave_index = 0;
    cfg.wave_start_t = 0.0f;
    // Ensure safe outer radius for circumference spacing >= 1.55m
    const float per_layer = static_cast<float>(swarm_count) / static_cast<float>(cfg.swarm_layers);
    const float min_r = MaxF(5.5f, SqrtF(per_layer) * 1.45f);
    cfg.arena_radius = ClampF(MaxF(arena_radius, min_r), 5.5f, 45.0f);
    cfg.cruise_speed = ClampF(cruise_speed, 1.0f, 6.0f);
    cfg.plane_altitude = 3.5f;
    cfg.failing_altitude = cfg.plane_altitude + static_cast<float>(cfg.swarm_layers) * 2.6f + 4.0f;
    cfg.avoidance_radius = 1.80f;
    cfg.threat_radius = 3.20f;

    if (g_config.upsert(cfg) < 0) {
        return whisk::err("failed to upsert sky_crossings sim_config");
    }
    const int32_t spawned = PopulateFormation(cfg);
    if (spawned < 0) {
        return spawned;
    }

    whisk::FmtBuf<128> msg;
    msg.str("configured sky_crossings: ")
        .u64(swarm_count)
        .str(" active + ")
        .u64(failing_count)
        .str(" failing, layers=")
        .u64(cfg.swarm_layers);
    whisk::LogInfo(msg.view());

    return whisk::ok(static_cast<uint32_t>(spawned));
}

WHISK_FUNC(next_wave) {
    auto cfg_opt = g_config.find(uint64_t{1});
    if (!cfg_opt) return whisk::err("sim_config missing");
    SimConfig cfg = *cfg_opt;
    if (cfg.scenario_mode != kScenarioSkyCrossings) {
        return whisk::ok(uint32_t{0});
    }
    const size_t n = ScanAllDronesIntoStatic();
    float cur_t = cfg.wave_start_t;
    for (size_t i = 0; i < n; ++i) {
        if (g_scan_drones[i].last_sim_t > cur_t) cur_t = g_scan_drones[i].last_sim_t;
    }
    cfg.wave_index += 1U;
    cfg.wave_start_t = cur_t;
    AssignCrossingWaveTargets(cfg, n);
    if (n > 0) {
        (void)g_drones.update_batch(g_scan_drones, n);
    }
    if (g_config.update(cfg) < 0) return whisk::err("failed to update wave_index");
    whisk::LogInfo("advanced sky_crossings choreography to next wave");
    return whisk::ok(cfg.wave_index);
}

WHISK_FUNC(set_cruise_speed) {
    whisk::Reader args(_args_ptr, _args_len);
    float speed = 3.4f;
    if (!args.Read(speed)) {
        return whisk::err("expected f32 'speed'");
    }
    auto cfg_opt = g_config.find(uint64_t{1});
    if (!cfg_opt) return whisk::err("sim_config missing");
    SimConfig cfg = *cfg_opt;
    cfg.cruise_speed = ClampF(speed, 1.0f, 6.0f);
    if (g_config.update(cfg) < 0) return whisk::err("failed to update cruise_speed");
    return whisk::ok(cfg.cruise_speed);
}

WHISK_FUNC(set_auto_cycle) {
    whisk::Reader args(_args_ptr, _args_len);
    uint32_t enable = 1;
    if (!args.Read(enable)) {
        return whisk::err("expected u32 'enable'");
    }
    auto cfg_opt = g_config.find(uint64_t{1});
    if (!cfg_opt) return whisk::err("sim_config missing");
    SimConfig cfg = *cfg_opt;
    cfg.auto_cycle = enable ? 1U : 0U;
    if (g_config.update(cfg) < 0) return whisk::err("failed to update auto_cycle");
    return whisk::ok(cfg.auto_cycle);
}

WHISK_FUNC(trigger_failure) {
    whisk::Reader args(_args_ptr, _args_len);
    uint32_t enable = 1;
    if (!args.Eof() && !args.Read(enable)) {
        return whisk::err("expected optional u32 'enable'");
    }
    auto cfg_opt = g_config.find(uint64_t{1});
    if (!cfg_opt) return whisk::err("sim_config missing");
    SimConfig cfg = *cfg_opt;
    cfg.failure_triggered = enable ? 1U : 0U;
    if (enable == 0) {
        cfg.failure_trigger_t = -1.0f;
    }
    if (g_config.update(cfg) < 0) return whisk::err("failed to update sim_config");
    whisk::LogInfo(enable ? "FAILURE TRIGGERED on top drone(s)" : "FAILURE CLEARED");
    return whisk::ok(cfg.failure_triggered);
}

WHISK_FUNC(set_reform) {
    whisk::Reader args(_args_ptr, _args_len);
    uint32_t enable = 1;
    if (!args.Read(enable)) {
        return whisk::err("expected u32 'enable'");
    }
    auto cfg_opt = g_config.find(uint64_t{1});
    if (!cfg_opt) return whisk::err("sim_config missing");
    SimConfig cfg = *cfg_opt;
    cfg.reform_enabled = enable ? 1U : 0U;
    if (g_config.update(cfg) < 0) return whisk::err("failed to update sim_config");
    return whisk::ok(cfg.reform_enabled);
}

WHISK_FUNC(set_avoidance) {
    whisk::Reader args(_args_ptr, _args_len);
    uint32_t enable = 1;
    if (!args.Read(enable)) {
        return whisk::err("expected u32 'enable'");
    }
    auto cfg_opt = g_config.find(uint64_t{1});
    if (!cfg_opt) return whisk::err("sim_config missing");
    SimConfig cfg = *cfg_opt;
    cfg.avoidance_enabled = enable ? 1U : 0U;
    if (g_config.update(cfg) < 0) return whisk::err("failed to update sim_config");
    whisk::LogInfo(enable ? "avoidance_enabled = ON" : "avoidance_enabled = OFF (crash test mode)");
    return whisk::ok(cfg.avoidance_enabled);
}

WHISK_FUNC(set_vehicle_profile) {
    whisk::Reader args(_args_ptr, _args_len);
    uint32_t profile = kProfileSkydioX2;
    if (!args.Read(profile)) {
        return whisk::err("expected u32 'profile' (0=SkydioX2, 1=GazeboX3)");
    }
    auto cfg_opt = g_config.find(uint64_t{1});
    if (!cfg_opt) return whisk::err("sim_config missing");
    SimConfig cfg = *cfg_opt;
    cfg.vehicle_profile = (profile == kProfileGazeboX3) ? kProfileGazeboX3 : kProfileSkydioX2;
    if (g_config.update(cfg) < 0) return whisk::err("failed to update sim_config");
    return whisk::ok(cfg.vehicle_profile);
}

WHISK_FUNC(tune_params) {
    whisk::Reader args(_args_ptr, _args_len);
    float threat_radius = 2.85f;
    float avoidance_radius = 1.33f;
    float plane_altitude = 4.0f;
    if (!args.ReadAll(threat_radius, avoidance_radius, plane_altitude)) {
        return whisk::err("expected (f32 threat_radius, f32 avoidance_radius, f32 plane_altitude)");
    }
    auto cfg_opt = g_config.find(uint64_t{1});
    if (!cfg_opt) return whisk::err("sim_config missing");
    SimConfig cfg = *cfg_opt;
    cfg.threat_radius = ClampF(threat_radius, 1.0f, 8.0f);
    cfg.avoidance_radius = ClampF(avoidance_radius, 0.7f, 4.0f);
    cfg.plane_altitude = ClampF(plane_altitude, 1.5f, 20.0f);
    if (g_config.update(cfg) < 0) return whisk::err("failed to update sim_config");

    if (cfg.scenario_mode == kScenarioFallingPlane) {
        const size_t n = ScanAllDronesIntoStatic();
        for (size_t i = 0; i < n; ++i) {
            if (g_scan_drones[i].role == kRoleActive) {
                g_scan_drones[i].home_z = cfg.plane_altitude;
                g_scan_drones[i].cmd_z = cfg.plane_altitude;
            }
        }
        if (n > 0) (void)g_drones.update_batch(g_scan_drones, n);
    }
    return whisk::ok(uint32_t{1});
}

WHISK_FUNC(tune_formation) {
    whisk::Reader args(_args_ptr, _args_len);
    float threat_radius = 2.85f;
    float avoidance_radius = 1.33f;
    float plane_altitude = 4.0f;
    float failing_altitude = 10.0f;
    float plane_spacing = 1.45f;
    if (!args.ReadAll(threat_radius, avoidance_radius, plane_altitude, failing_altitude, plane_spacing)) {
        return whisk::err("expected (f32 threat_radius, f32 avoidance_radius, f32 plane_altitude, f32 "
                          "failing_altitude, f32 plane_spacing)");
    }
    auto cfg_opt = g_config.find(uint64_t{1});
    if (!cfg_opt) return whisk::err("sim_config missing");
    SimConfig cfg = *cfg_opt;
    cfg.threat_radius = ClampF(threat_radius, 1.0f, 8.0f);
    cfg.avoidance_radius = ClampF(avoidance_radius, 0.7f, 4.0f);
    cfg.plane_altitude = ClampF(plane_altitude, 1.5f, 20.0f);
    cfg.failing_altitude = MaxF(ClampF(failing_altitude, 4.0f, 30.0f), cfg.plane_altitude + 2.5f);
    cfg.plane_spacing = ClampF(plane_spacing, 0.85f, 4.5f);
    if (g_config.update(cfg) < 0) return whisk::err("failed to update sim_config");

    if (cfg.scenario_mode == kScenarioFallingPlane) {
        const size_t n = ScanAllDronesIntoStatic();
        const float half_r = 0.5f * static_cast<float>(cfg.plane_rows - 1);
        const float half_c = 0.5f * static_cast<float>(cfg.plane_cols - 1);
        const float span_x = MaxF(0.6f * static_cast<float>(cfg.plane_cols - 1) * cfg.plane_spacing, 0.0f);
        const float span_y = MaxF(0.6f * static_cast<float>(cfg.plane_rows - 1) * cfg.plane_spacing, 0.0f);
        uint32_t fcols = 1;
        while (fcols * fcols < cfg.failing_count)
            ++fcols;
        const uint32_t frows = (cfg.failing_count + fcols - 1) / fcols;

        uint32_t plane_idx = 0;
        uint32_t fail_idx = 0;
        for (size_t i = 0; i < n; ++i) {
            Drone& d = g_scan_drones[i];
            if (d.role == kRoleActive) {
                const uint32_t r = plane_idx / cfg.plane_cols;
                const uint32_t c = plane_idx % cfg.plane_cols;
                d.home_x = (static_cast<float>(c) - half_c) * cfg.plane_spacing;
                d.home_y = (static_cast<float>(r) - half_r) * cfg.plane_spacing;
                d.home_z = cfg.plane_altitude;
                if (cfg.reform_enabled != 0) {
                    d.cmd_x = d.home_x;
                    d.cmd_y = d.home_y;
                }
                d.cmd_z = cfg.plane_altitude;
                ++plane_idx;
            } else {
                float fx = 0.0f;
                float fy = 0.0f;
                if (cfg.failing_count > 1) {
                    const uint32_t fr = fail_idx / fcols;
                    const uint32_t fc = fail_idx % fcols;
                    const float u =
                        (fcols > 1) ? (static_cast<float>(fc) / static_cast<float>(fcols - 1) - 0.5f) : 0.0f;
                    const float v =
                        (frows > 1) ? (static_cast<float>(fr) / static_cast<float>(frows - 1) - 0.5f) : 0.0f;
                    fx = u * span_x;
                    fy = v * span_y;
                }
                d.home_x = fx;
                d.home_y = fy;
                d.home_z = cfg.failing_altitude + 0.6f * static_cast<float>(fail_idx % 3);
                d.cmd_x = d.home_x;
                d.cmd_y = d.home_y;
                d.cmd_z = d.home_z;
                ++fail_idx;
            }
        }
        if (n > 0) (void)g_drones.update_batch(g_scan_drones, n);
    }
    return whisk::ok(uint32_t{1});
}

WHISK_FUNC(reset_scenario) {
    auto prev = g_config.find(uint64_t{1});
    SimConfig cfg = prev ? *prev : DefaultConfig();
    cfg.failure_triggered = 0;
    cfg.failure_trigger_t = -1.0f;
    cfg.wave_index = 0;
    cfg.wave_start_t = 0.0f;
    cfg.total_steps = 0;
    cfg.collision_count = 0;
    cfg.evasion_events = 0;
    cfg.min_separation = 999.0f;
    if (g_config.upsert(cfg) < 0) {
        return whisk::err("failed to reset sim_config");
    }
    const int32_t spawned = PopulateFormation(cfg);
    if (spawned < 0) {
        return spawned;
    }
    whisk::LogInfo("scenario reset to initial formation");
    return whisk::ok(static_cast<uint32_t>(spawned));
}

WHISK_FUNC(fail_drone) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t drone_id = 0;
    uint32_t enable = 1;
    if (!args.ReadAll(drone_id, enable)) {
        return whisk::err("expected (u64 drone_id, u32 enable)");
    }
    auto d_opt = g_drones.find(drone_id);
    if (!d_opt) return whisk::err("unknown drone id");
    Drone d = *d_opt;
    if (enable != 0) {
        d.status = kStatusFailing;
        d.m0 = d.m1 = d.m2 = d.m3 = 0.0f;
    } else {
        d.status = kStatusHovering;
    }
    if (g_drones.update(d) < 0) return whisk::err("failed to update drone");
    return whisk::ok(d.status);
}

WHISK_FUNC(get_config) {
    auto cfg_opt = g_config.find(uint64_t{1});
    if (!cfg_opt) return whisk::err("sim_config missing");
    return whisk::ok(*cfg_opt);
}

// Primary per-drone RPC: drone sends ONLY live 3D pose + sim clock -> receives 4 motor thrusts
WHISK_FUNC(report_pose) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t id = 0;
    float x = 0.0f, y = 0.0f, z = 0.0f;
    float qw = 1.0f, qx = 0.0f, qy = 0.0f, qz = 0.0f;
    float sim_t = 0.0f;
    if (!args.ReadAll(id, x, y, z, qw, qx, qy, qz, sim_t)) {
        return whisk::err("expected (u64 id, f32 x,y,z, f32 qw,qx,qy,qz, f32 sim_t)");
    }
    return StepDronePose(id, x, y, z, qw, qx, qy, qz, sim_t);
}

WHISK_FUNC(report_position) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t id = 0;
    float x = 0.0f, y = 0.0f, z = 0.0f;
    float sim_t = 0.0f;
    if (!args.ReadAll(id, x, y, z, sim_t)) {
        return whisk::err("expected (u64 id, f32 x,y,z, f32 sim_t)");
    }
    return StepDronePose(id, x, y, z, 1.0f, 0.0f, 0.0f, 0.0f, sim_t);
}

WHISK_FUNC(get_metrics) {
    auto cfg_opt = g_config.find(uint64_t{1});
    if (!cfg_opt) return whisk::err("sim_config missing");
    const SimConfig& cfg = *cfg_opt;
    const size_t n = ScanAllDronesIntoStatic();

    SimMetrics m{};
    m.total_drones = static_cast<uint32_t>(n);
    m.reform_enabled = cfg.reform_enabled;
    m.failure_triggered = cfg.failure_triggered;
    m.scenario_mode = cfg.scenario_mode;
    m.wave_index = cfg.wave_index;
    m.total_steps = 0;
    m.collision_count = cfg.collision_count;
    m.evasion_events = cfg.evasion_events;
    m.min_separation = cfg.min_separation;

    for (size_t i = 0; i < n; ++i) {
        const Drone& d = g_scan_drones[i];
        m.total_steps += d.update_count;
        if (d.role == kRoleActive)
            m.plane_count += 1;
        else
            m.failing_count += 1;
        if (d.status == kStatusEvading)
            m.evading_count += 1;
        else if (d.status == kStatusReforming)
            m.reforming_count += 1;
        else if (d.status == kStatusCrashed)
            m.crashed_count += 1;
    }
    return whisk::ok(m);
}

WHISK_EXPORT_META(
    whisk::fn_meta<uint32_t>("configure_swarm",
                             whisk::args(whisk::arg<uint32_t>("plane_rows"), whisk::arg<uint32_t>("plane_cols"),
                                         whisk::arg<uint32_t>("failing_count"), whisk::arg<float>("plane_spacing"),
                                         whisk::arg<float>("plane_altitude"), whisk::arg<float>("failing_altitude"),
                                         whisk::arg<uint32_t>("reform_enabled"))),
    whisk::fn_meta<uint32_t>("configure_crossing",
                             whisk::args(whisk::arg<uint32_t>("swarm_count"), whisk::arg<float>("arena_radius"),
                                         whisk::arg<float>("cruise_speed"), whisk::arg<uint32_t>("layers"),
                                         whisk::arg<uint32_t>("failing_count"), whisk::arg<uint32_t>("auto_cycle"))),
    whisk::fn_meta<uint32_t>("next_wave"),
    whisk::fn_meta<float>("set_cruise_speed", whisk::args(whisk::arg<float>("speed"))),
    whisk::fn_meta<uint32_t>("set_auto_cycle", whisk::args(whisk::arg<uint32_t>("enable"))),
    whisk::fn_meta<uint32_t>("trigger_failure", whisk::args(whisk::arg<uint32_t>("enable"))),
    whisk::fn_meta<uint32_t>("set_reform", whisk::args(whisk::arg<uint32_t>("enable"))),
    whisk::fn_meta<uint32_t>("set_avoidance", whisk::args(whisk::arg<uint32_t>("enable"))),
    whisk::fn_meta<uint32_t>("set_vehicle_profile", whisk::args(whisk::arg<uint32_t>("profile"))),
    whisk::fn_meta<uint32_t>("tune_params",
                             whisk::args(whisk::arg<float>("threat_radius"), whisk::arg<float>("avoidance_radius"),
                                         whisk::arg<float>("plane_altitude"))),
    whisk::fn_meta<uint32_t>("tune_formation",
                             whisk::args(whisk::arg<float>("threat_radius"), whisk::arg<float>("avoidance_radius"),
                                         whisk::arg<float>("plane_altitude"), whisk::arg<float>("failing_altitude"),
                                         whisk::arg<float>("plane_spacing"))),
    whisk::fn_meta<uint32_t>("reset_scenario"),
    whisk::fn_meta<uint32_t>("fail_drone",
                             whisk::args(whisk::arg<uint64_t>("drone_id"), whisk::arg<uint32_t>("enable"))),
    whisk::fn_meta("get_config"),
    whisk::fn_meta("report_pose",
                   whisk::args(whisk::arg<uint64_t>("id"), whisk::arg<float>("x"), whisk::arg<float>("y"),
                               whisk::arg<float>("z"), whisk::arg<float>("qw"), whisk::arg<float>("qx"),
                               whisk::arg<float>("qy"), whisk::arg<float>("qz"), whisk::arg<float>("sim_t"))),
    whisk::fn_meta("report_position",
                   whisk::args(whisk::arg<uint64_t>("id"), whisk::arg<float>("x"), whisk::arg<float>("y"),
                               whisk::arg<float>("z"), whisk::arg<float>("sim_t"))),
    whisk::fn_meta("get_metrics"))

WHISK_TEST(default_formation_and_evasion) {
    WHISK_ASSERT_EQ(whisk::test::call(__init__), 0);
    WHISK_ASSERT_EQ(g_drones.count(), int64_t{10});

    WHISK_ASSERT_EQ(whisk::test::call(trigger_failure, uint32_t{1}), 0);

    WHISK_ASSERT_EQ(whisk::test::call(report_pose, uint64_t{10}, 0.0f, 0.0f, 8.0f, 1.0f, 0.0f, 0.0f, 0.0f, 2.0f), 0);
    const auto fcmd = whisk::test::result<MotorCommand>();
    WHISK_ASSERT_EQ(fcmd.status, kStatusFailing);

    WHISK_ASSERT_EQ(whisk::test::call(report_pose, uint64_t{5}, 0.0f, 0.0f, 4.0f, 1.0f, 0.0f, 0.0f, 0.0f, 2.02f), 0);
    const auto pcmd = whisk::test::result<MotorCommand>();
    WHISK_ASSERT_EQ(pcmd.status, kStatusEvading);
    WHISK_ASSERT(AbsF(pcmd.m0 - pcmd.m2) > 0.01f || AbsF(pcmd.m1 - pcmd.m3) > 0.01f);
    return whisk::ok();
}

WHISK_TEST(sky_crossings_mega_swarm_and_waves) {
    WHISK_ASSERT_EQ(whisk::test::call(__init__), 0);
    WHISK_ASSERT_EQ(
        whisk::test::call(configure_crossing, uint32_t{120}, 12.0f, 3.5f, uint32_t{2}, uint32_t{2}, uint32_t{1}), 0);
    WHISK_ASSERT_EQ(whisk::test::result<uint32_t>(), uint32_t{122});
    WHISK_ASSERT_EQ(g_drones.count(), int64_t{122});

    // Advance wave and verify wave_index increments
    WHISK_ASSERT_EQ(whisk::test::call(next_wave), 0);
    WHISK_ASSERT_EQ(whisk::test::result<uint32_t>(), uint32_t{1});
    return whisk::ok();
}

WHISK_TEST(gazebo_x3_yaw_negative_feedback) {
    WHISK_ASSERT_EQ(whisk::test::call(__init__), 0);
    WHISK_ASSERT_EQ(whisk::test::call(set_vehicle_profile, kProfileGazeboX3), 0);

    // Drone 5 tilted slightly +yaw (qw=cos(0.1), qz=+sin(0.1)) -> must apply -Z body torque!
    // On Gazebo X3, CCW rotors (m1, m3) produce -Z torque on body, CW rotors (m0, m2) produce +Z torque.
    // So to oppose +yaw, m1 & m3 MUST be HIGHER than m0 & m2!
    WHISK_ASSERT_EQ(
        whisk::test::call(report_pose, uint64_t{5}, 0.0f, 0.0f, 4.0f, 0.995004f, 0.0f, 0.0f, 0.099833f, 0.02f), 0);
    const auto cmd = whisk::test::result<MotorCommand>();
    WHISK_ASSERT(cmd.m1 > cmd.m0);
    WHISK_ASSERT(cmd.m3 > cmd.m2);
    return whisk::ok();
}
