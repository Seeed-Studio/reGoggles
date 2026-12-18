#!/usr/bin/env bash
# Build the ROS2 bridge workspace.
set -eo pipefail
# ROS/ament setup scripts read unset variables; enable `-u` after sourcing.
source /opt/ros/jazzy/setup.bash
set -u
cd "$(dirname "$0")"
colcon build --symlink-install "$@"