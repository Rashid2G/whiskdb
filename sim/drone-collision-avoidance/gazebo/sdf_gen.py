"""Dynamic Gazebo Harmonic (SDF 1.9) world generator bootstrapped from Open Robotics'
official Gazebo Fuel `X3 UAV` 3D quadrotor model + `gz-sim-multicopter-motor-model-system`
+ `gz-sim-contact-system` for realistic blade aerodynamics and prop-shatter damage!

Supports BOTH scenarios:
  - `falling_plane` : Tight formation plane + falling top drone(s)
  - `sky_crossings` : High-density 4-squadron 3D mega-swarm crossings arena
"""

from __future__ import annotations

from typing import List, Tuple

# Exact Open Robotics X3 UAV rotor definitions (from official gazebo_x3/model.sdf)
X3_ROTORS = [
    # (idx, name, pos, turning_dir, mesh_file, color_rgba)
    (0, "X3/rotor_0", " 0.13 -0.22 0.023", "ccw", "propeller_ccw.dae", "0.15 0.75 1.0 1"),
    (1, "X3/rotor_1", "-0.13  0.20 0.023", "ccw", "propeller_ccw.dae", "0.95 0.25 0.25 1"),
    (2, "X3/rotor_2", " 0.13  0.22 0.023", "cw",  "propeller_cw.dae",  "0.15 0.75 1.0 1"),
    (3, "X3/rotor_3", "-0.13 -0.20 0.023", "cw",  "propeller_cw.dae",  "0.95 0.25 0.25 1"),
]

# Vivid squadron colors for `sky_crossings` (Cyan, Magenta, Emerald, Gold)
SQUADRON_COLORS = [
    ("0.10 0.88 1.00 1", "0.08 0.58 0.75 1"),  # 0: Cyan
    ("0.98 0.28 0.78 1", "0.75 0.15 0.58 1"),  # 1: Magenta
    ("0.18 0.96 0.52 1", "0.10 0.68 0.34 1"),  # 2: Emerald
    ("1.00 0.80 0.15 1", "0.78 0.58 0.08 1"),  # 3: Gold
]


def generate_sdf(
    drones: List[Tuple[int, int, int, float, float, float]],
    whisk_host: str = "127.0.0.1",
    whisk_port: int = 8080,
    module_name: str = "drone_sim",
    ctrl_hz: float = 50.0,
    plane_altitude: float = 4.0,
    failing_altitude: float = 10.0,
    scenario: str = "falling_plane",
    arena_radius: float = 10.0,
    camera_save_dir: str = "",
    realtime: bool = False,
    mesh_dir: str = "/sim/assets/gazebo_x3/meshes",
) -> str:
    max_xy = 6.0
    for _, _, _, x, y, _ in drones:
        max_xy = max(max_xy, abs(x) + 6.0, abs(y) + 6.0)

    cam_dist = max(14.0, max_xy * 1.50)
    cam_z = max(9.5, failing_altitude * 0.92 if scenario == "falling_plane" else max_xy * 0.78)

    camera_block = ""
    sensors_system = ""
    if camera_save_dir:
        sensors_system = """
    <plugin filename="gz-sim-sensors-system" name="gz::sim::systems::Sensors">
      <render_engine>ogre</render_engine>
    </plugin>"""
        camera_block = f"""
    <model name="observer_camera">
      <static>true</static>
      <pose>{cam_dist * 0.65:.2f} {-cam_dist * 0.65:.2f} {cam_z:.2f} 0 0.34 2.356</pose>
      <link name="cam_link">
        <sensor name="iso_cam" type="camera">
          <always_on>true</always_on>
          <update_rate>4</update_rate>
          <topic>/iso_cam</topic>
          <visualize>false</visualize>
          <camera>
            <horizontal_fov>1.08</horizontal_fov>
            <image>
              <width>1280</width>
              <height>720</height>
              <format>R8G8B8</format>
            </image>
            <clip><near>0.2</near><far>200</far></clip>
            <save enabled="true">
              <path>{camera_save_dir}</path>
            </save>
          </camera>
        </sensor>
      </link>
    </model>"""

    rtf = "1.0" if realtime else "0"
    rtur = "200" if realtime else "0"

    # Floor arena markers tailored to scenario
    if scenario == "sky_crossings":
        r_outer = max(5.5, arena_radius)
        arena_markers = f"""
    <model name="crossing_arena_markers">
      <static>true</static>
      <pose>0 0 0.004 0 0 0</pose>
      <link name="markers">
        <visual name="center_vortex_disc">
          <geometry><cylinder><radius>2.4</radius><length>0.008</length></cylinder></geometry>
          <material>
            <ambient>0.12 0.72 0.98 0.35</ambient>
            <diffuse>0.12 0.72 0.98 0.35</diffuse>
            <emissive>0.05 0.35 0.55 1</emissive>
          </material>
        </visual>
        <visual name="outer_arena_disc">
          <pose>0 0 -0.002 0 0 0</pose>
          <geometry><cylinder><radius>{r_outer:.2f}</radius><length>0.004</length></cylinder></geometry>
          <material>
            <ambient>0.14 0.22 0.36 0.40</ambient>
            <diffuse>0.14 0.22 0.36 0.40</diffuse>
          </material>
        </visual>
        <visual name="lane_ew">
          <pose>0 0 0.003 0 0 0</pose>
          <geometry><box><size>{r_outer * 2.15:.2f} 0.16 0.005</size></box></geometry>
          <material>
            <ambient>0.22 0.85 0.95 0.55</ambient>
            <diffuse>0.22 0.85 0.95 0.55</diffuse>
            <emissive>0.08 0.38 0.48 1</emissive>
          </material>
        </visual>
        <visual name="lane_ns">
          <pose>0 0 0.003 0 0 0</pose>
          <geometry><box><size>0.16 {r_outer * 2.15:.2f} 0.005</size></box></geometry>
          <material>
            <ambient>0.95 0.32 0.78 0.55</ambient>
            <diffuse>0.95 0.32 0.78 0.55</diffuse>
            <emissive>0.42 0.10 0.35 1</emissive>
          </material>
        </visual>
      </link>
    </model>"""
    else:
        arena_markers = """
    <model name="drop_zone_marker">
      <static>true</static>
      <pose>0 0 0.005 0 0 0</pose>
      <link name="ring">
        <visual name="disc">
          <geometry><cylinder><radius>2.4</radius><length>0.01</length></cylinder></geometry>
          <material>
            <ambient>0.85 0.18 0.20 0.55</ambient>
            <diffuse>0.85 0.18 0.20 0.55</diffuse>
          </material>
        </visual>
      </link>
    </model>"""

    models_xml: List[str] = []
    for drone_id, role, group_id, hx, hy, hz in drones:
        is_fail = role == 1
        if is_fail:
            beacon_col = "1.0 0.14 0.18 1"
            beacon_em = "0.85 0.08 0.08 1"
        elif scenario == "sky_crossings":
            beacon_col, beacon_em = SQUADRON_COLORS[group_id % len(SQUADRON_COLORS)]
        else:
            beacon_col = "0.10 0.88 1.0 1"
            beacon_em = "0.08 0.55 0.70 1"
        mname = f"drone_{drone_id}"

        rotor_blocks: List[str] = []
        motor_plugins: List[str] = []
        for ridx, rname, rpos, rdir, rmesh, rcol in X3_ROTORS:
            if is_fail:
                prop_col = "1.0 0.20 0.20 1"
            elif scenario == "sky_crossings":
                prop_col = beacon_col
            else:
                prop_col = rcol
            rotor_blocks.append(
                f"""
      <link name="{rname}">
        <pose>{rpos} 0 0 0</pose>
        <inertial>
          <mass>0.005</mass>
          <inertia>
            <ixx>9.75e-07</ixx><iyy>4.17041e-05</iyy><izz>4.26041e-05</izz>
            <ixy>0</ixy><ixz>0</ixz><iyz>0</iyz>
          </inertia>
        </inertial>
        <collision name="{mname}_r{ridx}_col">
          <geometry><cylinder><radius>0.11</radius><length>0.012</length></cylinder></geometry>
        </collision>
        <visual name="{mname}_r{ridx}_vis">
          <geometry>
            <mesh><scale>0.1 0.1 0.1</scale><uri>file://{mesh_dir}/{rmesh}</uri></mesh>
          </geometry>
          <material><ambient>{prop_col}</ambient><diffuse>{prop_col}</diffuse></material>
        </visual>
        <sensor name="r{ridx}_contact" type="contact">
          <always_on>true</always_on>
          <update_rate>200</update_rate>
          <topic>/{mname}/contact/r{ridx}</topic>
          <contact><collision>{mname}_r{ridx}_col</collision></contact>
        </sensor>
      </link>
      <joint name="{rname}_joint" type="revolute">
        <child>{rname}</child>
        <parent>X3/base_link</parent>
        <axis>
          <xyz>0 0 1</xyz>
          <limit><lower>-1e16</lower><upper>1e16</upper></limit>
        </axis>
      </joint>"""
            )
            motor_plugins.append(
                f"""
      <plugin filename="gz-sim-multicopter-motor-model-system"
              name="gz::sim::systems::MulticopterMotorModel">
        <robotNamespace>{mname}</robotNamespace>
        <jointName>{rname}_joint</jointName>
        <linkName>{rname}</linkName>
        <turningDirection>{rdir}</turningDirection>
        <timeConstantUp>0.0125</timeConstantUp>
        <timeConstantDown>0.025</timeConstantDown>
        <maxRotVelocity>1350.0</maxRotVelocity>
        <motorConstant>8.54858e-06</motorConstant>
        <momentConstant>0.016</momentConstant>
        <commandSubTopic>gazebo/command/motor_speed</commandSubTopic>
        <actuator_number>{ridx}</actuator_number>
        <rotorDragCoefficient>8.06428e-05</rotorDragCoefficient>
        <rollingMomentCoefficient>1e-06</rollingMomentCoefficient>
        <motorSpeedPubTopic>motor_speed/{ridx}</motorSpeedPubTopic>
        <rotorVelocitySlowdownSim>10</rotorVelocitySlowdownSim>
        <motorType>velocity</motorType>
      </plugin>"""
            )

        models_xml.append(
            f"""
    <model name="{mname}">
      <pose>{hx:.4f} {hy:.4f} {hz:.4f} 0 0 0</pose>
      <link name="X3/base_link">
        <inertial>
          <mass>1.5</mass>
          <inertia>
            <ixx>0.0347563</ixx><iyy>0.07</iyy><izz>0.0977</izz>
            <ixy>0</ixy><ixz>0</ixz><iyz>0</iyz>
          </inertia>
        </inertial>
        <collision name="{mname}_body_col">
          <geometry><box><size>0.36 0.36 0.11</size></box></geometry>
        </collision>
        <visual name="{mname}_body_vis">
          <geometry>
            <mesh><scale>1 1 1</scale><uri>file://{mesh_dir}/x3.dae</uri></mesh>
          </geometry>
        </visual>
        <visual name="{mname}_beacon">
          <pose>0 0 0.088 0 0 0</pose>
          <geometry><sphere><radius>0.055</radius></sphere></geometry>
          <material>
            <ambient>{beacon_col}</ambient>
            <diffuse>{beacon_col}</diffuse>
            <emissive>{beacon_em}</emissive>
          </material>
        </visual>
        <sensor name="base_contact" type="contact">
          <always_on>true</always_on>
          <update_rate>200</update_rate>
          <topic>/{mname}/contact/base</topic>
          <contact><collision>{mname}_body_col</collision></contact>
        </sensor>
      </link>{"".join(rotor_blocks)}{"".join(motor_plugins)}
      <plugin filename="libwhisk_drone_plugin.so" name="whisk::WhiskDronePlugin">
        <drone_id>{drone_id}</drone_id>
        <whisk_host>{whisk_host}</whisk_host>
        <whisk_port>{whisk_port}</whisk_port>
        <module_name>{module_name}</module_name>
        <ctrl_hz>{ctrl_hz:.1f}</ctrl_hz>
        <link_name>X3/base_link</link_name>
      </plugin>
    </model>"""
        )

    return f"""<?xml version="1.0" ?>
<sdf version="1.9">
  <world name="whiskdb_x3_drone_swarm">
    <physics name="dart_200hz" type="dart">
      <max_step_size>0.005</max_step_size>
      <real_time_factor>{rtf}</real_time_factor>
      <real_time_update_rate>{rtur}</real_time_update_rate>
    </physics>

    <plugin filename="gz-sim-physics-system" name="gz::sim::systems::Physics"/>
    <plugin filename="gz-sim-scene-broadcaster-system" name="gz::sim::systems::SceneBroadcaster"/>
    <plugin filename="gz-sim-user-commands-system" name="gz::sim::systems::UserCommands"/>
    <plugin filename="gz-sim-contact-system" name="gz::sim::systems::Contact"/>{sensors_system}

    <scene>
      <ambient>0.48 0.50 0.56 1</ambient>
      <background>0.05 0.08 0.14 1</background>
      <shadows>true</shadows>
    </scene>

    <light type="directional" name="sun">
      <cast_shadows>true</cast_shadows>
      <pose>6 -8 18 0 0 0</pose>
      <diffuse>0.95 0.96 1.0 1</diffuse>
      <specular>0.3 0.3 0.35 1</specular>
      <direction>-0.3 0.4 -1</direction>
    </light>

    <model name="ground_plane">
      <static>true</static>
      <link name="link">
        <collision name="ground_col">
          <geometry><plane><normal>0 0 1</normal><size>160 160</size></plane></geometry>
        </collision>
        <visual name="ground_vis">
          <geometry><plane><normal>0 0 1</normal><size>160 160</size></plane></geometry>
          <material>
            <ambient>0.15 0.19 0.27 1</ambient>
            <diffuse>0.18 0.22 0.32 1</diffuse>
          </material>
        </visual>
      </link>
    </model>
{arena_markers}
{camera_block}
{"".join(models_xml)}
  </world>
</sdf>
"""
