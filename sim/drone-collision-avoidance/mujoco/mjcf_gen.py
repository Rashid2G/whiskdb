"""Dynamic MuJoCo MJCF 3D world generator bootstrapped from Google DeepMind's
official MuJoCo Menagerie `skydio_x2` quadrotor model.

Features:
  - Official textured 3D Skydio X2 mesh (`X2_lowpoly.obj` + 1024px texture)
  - Exact DeepMind Skydio X2 inertia, mass (1.325 kg), collision boxes, and
    4 per-rotor collision ellipsoids + 4 real MuJoCo `<motor>` site actuators
  - Real MuJoCo fluid aerodynamics (`density="1.225" viscosity="1.8e-5"`)
  - Supports BOTH `sky_crossings` (4-squadron mega-swarm arena) and `falling_plane`
  - Per-rotor visual health/damage discs so shattered propellers are visually
    obvious and physically lose thrust on impact
"""

from __future__ import annotations

from pathlib import Path
from typing import List, Tuple

ASSETS_DIR = Path(__file__).resolve().parent.parent / "assets" / "skydio_x2" / "assets"

# Canonical motor ordering matching drone_control_whisk.cpp:
#   m0 = FL (+0.14, +0.18, +0.08, CW  gear=-0.0201) -> DeepMind x2 thrust3
#   m1 = FR (+0.14, -0.18, +0.08, CCW gear=+0.0201) -> DeepMind x2 thrust4
#   m2 = RR (-0.14, -0.18, +0.05, CW  gear=-0.0201) -> DeepMind x2 thrust1
#   m3 = RL (-0.14, +0.18, +0.05, CCW gear=+0.0201) -> DeepMind x2 thrust2
ROTOR_SPECS = [
    ("r0",  0.14,  0.18, 0.08, -0.0201),  # m0: Front-Left  (CW)
    ("r1",  0.14, -0.18, 0.08,  0.0201),  # m1: Front-Right (CCW)
    ("r2", -0.14, -0.18, 0.05, -0.0201),  # m2: Rear-Right  (CW)
    ("r3", -0.14,  0.18, 0.05,  0.0201),  # m3: Rear-Left   (CCW)
]


def generate_mjcf(
    drones: List[Tuple[int, int, int, float, float, float]],
    plane_altitude: float = 4.0,
    failing_altitude: float = 10.0,
    scenario: str = "falling_plane",
    arena_radius: float = 10.0,
    asset_dir: Path | None = None,
) -> str:
    """Generate a complete MuJoCo XML scene using real Skydio X2 meshes & actuators."""
    mesh_dir = (asset_dir or ASSETS_DIR).resolve()
    max_xy = 6.0
    max_z = max(plane_altitude, failing_altitude)
    for _, _, _, x, y, z in drones:
        max_xy = max(max_xy, abs(x) + 5.0, abs(y) + 5.0)
        max_z = max(max_z, z + 2.0)

    cam_dist = max(14.5, max_xy * 1.62)
    cam_z = max(9.5, max_z * 0.92 if scenario == "falling_plane" else max_xy * 0.85)

    bodies_xml: List[str] = []
    actuators_xml: List[str] = []

    for drone_id, role, group_id, hx, hy, hz in drones:
        is_fail = role == 1
        g = group_id % 4
        if is_fail:
            led_mat = "mat_led_fail"
            ring_mat = "mat_rotor_fail"
            mesh_mat = "mat_x2_fail"
        elif scenario == "sky_crossings":
            led_mat = f"mat_squad_led_{g}"
            ring_mat = f"mat_squad_rotor_{g}"
            mesh_mat = f"mat_x2_squad_{g}"
        else:
            led_mat = "mat_led_plane"
            ring_mat = "mat_rotor_ok"
            mesh_mat = "mat_x2_body"
        name = f"drone_{drone_id}"

        rotor_geoms: List[str] = []
        for idx, (rtag, rx, ry, rz, yaw_gear) in enumerate(ROTOR_SPECS):
            rotor_geoms.append(
                f'      <geom name="g_{name}_{rtag}" type="ellipsoid" pos="{rx:.3f} {ry:.3f} {rz:.3f}" '
                f'size="0.13 0.13 0.012" mass="0.25" material="{ring_mat}" '
                f'contype="1" conaffinity="1" friction="0.6 0.02 0.02"/>'
            )
            rotor_geoms.append(
                f'      <site name="s_{name}_{rtag}" pos="{rx:.3f} {ry:.3f} {rz:.3f}" size="0.01"/>'
            )
            actuators_xml.append(
                f'    <motor name="act_{name}_m{idx}" site="s_{name}_{rtag}" '
                f'ctrlrange="0 13" gear="0 0 1 0 0 {yaw_gear:.4f}"/>'
            )

        led_rad = "0.058" if scenario == "sky_crossings" else "0.044"
        bodies_xml.append(
            f"""
    <body name="{name}" pos="{hx:.4f} {hy:.4f} {hz:.4f}">
      <freejoint name="j_{name}"/>
      <!-- Official Google DeepMind Skydio X2 textured 3D mesh -->
      <geom name="g_{name}_mesh" type="mesh" mesh="skydio_x2_mesh" material="{mesh_mat}"
            quat="0 0 1 1" mass="0" contype="0" conaffinity="0"/>
      <!-- Official Skydio X2 fuselage collision boxes (contype=1) -->
      <geom name="g_{name}_body1" type="box" size="0.06 0.027 0.02" pos="0.04 0 0.02"
            mass="0" contype="1" conaffinity="1" material="mat_invisible"/>
      <geom name="g_{name}_body2" type="box" size="0.06 0.027 0.02" pos="0.04 0 0.06"
            mass="0" contype="1" conaffinity="1" material="mat_invisible"/>
      <geom name="g_{name}_body3" type="box" size="0.05 0.027 0.02" pos="-0.07 0 0.065"
            mass="0" contype="1" conaffinity="1" material="mat_invisible"/>
      <!-- Central fuselage mass ellipsoid (0.325 kg -> total 1.325 kg exact Skydio X2) -->
      <geom name="g_{name}_core" type="ellipsoid" size="0.16 0.04 0.02" pos="0 0 0.02"
            mass="0.325" contype="0" conaffinity="0" material="mat_invisible"/>
      <!-- High-visibility telemetry LED beacon on top of fuselage -->
      <geom name="g_{name}_led" type="sphere" pos="0.02 0 0.098" size="{led_rad}"
            mass="0" material="{led_mat}" contype="0" conaffinity="0"/>
{chr(10).join(rotor_geoms)}
    </body>"""
        )

    if scenario == "sky_crossings":
        r_outer = max(5.5, arena_radius)
        floor_markers = f"""
    <!-- Sky-Crossings Arena Vortex Hub & 4-Way Crossing Lanes -->
    <geom name="vortex_hub" type="cylinder" pos="0 0 0.005" size="2.4 0.005"
          material="mat_vortex_hub" contype="0" conaffinity="0"/>
    <geom name="arena_ring_disc" type="cylinder" pos="0 0 0.002" size="{r_outer:.2f} 0.002"
          material="mat_arena_disc" contype="0" conaffinity="0"/>
    <geom name="lane_ew" type="box" pos="0 0 0.006" size="{r_outer * 1.08:.2f} 0.08 0.003"
          material="mat_lane_ew" contype="0" conaffinity="0"/>
    <geom name="lane_ns" type="box" pos="0 0 0.006" size="0.08 {r_outer * 1.08:.2f} 0.003"
          material="mat_lane_ns" contype="0" conaffinity="0"/>"""
    else:
        floor_markers = """
    <!-- Visual drop-zone marker on floor -->
    <geom name="drop_marker" type="cylinder" pos="0 0 0.004" size="2.4 0.004"
          material="mat_target_ring" contype="0" conaffinity="0"/>"""

    return f"""<mujoco model="whiskdb_skydio_x2_swarm">
  <compiler angle="radian" coordinate="local" autolimits="true" assetdir="{mesh_dir}"/>
  <option timestep="0.005" gravity="0 0 -9.81" density="1.225" viscosity="0.000018" integrator="RK4"/>

  <visual>
    <headlight diffuse="0.72 0.74 0.78" ambient="0.40 0.42 0.46" specular="0.3 0.3 0.3"/>
    <rgba haze="0.05 0.07 0.12 1"/>
    <global offwidth="1280" offheight="720"/>
    <quality shadowsize="2048"/>
  </visual>

  <asset>
    <texture type="skybox" builtin="gradient" rgb1="0.10 0.15 0.26" rgb2="0.02 0.04 0.08" width="512" height="512"/>
    <texture name="tex_grid" type="2d" builtin="checker" rgb1="0.14 0.17 0.24" rgb2="0.19 0.23 0.32"
             width="512" height="512" mark="edge" markrgb="0.28 0.36 0.48"/>
    <texture name="tex_x2" type="2d" file="X2_lowpoly_texture_SpinningProps_1024.png"/>
    <mesh name="skydio_x2_mesh" file="X2_lowpoly.obj" scale="0.01 0.01 0.01"/>

    <material name="mat_floor" texture="tex_grid" texrepeat="28 28" texuniform="true" reflectance="0.12"/>
    <material name="mat_x2_body" texture="tex_x2" specular="0.45" shininess="0.6"/>
    <material name="mat_x2_fail" texture="tex_x2" rgba="1.0 0.30 0.26 1.0" specular="0.5" shininess="0.6"/>
    <material name="mat_x2_squad_0" texture="tex_x2" rgba="0.72 0.96 1.00 1.0" specular="0.5" shininess="0.6"/>
    <material name="mat_x2_squad_1" texture="tex_x2" rgba="1.00 0.72 0.92 1.0" specular="0.5" shininess="0.6"/>
    <material name="mat_x2_squad_2" texture="tex_x2" rgba="0.72 1.00 0.84 1.0" specular="0.5" shininess="0.6"/>
    <material name="mat_x2_squad_3" texture="tex_x2" rgba="1.00 0.94 0.68 1.0" specular="0.5" shininess="0.6"/>
    <material name="mat_invisible" rgba="0 0 0 0"/>

    <material name="mat_led_plane" rgba="0.15 0.92 1.00 1.0" emission="0.65"/>
    <material name="mat_led_evade" rgba="1.00 0.92 0.25 1.0" emission="0.95"/>
    <material name="mat_led_reform" rgba="0.22 0.95 0.55 1.0" emission="0.65"/>
    <material name="mat_led_fail" rgba="1.00 0.15 0.20 1.0" emission="0.95"/>
    <material name="mat_led_damaged" rgba="1.00 0.35 0.00 1.0" emission="1.00"/>
    <material name="mat_led_crashed" rgba="0.45 0.08 0.10 1.0" emission="0.20"/>

    <material name="mat_squad_led_0" rgba="0.10 0.88 1.00 1.0" emission="0.80"/>
    <material name="mat_squad_led_1" rgba="0.98 0.28 0.80 1.0" emission="0.80"/>
    <material name="mat_squad_led_2" rgba="0.18 0.96 0.52 1.0" emission="0.80"/>
    <material name="mat_squad_led_3" rgba="1.00 0.78 0.14 1.0" emission="0.80"/>

    <material name="mat_rotor_ok" rgba="0.25 0.88 1.00 0.26"/>
    <material name="mat_rotor_fail" rgba="1.00 0.25 0.25 0.32"/>
    <material name="mat_rotor_broken" rgba="1.00 0.12 0.00 0.95" emission="0.90"/>
    <material name="mat_squad_rotor_0" rgba="0.15 0.88 1.00 0.34"/>
    <material name="mat_squad_rotor_1" rgba="0.98 0.30 0.82 0.34"/>
    <material name="mat_squad_rotor_2" rgba="0.20 0.96 0.55 0.34"/>
    <material name="mat_squad_rotor_3" rgba="1.00 0.80 0.16 0.34"/>

    <material name="mat_target_ring" rgba="0.95 0.22 0.22 0.32"/>
    <material name="mat_vortex_hub" rgba="0.12 0.75 1.00 0.28" emission="0.30"/>
    <material name="mat_arena_disc" rgba="0.16 0.24 0.38 0.28"/>
    <material name="mat_lane_ew" rgba="0.15 0.88 1.00 0.45" emission="0.35"/>
    <material name="mat_lane_ns" rgba="0.98 0.30 0.80 0.45" emission="0.35"/>
  </asset>

  <worldbody>
    <light pos="6 -8 22" dir="-0.3 0.4 -1" diffuse="0.95 0.96 1.0" specular="0.35 0.35 0.35" castshadow="true"/>
    <light pos="-12 12 18" dir="0.5 -0.5 -1" diffuse="0.45 0.52 0.62" castshadow="false"/>

    <!-- Cameras: full arena + close-up + top-down vortex view -->
    <camera name="iso_hero" pos="{cam_dist * 0.68:.2f} {-cam_dist * 0.68:.2f} {cam_z:.2f}"
            xyaxes="0.707 0.707 0 -0.24 0.24 0.940" fovy="52"/>
    <camera name="closeup_hero" pos="5.2 -5.2 {plane_altitude + 3.2:.2f}"
            xyaxes="0.707 0.707 0 -0.24 0.24 0.940" fovy="48"/>
    <camera name="top_down" pos="0.0 -0.01 {max(20.0, max_xy * 2.1):.2f}"
            xyaxes="1 0 0 0 1 0" fovy="54"/>

    <!-- Arena ground plane -->
    <geom name="floor" type="plane" size="{max_xy * 2.8:.1f} {max_xy * 2.8:.1f} 0.1"
          material="mat_floor" contype="1" conaffinity="1" friction="1.0 0.05 0.05"/>
{floor_markers}
{"".join(bodies_xml)}
  </worldbody>

  <actuator>
{chr(10).join(actuators_xml)}
  </actuator>
</mujoco>
"""
