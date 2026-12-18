#!/usr/bin/env bash
# Run the bridge. Set REGOGGLES_PW or ~/.regoggles_pw first.
set -eo pipefail
# ROS/ament setup scripts read unset variables; enable `-u` after sourcing.
source /opt/ros/jazzy/setup.bash
cd "$(dirname "$0")"
source install/setup.bash
set -u
exec ros2 launch regoggles_ros2 regoggles.launch.py "$@"