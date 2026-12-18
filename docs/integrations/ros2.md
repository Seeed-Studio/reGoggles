# ROS 2

The workspace under `integrations/ros2/` is a host-side ROS 2 Jazzy bridge.
All ROS nodes run on a PC or edge computer; the glasses remain the sensor and
control device.

## Status

The bridge is a **preview** integration in 0.1.0. Topic, service, and action
paths work on the bench, but the following are still open and validation is
ongoing (see [Roadmap](/project/roadmap)):

- static TF tree (`base_link → imu0/1 → cam0/1`) is not published yet;
- camera intrinsics and IMU calibration files are not generated yet, so
  `CameraInfo` uses placeholder values;
- the external module IMU (`imu1`) interrupt path does not trigger on the
  current bench hardware and falls back to polled reads;
- dual-camera switching latency, recovery, and long-run soak still need
  validation.

The bridge is not part of the firmware image and does not affect on-device
capture or streaming.

## Requirements

- Ubuntu 24.04 with ROS 2 Jazzy installed under `/opt/ros/jazzy`
- Python 3 and the reGoggles Python SDK
- A network connection to the device over USB NCM or Wi-Fi
- Device credentials in the environment: `REGOGGLES_PW` (or
  `REGOGGLES_TOKEN`, or a password in `~/.regoggles_pw`) set in the shell that
  launches the nodes

The workspace includes `install_ros2_jazzy.sh`, `build.sh`, and `run.sh`. Run
the build and launch scripts from the workspace directory:

```bash
cd integrations/ros2
./build.sh
export REGOGGLES_PW='<device-password>'
./run.sh
```

The launch file starts IMU, camera, audio, control, and health nodes. Device
addresses default to `192.168.9.1`; set `device_host` per node, along with
other topic settings, in `src/regoggles_ros2/config/regoggles.yaml`.

## Interfaces

The bridge covers:

- IMU topics for each available IMU
- camera image and `CameraInfo` topics for the built-in and external cameras
- audio data and audio information
- health diagnostics
- photo capture and stream-control services
- capture, video-record, and audio-record actions

Topic, service, and action names are defined by the ROS 2 interfaces package
in the workspace. Use `ros2 topic list`, `ros2 service list`, and
`ros2 action list` to inspect the active graph.

## Notes

- Camera calibration files and TF frames are separate configuration inputs;
  provide them for your installation if geometric accuracy is required.
- The bridge uses the same device authentication and event model as the
  Python SDK.
- Hardware availability, calibration, and ROS 2 distribution differences
  should be checked in the workspace before deployment.

The bridge uses the same client API as the [Python SDK](/integrations/python-sdk)
and [API](/api/).
