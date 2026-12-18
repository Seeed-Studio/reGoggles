#!/usr/bin/env bash
# Install ROS2 Jazzy and the bridge's system dependencies on Ubuntu 24.04.
# Run this script as root (for example: sudo bash install_ros2_jazzy.sh).
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
  echo "run this script as root: sudo bash $0" >&2
  exit 1
fi

. /etc/os-release
if [ "${VERSION_CODENAME:-}" != "noble" ]; then
  echo "warning: this script targets Ubuntu 24.04 (noble); detected ${VERSION_CODENAME:-unknown}" >&2
fi

apt-get update
apt-get install -y --no-install-recommends \
  ca-certificates curl gnupg lsb-release software-properties-common

add-apt-repository -y universe

install -d -m 0755 /usr/share/keyrings
curl -fsSL https://raw.githubusercontent.com/ros/rosdistro/master/ros.key \
  -o /usr/share/keyrings/ros-archive-keyring.gpg

echo "deb [arch=$(dpkg --print-architecture) signed-by=/usr/share/keyrings/ros-archive-keyring.gpg] http://packages.ros.org/ros2/ubuntu ${VERSION_CODENAME} main" \
  > /etc/apt/sources.list.d/ros2.list

apt-get update
apt-get install -y --no-install-recommends \
  ros-jazzy-ros-base \
  ros-jazzy-rosidl-default-generators \
  ros-jazzy-rosidl-default-runtime \
  ros-jazzy-std-msgs \
  ros-jazzy-std-srvs \
  ros-jazzy-sensor-msgs \
  ros-jazzy-geometry-msgs \
  ros-jazzy-cv-bridge \
  ros-jazzy-image-transport \
  ros-jazzy-audio-common-msgs \
  ros-jazzy-diagnostic-msgs \
  ros-jazzy-tf2-ros \
  ros-jazzy-ros2launch \
  python3-colcon-common-extensions \
  python3-rosdep \
  python3-pytest \
  python3-gi \
  python3-opencv \
  python3-numpy \
  gstreamer1.0-tools \
  gstreamer1.0-plugins-good \
  gstreamer1.0-plugins-bad \
  gstreamer1.0-plugins-ugly \
  gstreamer1.0-libav

# rosdep init is idempotent; update must run as the normal user afterwards.
rosdep init 2>/dev/null || true

echo
echo "ROS2 Jazzy installed."
echo "Next, as your normal user:"
echo "  rosdep update"
echo "  source /opt/ros/jazzy/setup.bash"
echo "  cd <this workspace> && colcon build --symlink-install"