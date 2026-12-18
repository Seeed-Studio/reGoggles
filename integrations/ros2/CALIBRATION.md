# reGoggles AI 眼镜标定指南

这台设备是**只有传感器、没有显示和眼动追踪**的 AI 眼镜。需要标定的只有三样：

1. **相机内参**：焦距、主点、畸变（cam0 每台、cam1 每个模组）。
2. **IMU 噪声模型**：Allan 方差得到的白噪声/随机游走（imu0；imu1 见下方限制）。
3. **相机–IMU 外参和时间偏移**：`T_cam_imu`、`time_shift`，以及它们在
   `base_link` 下的安装位置（TF）。

不需要标定：音频（只有麦克风增益/通道，属于录音参数）、ToF（出厂深度标定）、
显示/眼动（硬件上没有）。

> 标定是**每台设备、每个相机模组单独做**的。机械安装和镜头个体差异会让内参、
> 外参不同，不要把一台的 YAML 直接给另一台用。

## 0. 当前硬件的限制

| 项 | 状态 | 对标定的影响 |
|---|---|---|
| cam0（内置，眼镜右侧） | 0.0.6/0.0.8 正常，1280×720@30 RTSP | 可标定 |
| cam1（外接，左侧） | 0.0.6/0.0.8 驱动正常（当前台架需插回模组） | 可标定；换模组要重标 |
| imu0（镜身，0x6B） | live 约 104–112 Hz，硬件时间戳 | 可用于精确标定 |
| imu1（外接模组，0x6A） | INT1/PD8 不触发，当前是主机侧点读轮询（约 26–48 Hz），时间戳是**读取时刻** | **不要用于 Kalibr/Allan**，等 PD8 硬件修好再标 |

所以现阶段做相机–IMU 标定只用 **cam0 + imu0**。cam1 先做内参和 cam0–cam1
立体外参；等 imu1 修好后再补 cam1–imu1。

标定数据优先用**设备端录制会话**，不要用实时 RTSP 流：录制文件的每一帧/每个
IMU 样本都带同一个 `CLOCK_BOOTTIME` 时基，没有 Wi-Fi 抖动；实时流的时间戳是
PTS + 锚点估算，适合看画面，不适合算外参。设备会话用本工作区的
`tools/session_to_bag.py` 转成 rosbag2 后再喂给标定工具。

## 1. 产物放在哪

建议每个工作区本地保存（这些是单机数据，不要提交到仓库）：

```text
integrations/ros2/config/calib/
├── cam0.yaml              # camera_calibration 输出（内参 + 畸变）
├── cam1.yaml
├── cam0_cam1.yaml         # 可选：双目外参
├── imu0.yaml              # Allan 方差结果（Kalibr imu.yaml 格式）
├── cam0_imu0.yaml         # Kalibr camchain-imucam.yaml（T_cam_imu + time_shift）
└── regoggles.urdf         # base_link / imu / cam 的安装 TF
```

`cam0.yaml` / `cam1.yaml` 通过节点参数加载：

```yaml
regoggles_camera:
  ros__parameters:
    camera_info_url: "file:///home/<user>/.../config/calib/cam0.yaml"
    camera_info_url_cam1: "file:///home/<user>/.../config/calib/cam1.yaml"
```

`imu0.yaml`、`cam0_imu0.yaml` 是给 VIO/SLAM（VINS、ORB-SLAM3、Kalibr 复算）
用的，桥接本身只负责发布原始 IMU/图像，不消费噪声模型。

## 2. 相机内参

### 2.1 标定板

- 棋盘格 **8×6**（内角点），方格边长 **25 mm**，打印后贴在硬板上，保证平整。
- 或 AprilGrid 6×6（`april_6x6.yaml`，tagSize 0.088 m，tagSpacing 0.3），
  内参和后续 Kalibr 可以共用一块板。

### 2.2 采集

相机节点默认只发压缩图；标定要 `image_raw`：

```bash
source /opt/ros/jazzy/setup.bash
source integrations/ros2/install/setup.bash
ros2 run regoggles_ros2 camera_node --ros-args \
  -p camera_ids:="[0]" \
  -p camera_publish_raw:=true \
  -p camera_publish_compressed:=false
```

cam1 把 `camera_ids` 改成 `[1]`。确认：

```bash
ros2 topic hz /regoggles/cam0/image_raw     # 约 30 Hz
```

### 2.3 跑 camera_calibration

安装标定工具（只需要一次）：

```bash
sudo apt install ros-jazzy-camera-calibration
```

```bash
ros2 run camera_calibration cameracalibrator \
  --size 8x6 --square 0.025 \
  --ros-args -r image:=/regoggles/cam0/image_raw -r camera:=/regoggles/cam0
```

在窗口里让棋盘格覆盖画面四角、远近、左右倾斜都出现，直到
`X`、`Y`、`Size`、`Skew` 都变绿；点 **CALIBRATE**，看 `epipolar error`
（重投影误差，正常 < 0.5 px），再点 **SAVE**。输出在
`/tmp/calibrationdata.tar.gz`：

```bash
tar xzf /tmp/calibrationdata.tar.gz ost.yaml
mv ost.yaml integrations/ros2/config/calib/cam0.yaml
```

cam1 重复一遍。外部相机可能是广角/鱼眼：如果标定残差很大、边缘直线明显弯曲，
用 Kalibr 的 `pinhole-equi` 模型重标（`camera_calibration` 是否带鱼眼模型
取决于发行版版本）。

### 2.4 用录好的会话离线标定（可选）

设备录制的 MP4 需要先转成 raw bag（会占磁盘，108 帧 720p 约 300 MB；标定用
几十帧即可，**但不要跳帧**，跳帧不影响内参，只影响和 IMU 的对应）：

```bash
python3 integrations/ros2/tools/session_to_bag.py \
  --session 20261214-070538 \
  --out bags/calib_cam0 \
  --video raw --no-imu --no-audio
```

然后一边播放一边标定：

```bash
ros2 bag play bags/calib_cam0 --topics /regoggles/cam0/image_raw
ros2 run camera_calibration cameracalibrator \
  --size 8x6 --square 0.025 \
  --ros-args -r image:=/regoggles/cam0/image_raw -r camera:=/regoggles/cam0
```

### 2.5 双目（可选）

cam0 在右、cam1 在左。要使用双目深度/立体匹配时：

```bash
ros2 run camera_calibration cameracalibrator \
  --size 8x6 --square 0.025 \
  left:=/regoggles/cam0/image_raw right:=/regoggles/cam1/image_raw
```

两路都要 `camera_publish_raw:=true`，并且用 `camera_ids:="[0,1]"` 同时开流。
得到 `cam0_cam1.yaml` 后，`T_cam1_cam0` 就是两台相机的基线外参。

## 3. IMU 噪声（Allan 方差）

### 3.1 采集静止数据

把眼镜**完全静止**放在桌面（垫软布，避免桌面振动/风扇），录 2–4 小时。
用设备端录制，不要走实时 topic：

```bash
ros2 action send_goal /regoggles/capture \
  regoggles_ros2_interfaces/action/Capture \
  "{types: ['imu0'], duration_s: 7200, segment_s: 600}" --feedback
```

120 Hz、22 B/样本约 2.6 KB/s，2 小时约 19 MB，存储没问题。会话结束后记下
session id（`ros2 topic echo /regoggles/device/health` 或 App/`files.list`）。

### 3.2 转 bag

```bash
python3 integrations/ros2/tools/session_to_bag.py \
  --session <session-id> --out bags/imu0_allan --no-audio --video none
ros2 bag info bags/imu0_allan
```

### 3.3 跑 Allan 方差

推荐 [`allan_variance_ros`](https://github.com/ori-drs/allan_variance_ros)：

```bash
# 首次：建工作区并编译
mkdir -p ~/allan_ws/src && cd ~/allan_ws/src
git clone https://github.com/ori-drs/allan_variance_ros.git
cd ~/allan_ws && colcon build && source install/setup.bash

# config：imu_topic 必须是 /regoggles/imu0/data_raw，imu_rate 120
cat > allan.yaml <<'EOF'
imu_topic: "/regoggles/imu0/data_raw"
imu_rate: 120
measure_rate: 120
sequence_time: 7200
EOF

ros2 run allan_variance_ros allan_variance bags/imu0_allan allan.yaml
ros2 run allan_variance_ros analysis.py --data allan_variance.csv
```

也可以用 `imu_utils`（ROS1 工具，需要 ros1_bridge 或离线 CSV）。得到四个量：

| 参数 | 含义 | 典型用途 |
|---|---|---|
| `gyr_n` | 陀螺白噪声密度 | VIO 噪声模型 |
| `gyr_w` | 陀螺随机游走 | 零偏随机游走 |
| `acc_n` | 加速度白噪声密度 | VIO |
| `acc_w` | 加速度随机游走 | VIO |

写成 Kalibr 的 `imu.yaml`（`kalibr_calibrate_imu_camera` 需要）：

```yaml
# imu0.yaml
rostopic: /regoggles/imu0/data_raw
update_rate: 120.0
accelerometer_noise_density:  <acc_n>
accelerometer_random_walk:    <acc_w>
gyroscope_noise_density:      <gyr_n>
gyroscope_random_walk:        <gyr_w>
```

检查：静止时加速度模长应约 **9.8 m/s²**（重力），陀螺零偏在零附近缓慢漂移。
如果模长偏差超过几个百分点，先查 IMU 量程/坐标轴，不要继续做外参。

## 4. 相机–IMU 外参与时间偏移（Kalibr）

### 4.1 采集

用 AprilGrid（Kalibr 官方 `april_6x6.yaml`），同时录视频和 IMU：

```bash
ros2 action send_goal /regoggles/capture \
  regoggles_ros2_interfaces/action/Capture \
  "{types: ['video0', 'imu0'], duration_s: 90, segment_s: 30}" --feedback
```

动作要**慢而全**：绕三个轴各转一遍、前后左右平移、让标定板始终在画面里且
不要运动模糊。90 秒、30 fps、720p 的 raw bag 约 **6–7 GB**，先确认磁盘。
如果空间紧张，把相机帧率降到 15（启动相机节点时 `-p camera_fps:=15`），
Kalibr 用 15 Hz 图像 + 120 Hz IMU 仍然足够。

> imu1 现在是轮询时间戳，**不要**把 `imu1` 放进这次采集；只录 `video0` +
> `imu0`。

### 4.2 转 bag（raw 图像）

```bash
python3 integrations/ros2/tools/session_to_bag.py \
  --session <session-id> --out bags/cam0_imu0 \
  --video raw --no-audio
```

音频不需要，`--no-audio` 省时间。IMU 时间戳来自 `.rgimu` 每一行，视频时间戳
来自 `.timing` 首帧 + MP4 PTS，已经是同一 `CLOCK_BOOTTIME` 时基。

### 4.3 内参（Kalibr 复算，可选）

如果已经有 `cam0.yaml`，可以跳过；想让 Kalibr 一起优化内参：

```bash
kalibr_calibrate_cameras \
  --bag bags/cam0_imu0 \
  --topics /regoggles/cam0/image_raw \
  --models pinhole-radtan \
  --target april_6x6.yaml
```

得到 `camchain.yaml`。如果相机是卷帘快门（这台是普通 CMOS，按卷帘处理），
`pinhole-radtan` 仍可用，但运动要慢；广角模组用 `pinhole-equi`。

### 4.4 相机–IMU

```bash
kalibr_calibrate_imu_camera \
  --bag bags/cam0_imu0 \
  --cam camchain.yaml \
  --imu imu0.yaml \
  --target april_6x6.yaml \
  --time-calibration
```

`--time-calibration` 会估计 `time_shift_cam_imu`。输出
`camchain-imucam.yaml` 里有：

- `T_cam_imu`：IMU 到相机的 4×4 变换（Kalibr 约定）；
- `time_shift_cam_imu`：相机时间戳相对 IMU 的偏移（秒），应小于约 20 ms。
  如果是几十毫秒以上，先检查设备时间锚点/录制时基，而不是直接接受。

把文件保存为 `config/calib/cam0_imu0.yaml`。

### 4.5 验证

- Kalibr 的残差图：重投影误差 < 1 px，IMU 残差没有明显系统性漂移。
- 用标定结果把 IMU 轨迹和相机画面对一遍（RViz 看 `T_cam_imu` 的坐标轴是否
  和画面方向一致）。
- 同一段数据跑两次，`T_cam_imu` 的平移应稳定在毫米级、旋转在 0.1° 量级。

## 5. TF / 安装外参

节点目前只填 `frame_id`，不发布 TF。要让机器人端统一坐标，建议这棵树：

```text
base_link                       # 眼镜几何中心（两镜头中点），x 前 y 左 z 上
├── regoggles_imu0_link         # 镜身 IMU（0x6B）
├── regoggles_imu1_link         # 外接模组 IMU（0x6A）
├── regoggles_cam0_optical_frame # 内置右相机，光学系 z 前 x 右 y 下
└── regoggles_cam1_optical_frame # 外接左相机
```

- `base_link → imu0`：按结构图量安装位置和朝向（IMU 芯片丝印方向）。
- `imu0 → cam0`：直接把 Kalibr 的 `T_cam_imu` 填进去（注意 Kalibr 的
  `T_cam_imu` 方向是 IMU→相机，ROS `static_transform_publisher` 的
  `parent child` 要对应）。
- `base_link → cam1`、`base_link → imu1`：结构图 + 需要时单独标定。
- 相机 frame 必须遵守 ROS 光学系：**z 向前、x 向右、y 向下**；不要直接把
  机械系当光学系用。

示例（数值是占位，按结构图/标定替换）：

```bash
ros2 run tf2_ros static_transform_publisher \
  --x 0 --y 0 --z 0 --roll 0 --pitch 0 --yaw 0 \
  base_link regoggles_imu0_link

ros2 run tf2_ros static_transform_publisher \
  --x 0.02 --y -0.03 --z 0.01 \
  --qx 0 --qy 0 --qz 0 --qw 1 \
  regoggles_imu0_link regoggles_cam0_optical_frame
```

也可以写 URDF，用 `robot_state_publisher` 统一发布。检查：

```bash
ros2 run tf2_tools view_frames
ros2 run tf2_ros tf2_echo base_link regoggles_cam0_optical_frame
```

## 6. 标定后的接入顺序

1. 内参 YAML → `camera_info_url` / `camera_info_url_cam1`，重启相机节点，
   `ros2 topic echo /regoggles/cam0/camera_info --once` 看 `k`、`d` 是否非占位。
2. `imu0.yaml`、`cam0_imu0.yaml` 交给 VIO/SLAM（本桥接不消费）。
3. TF 由 `static_transform_publisher` 或 URDF 发布。
4. 用一段真实运动数据回放，确认图像、IMU、TF 三者方向和尺度一致。

## 7. 常见问题

- **imu0 有约每 10 秒一次的丢样（ring-overflow）**：Allan 方差对丢样不敏感，
  但 Kalibr 会看到时间空洞；如果残差大，先把 `imu_odr` 降到 60 或扩大设备
  缓冲再录。
- **imu1 不能用于标定**：PD8/INT1 不触发，当前时间戳是主机读取时刻，不是
  硬件采样时刻。等硬件修好后再补 `imu1` 的 Allan 和外参。
- **cam1 换模组后**：内参、cam0–cam1 外参、cam1 的 TF 都要重标。
- **只用实时流标定内参可以，标外参不行**：实时图像时间戳是 PTS + 锚点估算，
  和 IMU 的抖动不在一个量级；外参一定用设备录制会话转出来的 bag。