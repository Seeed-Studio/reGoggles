"""Launch the reGoggles ROS2 bridge.

Usage:
  export REGOGGLES_PW='...'
  ros2 launch regoggles_ros2 regoggles.launch.py

Override parameters in config/regoggles.yaml (per-node sections). The audio
node's auto recorder is enabled by default; disable it when using the
Capture, Record or AudioRecord action, because the device allows only one
capture session at a time:

  ros2 launch regoggles_ros2 regoggles.launch.py audio_auto_record:=false

Put audio into the Capture goal itself (`types: ['video0','audio','imu0']`)
when the session needs sound.
"""
import os

from ament_index_python.packages import get_package_share_directory
from launch import LaunchDescription
from launch.actions import DeclareLaunchArgument
from launch.substitutions import LaunchConfiguration
from launch_ros.actions import Node
from launch_ros.parameter_descriptions import ParameterValue


def generate_launch_description() -> LaunchDescription:
    config = os.path.join(
        get_package_share_directory("regoggles_ros2"), "config", "regoggles.yaml"
    )
    common = {"parameters": [config], "output": "screen"}
    audio_auto_record = LaunchConfiguration("audio_auto_record")
    return LaunchDescription(
        [
            DeclareLaunchArgument(
                "audio_auto_record", default_value="true",
                description="Audio node records and publishes audio by itself; "
                            "set false when using the Capture/Record/AudioRecord "
                            "action (one capture session at a time)"),
            Node(package="regoggles_ros2", executable="imu_node",
                 name="regoggles_imu", **common),
            Node(package="regoggles_ros2", executable="camera_node",
                 name="regoggles_camera", **common),
            Node(package="regoggles_ros2", executable="audio_node",
                 name="regoggles_audio",
                 parameters=[config, {
                     "audio_auto_record": ParameterValue(
                         audio_auto_record, value_type=bool),
                 }],
                 output="screen"),
            Node(package="regoggles_ros2", executable="control_node",
                 name="regoggles_control", **common),
            Node(package="regoggles_ros2", executable="health_node",
                 name="regoggles_health", **common),
        ]
    )