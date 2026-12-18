#!/usr/bin/env sh
set -eu

cd "$(dirname "$0")"

for diagram in \
  system-architecture \
  call-path \
  capture-lifecycle \
  session-files \
  resource-ownership \
  media-pipeline \
  hardware-ownership \
  overlay-build \
  platform-layers \
  connection-paths \
  camera-pipeline \
  audio-pipeline \
  imu-pipeline \
  tof-pipeline \
  usb-gadget \
  ota-recovery \
  expansion-ports
do
  python3 "$(printf '%s' "$diagram" | tr '-' '_').py"
done
