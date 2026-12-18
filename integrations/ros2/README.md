# reGoggles ROS2 桥接工作区

这是 reGoggles 的主机/边缘端 ROS2 Jazzy 桥接。眼镜本身仍然只做传感器服务端，
这里所有代码都跑在 PC 或边缘计算机上。本目录是固件仓库内的一个自包含
colcon 工作区；生成的 `build/`、`install/`、`log/` 由 git 忽略。

已实现的范围：

- IMU：两颗 LSM6DSV IMU -> `sensor_msgs/Imu`
- 相机：内置相机（cam0，眼镜右侧）与外部相机（cam1，左侧，可热插拔）
  -> `sensor_msgs/Image` / `CompressedImage` + `CameraInfo`。默认两路都启用。
- 音频：在设备上录 WAV，再发布为 `audio_common_msgs/AudioDataStamped`
  （不是实时流；设备目前没有实时音频端点）。
- 控制：拍照 Service、起停流 Service、Capture/Record/AudioRecord Action。
- 健康：`diagnostic_msgs/DiagnosticArray`。

## 当前完成情况（2026-12-17，设备 0.0.8）

| 项 | 状态 |
|---|---|
| 相机 | cam0（内置，眼镜右侧）与 cam1（外部，左侧，可热插拔）同时工作；1280×720@30 RTSP(UDP)，各自发布 `image_compressed` + `camera_info` |
| IMU | imu0 live 约 104–112 Hz；imu1 因 PD8/INT1 不触发，3 秒后切点读轮询，负载下约 26–48 Hz |
| 音频 | 录 10 秒 → 下载 WAV → `AudioDataStamped`；`AudioInfo` 为 16 kHz / 4 ch / S16LE |
| 控制 | 拍照、起停流 Service；Capture/Record/AudioRecord Action；拍照返回 2000×1488 JPEG，Capture/Record 返回 SUCCEEDED |
| 健康 | `DiagnosticArray` 覆盖设备、双 IMU、双相机、温度、存储 |
| 登录 | 12 小时会话 token 到期/被拒后自动用密码重登并重试原调用；WebSocket 断开也会重登重连 |
| 离线数据 | `tools/session_to_bag.py` 把设备会话（IMU/MP4/WAV）导出为 rosbag2，topic 与实时桥接一致 |
| 标定 | 标定流程、产物和接入方式见 [CALIBRATION.md](CALIBRATION.md)；标定数据本身尚未生成 |
| 启动 | 5 个节点完整 launch；ROS2 Jazzy；单元测试 21 项通过；`run-gates.sh --staged` PASS |
| 补测 | 0.0.8 上完成流切换压力、流中拍照、Action 取消、相机节点停止/恢复；0.0.6 上的历史补测见下 |
| 设备 | 当前台架 0.0.8（slot A）；`/` 是最终应用控制台，`/debug` 是调试控制台 |

## 待完成与已知问题

### 优先处理

1. **imu1 的 INT1（PD8）不触发**：芯片在位、点读正常，寄存器与 imu0 一致，
   但 PD8 的 IRQ 计数恒为 1、电平恒高；当前用 `sensor.imu.read` 点读轮询
   兜底（约 26–48 Hz，时间戳是读取时刻）。需要查 R674/PD8 连通性，或在
   设备侧做轮询方案；硬件修好后去掉兜底。
2. **TF/静态坐标变换**：节点目前只设置 `frame_id`，没有发布
   `base_link → regoggles_link → imu0/1 → cam0/1` 的 TF。接机器人前需要补
   `tf2_ros` 静态 TF，外参要有安装位/结构图或标定结果。
3. **标定**：`CameraInfo` 目前仍是占位内参（`fx=fy=max(w,h)`，主点居中）；
   相机内参、IMU 噪声、外参和 TF 尚未生成。完整流程见
   [CALIBRATION.md](CALIBRATION.md)，标定文件通过 `camera_info_url` /
   `camera_info_url_cam1` 加载。
4. **0.0.6 的媒体进程问题已在 0.0.8 修复**：0.0.6 上“流中拍照”和“提前停
   视频录制”会让 `media-pipeline` 变僵尸、`camerad` 的 ubus 超时；0.0.8
   已修掉媒体进程收尾崩溃和抓拍/起流卡顿。桥接在 0.0.8 上
   不再默认拒绝流中拍照，取消视频 Action 也恢复正常（见下方 0.0.8 复测）。
   如果在旧镜像上运行，可把 `control_photo_require_idle` 设为 `true`。

### 0.0.8 稳定性复测（2026-12-17）

当前台架已升到 **0.0.8**，0.0.6 上会卡死媒体进程的两个路径都已恢复：

**流控状态与相机节点重启（2026-12-17 修复，分支
`Grant/ros2-stream-state-restart`）**：

- 控制节点改为发布带 `TRANSIENT_LOCAL` 的完整状态表
  `{"states": {"0": true, "1": false}}`（同时保留 `cam`/`start` 字段兼容旧订阅者）。
- 相机节点启动时先同步保留状态再起流：之前被 Service 停掉的相机在节点重启后
  仍然保持停止；全部停流时节点进入 idle，不再因 “no camera present” 退出。
- 停一路时目标集合只保留“在位且 wanted”的相机，不再把不在位的 cam1 当成
  重启目标；此前会出现每 5 秒一次的空重启。
- 台架验证：双路 28.6/29.8 fps；停两路 → 重启相机节点 → 两路均 0 帧、
  `all requested cameras are stopped`；起 cam0 后稳定 29.8 fps；配置
  `camera_ids: [0,2]`（cam2 不在位）停 cam0 后 12 秒内无重复重启。
- 起流前增加 RTSP 就绪探测（OPTIONS + DESCRIBE，最多 3 秒）：设备流已经存在、
  只重建主机管线时，不再先报一次 GStreamer 连接失败再等 1 秒重试。台架单路
  验证：cam0 连测 3 轮，起流后 6 秒收到 128–131 帧；cam1 连测 3 轮，启动阶段
  同样没有 GStreamer 错误。测试时 cam1 设备侧只产出约 15 fps（设备帧计数一致），
  ROS 端约 13–14.5 fps，属当时设备/光照条件，与启动路径无关。

- **流切换压力**：cam0 连续 10 轮 start/stop（间隔 0.5 s）20/20 成功，
  单次耗时中位数 0.77 s、最大 1.82 s；5 轮无间隔 start/stop 10/10 成功；
  重复 start、重复 stop 都返回 `ok=true`。结束后设备 `running=false`、
  `capture=idle`，没有 `camerad` 卡死。
- **相机节点参与切换**：`StreamControl` 发出停止后，相机节点通过内部
  `/regoggles/camera/stream_control`（`std_msgs/String` JSON）收到状态，
  **停止的相机保持停止**（6 秒内 0 帧），不会再被 5 秒看门狗自动拉起；
  start 后第一帧稳定在 **约 2.0 s**（5 轮 1.98–2.02 s）。
- **异常恢复**：绕过 ROS 直接停掉设备流时，相机节点约 **3.4 s** 自动恢复
  （`camera_restart_backoff_s` 默认已从 5.0 降到 1.0）。
- **流中拍照**：连续 5 次拍照都成功，单张 **0.52–0.62 s**，画面最大间隔
  **0.18 s**，流不中断、设备不卡；拍照返回当前流分辨率（1280×720）。
  `control_photo_require_idle` 默认已改为 `false`。
- **Action 取消**：Capture 和 Record 6 秒取消都在 **6.9 s** 返回 CANCELED，
  会话正常关闭、设备保持响应（0.0.6 上分别要 48 s 并卡死 `camerad`）。
- **SDK 兼容**：main 上 REST 错误改为 `RestError`（带 `.http`），桥接已用它
  判断 401/404，token 重登和幂等停流不受影响。

**双路复测（cam1 已插回）**：

- cam0 + cam1 同时出流稳定在 **29.8–29.9 fps**，最大帧间隔 0.05–0.06 s。
- 双路流中拍照：cam0/cam1 各 2 张，单张 0.42–0.63 s，两路最大帧间隔都只有
  **0.05 s**，拍照不影响另一路。
- 双路切换仍是设备侧限制：停掉 cam0 时 cam1 只收到 34 帧/6 s（设备 dual
  媒体进程会重建剩下那路），重新 start 后两路首帧约 **3.8–3.9 s**；两路
  一起 stop/start 能恢复，但 8 秒窗口平均约 17 fps。单路切换仍是约 2.0 s。
- **温度**：连续双路切换/拍照把设备推到 thermal level 2（约 70 °C），设备
  停掉两路并拒绝起流（`the device is too hot`）；停止节点后十几秒回到
  level 0，双路恢复 30 fps。相机节点新增 thermal 暂停 30 秒再重试，避免
  过热时每秒重试继续加热。

**0.0.8 物理热插拔**（cam1 已重新拔插验证）：

- 拔掉 cam1：约 14.3 s 时设备报 `module-removed`，cam1 `present=false`、
  slot 1 `absent`；cam0 继续出流，节点在约 3.5 s 内切到 cam0 单路
  （8554/ch0，中间一次 RTSP 连接失败后 1 s 重试成功）。
- 插回 cam1：约 29.7 s 时 cam1 `present=true`、slot 1 `present_on`；
  节点约 4.2 s 后重建两路管线（8555/ch0+ch1），随后 cam0/cam1 都恢复
  **29.8–29.9 fps**，最大帧间隔 0.05 s，时间戳无回跳。
- cam0 在 cam1 拔插、设备 dual 进程重建的瞬间仍会短暂中断（约 3–4 s）；
  这是设备侧行为，与切换一路重建另一路同源。

仍需：双路切换的设备侧平滑（停一路会重建另一路）、Wi-Fi、1 小时浸泡。

### 已完成补测（2026-12-15，0.0.6 历史记录）

- `StreamControl`：cam0/cam1 单独起停、两路同时起流均正常；URL 分别是
  `rtsp://…:8554/ch0`、`rtsp://…:8555/ch1`，停止后 `running=false`。
- Action 取消：Capture（video0）取消 9.6 s 返回 CANCELED，会话正常 closed；
  AudioRecord 取消 4.6 s 返回 CANCELED；AudioRecord 正常结束 SUCCEEDED
  （6 s、778,284 B）。Record 取消在健康设备上返回 CANCELED 但耗时 47.7 s，
  并把 `camerad` 卡住（上一条）。
- 拍照（0.0.6）：设备空闲时正常（2000×1488 JPEG，约 2.8 s）；流中拍照
  不安全；停流后立即拍照可能先回 `internal error`，桥接会隔 3 s 重试一次。
  0.0.8 上流中拍照已安全，见上一节。
- imu0 `ring-overflow`：240 Hz 跑 60 s 实测 228.7 Hz、丢约 96 样（0.35%）、
  最大间隔 56.5 ms；120 Hz 跑 60 s 实测 115.2 Hz、只丢 1 样、最大间隔
  17.4 ms。节点默认已从 240 改为 120（配置本来就是 120）。
- 相机时间戳：正常流相对主机接收时间约 −9 ms；强制停/起流让相机节点重启
  GStreamer 后没有时间戳回跳，重启后偏移约 −37 ms。修复了重启后 PTS 归零
  导致时间戳回退约 23 s 的问题。
- **cam1 物理热插拔**（2026-12-15，0.0.6）：两路同时出流时拔掉外接模组，设备报
  `module-removed`、cam1 `present=false`、slot 1 `absent`；cam0 与 cam1 共用
  一个媒体流/RTSP 端口，拔掉瞬间 cam0 也会断约 2 秒，随后相机节点按在位
  集合 `[0,1]→[0]` 重启 cam0 单路（8554/ch0）。插回后 slot 1 `present_on`、
  cam1 `present=true`，节点在检测到变化后约 2–3 秒把两路一起恢复
  （8555/ch0、8555/ch1），无需重启节点或设备。恢复后两路约 31 fps，
  时间戳无回跳，相对主机接收偏移约 −6.5 ms。插入过程中可能看到两次
  `camera set changed`（模组上电/注册的中间态），最终稳定为 `[0,1]`。
- 离线多轨：设备录 `video0+imu0+audio` 15 s（3 段 2000×1488、2160 行 IMU、
  MP4 AAC 立体声），`session_to_bag.py` 正确导出 IMU、视频和 **MP4 内音频**
  （153 个 `AudioDataStamped`），时间戳同属会话 anchor 时基。

### 仍需补测 / 需外部条件

- 0.0.8 双路（cam0+cam1）同时切换/拍照已完成，结果见上方 0.0.8 稳定性复测；
  cam1 当前在位。
- Wi-Fi 链路、温度 2 级停流后的恢复、1 小时以上浸泡（需要网络/加热/时间条件）。
- 0.0.6 旧镜像仍建议 `control_photo_require_idle=true`，并在视频取消后检查
  `camerad`。

### 功能缺口

- 实时音频：当前是录音后发布；要 live 需要设备侧新增 `audio.stream.*` 端点。
- IMU 姿态：`orientation_covariance[0] = -1`，没有姿态输出；需要外部滤波或融合。
- ROS2 Humble 兼容性、namespace、与机器人现有 QoS/TF 的对齐尚未确认。
- 相机内参/外参标定文件尚未生成。

## 目录结构

```
integrations/ros2/
├── install_ros2_jazzy.sh          # 只需用 sudo 跑一次
├── build.sh / run.sh
├── CALIBRATION.md                 # 相机/IMU/外参标定流程
├── tools/
│   ├── hw_probe.py                # SDK 硬件探针
│   └── session_to_bag.py          # 设备会话 -> rosbag2
└── src/
    ├── regoggles_ros2_interfaces/ # srv + action 定义
    └── regoggles_ros2/            # rclpy 节点、配置、launch、测试
```

## 1. 安装 ROS2 Jazzy

目标环境与已验证版本：

| 项 | 值 |
|---|---|
| 操作系统 | Ubuntu 24.04 LTS（noble），本机为 24.04.5 |
| ROS2 发行版 | **Jazzy Jalisco**（`ROS_DISTRO=jazzy`） |
| 本机验证的 `ros-jazzy-ros-base` | `0.11.0-1noble.20261105.164630` |
| 本机验证的 `ros-jazzy-rclpy` | `7.1.13-1noble.20261105.084753` |
| 本机验证的 `ros-jazzy-ros2cli` | `0.32.14-1noble.20261105.101733` |
| 安装日期 | 2026-12-14 |

Jazzy 只支持 Ubuntu 24.04（noble）；Ubuntu 22.04 对应的是 Humble，本工作区
没有在 Humble 上验证。其他工程师请用 Ubuntu 24.04 + Jazzy，并尽量使用与上表
相同的版本，避免消息/API 差异。

ROS2 本体通过 apt 装在系统默认位置（`/opt/ros/jazzy`），与本工作区是两回事。
安装脚本会添加 ROS2 官方 apt 源（`packages.ros.org`，noble），并安装：

- `ros-jazzy-ros-base`
- `ros-jazzy-rosidl-default-generators`、`ros-jazzy-rosidl-default-runtime`
- `ros-jazzy-std-msgs`、`std-srvs`、`sensor-msgs`、`geometry-msgs`
- `ros-jazzy-cv-bridge`、`image-transport`、`audio-common-msgs`、`diagnostic-msgs`、`tf2-ros`
- `ros-jazzy-ros2launch`
- `python3-colcon-common-extensions`、`python3-rosdep`、`python3-pytest`
- `python3-gi`、`python3-opencv`、`python3-numpy`
- GStreamer：`gstreamer1.0-tools`、`plugins-good`、`plugins-bad`、`plugins-ugly`、`libav`

安装脚本跑一次即可（需要 sudo）：

```bash
sudo bash integrations/ros2/install_ros2_jazzy.sh
```

然后用普通用户执行：

```bash
rosdep update
source /opt/ros/jazzy/setup.bash
```

## 2. 安装 reGoggles SDK

桥接使用本仓库里的 PC/边缘端 Python SDK（`packages/regoggles`）。本机已经以
可编辑模式安装到用户环境；如果移动了仓库或重装 Python：

```bash
python3 -m pip install --user --break-system-packages -e \
  packages/regoggles
```

## 3. 设备密码（不要写进 YAML）

二选一：

```bash
# a) 环境变量
export REGOGGLES_PW='<设备 root 密码>'

# b) 0600 文件（台架机器推荐）
umask 077
printf '%s\n' '<设备 root 密码>' > ~/.regoggles_pw
export REGOGGLES_PW_FILE="$HOME/.regoggles_pw"
```

桥接也支持通过 `REGOGGLES_TOKEN` 使用 API token；这时不再执行密码登录。

### token 过期与自动重登

设备密码（如 `regoggles`）改完就长期有效，不存在“过期”；会过期的是
`auth.login` 返回的**会话 token**：12 小时有效，按使用滑动续期。网关对未知/
过期 token 的回复是 HTTP 401（`not authenticated`）。

`DeviceClient` 现在处理两件事：

- 拿到 `expires_in` 后，在到期前 5 分钟主动重登；
- 任何调用遇到 401，用 `$REGOGGLES_PW`（或密码文件）重登一次并重试该调用；
  WebSocket 断开后也会重登再重连。

只有 `$REGOGGLES_TOKEN`、没有密码时无法自动重登，错误信息会提示设置
`REGOGGLES_PW`。重登有 5 秒最小间隔，密码错误或设备离线不会形成重试风暴。
第一次登录的 `must_change_password` 是另一件事：它只在出厂密码未改时出现。

## 4. 构建

以下命令假设从仓库根目录 `regoggles/regoggles` 开始。

手动构建：

```bash
source /opt/ros/jazzy/setup.bash
cd integrations/ros2
colcon build --symlink-install
source install/setup.bash
```

也可以直接用脚本。脚本会自己 source ROS、切到工作区目录：

```bash
# 在仓库根目录
integrations/ros2/build.sh

# 或者已经 cd 到工作区
cd integrations/ros2
./build.sh
```

## 5. 运行

以下命令假设从仓库根目录开始；`run.sh` 会自己 source ROS 和
`install/setup.bash`：

```bash
integrations/ros2/run.sh
```

或者已经 cd 到 `integrations/ros2`：

```bash
./run.sh
# 等价于：
# source /opt/ros/jazzy/setup.bash
# source install/setup.bash
# ros2 launch regoggles_ros2 regoggles.launch.py
```

launch 会拉起 `regoggles_imu`、`regoggles_camera`、`regoggles_audio`、
`regoggles_control` 和 `regoggles_health`。参数在
`src/regoggles_ros2/config/regoggles.yaml`，每个节点一个 section。

默认链路是 USB NCM（`device_host: 192.168.9.1`）。走 Wi-Fi 时，把 YAML 里
每个 section 的 `device_host` 都改掉。

## 6. Topic、Service、Action

```text
/regoggles/imu0/data_raw            sensor_msgs/Imu
/regoggles/imu1/data_raw            sensor_msgs/Imu
/regoggles/cam0/image_raw           sensor_msgs/Image        （默认关闭）
/regoggles/cam0/image_compressed    sensor_msgs/CompressedImage
/regoggles/cam0/camera_info         sensor_msgs/CameraInfo
/regoggles/cam1/image_raw           sensor_msgs/Image        （默认关闭）
/regoggles/cam1/image_compressed    sensor_msgs/CompressedImage
/regoggles/cam1/camera_info         sensor_msgs/CameraInfo
/regoggles/audio/raw                audio_common_msgs/AudioDataStamped
/regoggles/audio/info               audio_common_msgs/AudioInfo（transient_local）
/regoggles/device/health            diagnostic_msgs/DiagnosticArray
```

```text
/regoggles/photo/capture            regoggles_ros2_interfaces/srv/CapturePhoto
/regoggles/camera/stream            regoggles_ros2_interfaces/srv/StreamControl
/regoggles/device/info              regoggles_ros2_interfaces/srv/GetDeviceInfo
/regoggles/capture                  regoggles_ros2_interfaces/action/Capture
/regoggles/record                   regoggles_ros2_interfaces/action/Record
/regoggles/audio/record             regoggles_ros2_interfaces/action/AudioRecord
/regoggles/audio/record_once        std_srvs/Trigger（audio_auto_record 为 false 时）
```

快速检查：

```bash
ros2 topic hz /regoggles/imu0/data_raw
ros2 topic hz /regoggles/imu1/data_raw
ros2 topic hz /regoggles/cam0/image_compressed
ros2 topic echo /regoggles/audio/info --once
ros2 run rqt_image_view rqt_image_view

ros2 service call /regoggles/photo/capture \
  regoggles_ros2_interfaces/srv/CapturePhoto "{cam: 0, quality: 85, dir: ''}"

ros2 action send_goal /regoggles/capture \
  regoggles_ros2_interfaces/action/Capture \
  "{types: ['video0','audio','imu0'], duration_s: 10, segment_s: 5}" --feedback
```

## 7. 音频行为

`regoggles_audio` 会录一段音频（`audio_record_s`，默认 10 秒），等会话结束后
下载 `audio.wav`，再按 PCM 分块发布。也就是说音频是“这一段录完之后”才出现，
不是实时流。把 `audio_publish_realtime` 设为 `true` 可以让下载后的分块按实时
节奏发布。

`audio.timing` 每 10 秒才写一个点，短于 10 秒的会话只有第一个点；节点和
离线工具会用采样率把帧号外推成时间戳，不会让整段音频挤在同一个时刻。
`StreamControl` 停止已经停掉的流会返回 `ok=true`（幂等），不再报 not found。

如果要用 `control_node` 的 `Capture`、`Record` 或 `AudioRecord` Action，请把
`audio_auto_record` 设为 `false`；否则自动录音和 Action 会争同一个采集会话（409）。
两种做法：

```bash
# 启动时关掉自动录音（推荐，不改 YAML）
ros2 launch regoggles_ros2 regoggles.launch.py audio_auto_record:=false

# 需要在同一个采集会话里同时录视频/IMU/音频时，把 audio 放进 types
ros2 action send_goal /regoggles/capture \
  regoggles_ros2_interfaces/action/Capture \
  "{types: ['video0','audio','imu0'], duration_s: 30, segment_s: 10}" --feedback
```

设备同一时间只允许一个采集会话；自动录音是“录 10 秒、发布、再录”的循环，
会持续占用这个槽位。Capture Action 被拒时，控制节点现在会在错误里直接提示
关掉 `audio_auto_record` 或把 `audio` 加进 `types`。

## 8. 离线 rosbag2（会话导出）

设备端录制的一个会话是一个目录：`session.json`、`camN-*.mp4` + `.timing`、
`audio.wav` + `audio.timing`、`imuN.rgimu`。`tools/session_to_bag.py` 把它们
转成 rosbag2，topic 与实时桥接一致，时间戳默认用 `session.json` 的 anchor
换算成 Unix epoch（和实时 ROS 同一时钟）；加 `--time-base boottime` 可保留
设备的 `CLOCK_BOOTTIME`。

依赖：PyAV（读 MP4）和 OpenCV（压缩图编码）。Jazzy 已带 OpenCV，PyAV 需要装：

```bash
python3 -m pip install --user --break-system-packages av
```

从设备下载并转换（需要密码，见 §3）：

```bash
source /opt/ros/jazzy/setup.bash
source integrations/ros2/install/setup.bash
python3 integrations/ros2/tools/session_to_bag.py \
  --session 20261214-070538 \
  --out bags/20261214-070538
```

会话已经拷到本机时用 `--session-dir`（可重复，一次转多个）：

```bash
python3 integrations/ros2/tools/session_to_bag.py \
  --session-dir /data/20261214-070538 \
  --out bags/20261214-070538 --video raw
```

常用选项：

| 选项 | 作用 |
|---|---|
| `--video compressed`（默认）/ `raw` / `both` / `none` | 压缩图省空间；标定/算法要 `raw`（720p 约 2.7 MB/帧） |
| `--images-every N` | 每 N 帧取 1 帧，只用于快速预览，标定不要用 |
| `--no-imu` / `--no-audio` | 跳过对应轨道 |
| `--camera-info cam0=/path/cam0.yaml` | 写入 `/camera_info`（否则不写该 topic） |
| `--time-base epoch`（默认）/ `boottime` | 时间戳基准 |
| `--overwrite` | 覆盖已存在的输出目录 |

输出 topic：

```text
/regoggles/imu<N>/data_raw          sensor_msgs/Imu
/regoggles/cam<N>/image_raw         sensor_msgs/Image          （--video raw）
/regoggles/cam<N>/image_compressed  sensor_msgs/CompressedImage（默认）
/regoggles/cam<N>/camera_info       sensor_msgs/CameraInfo     （带 --camera-info）
/regoggles/audio/raw                audio_common_msgs/AudioDataStamped
/regoggles/audio/info               audio_common_msgs/AudioInfo
```

检查：

```bash
ros2 bag info bags/20261214-070538
ros2 bag play bags/20261214-070538
```

`audio_mode: mp4`（音轨在 MP4 里）的会话会从每段 MP4 解码 AAC 后按
`audio.timing` 导出为 16 kHz 立体声 `AudioDataStamped`；独立 `audio.wav`
的会话直接读 WAV。`.rgimu` 尾部损坏块会停在上一好块并打印偏移；已读出的
数据仍可用。注意 `video0` 与 `audio` 同时录制时设备默认就是 `audio_mode:
mp4`，不会生成 `audio.wav`。

## 9. 说明与预期

- `imu1` 在外部相机模组上。模组拔掉时 `imu1` 不在位，`imu0` 继续发布。
  把 `strict_imu` 设为 `true` 会让启动直接失败，而不是降级继续。
- **cam1 是左侧外部相机，可热插拔**。`camera_ids` 默认 `[0, 1]`；两路相机
  由一次 `camera.stream.start {cams:[0,1]}` 启动，媒体进程是同一个，两个
  `ch` 共用一个 RTSP 端口。节点以 `camera.status` 里每路相机的 `url` 为准，
  不要硬编码 8554/8555。未接入时只启动在位的那一路；之后插上会由 5 秒
  在位检查发现并重启媒体流。
- **台架实测（2026-12-14，设备 0.0.5 与 0.0.6）**：当前这台设备的模组 IMU
  （`imu1`，0x6A）点读正常，但 INT1 线（PD8）从不翻转。芯片寄存器与
  `imu0` 一致（`INT1_CTRL=0x03`、`CTRL4=0x02`、`FUNCTIONS_ENABLE=0xC0`），
  PD8 电平恒高，IRQ 计数始终为 1，而 `imu0` 是数百万次。因此它的 live 流
  没有样本。节点在 `imu_fallback_after_s`（默认 3 秒）后检测到这一点，停掉
  该 IMU 的租约，改用 `sensor.imu.read` 点读轮询（`imu_poll_hz`，默认 50；
  实测负载下约 26–48 Hz）发布 `imu1`。时间戳是读取时刻，不是硬件 DRDY
  时间戳；日志和健康 topic 会标明。把 `imu_poll_ids` 设为 `"1"` 可以强制
  从一开始就轮询。这是主机侧兜底，不是 INT1 接线的修复。
- `imu_odr` 默认 **120**（节点与配置一致）。2026-12-15 台架 60 秒实测：
  120 Hz 输出 115.2 Hz、仅丢 1 个样本、最大间隔 17.4 ms；240 Hz 输出
  228.7 Hz、丢约 96 个样本（0.35%）、最大间隔 56.5 ms。设备
  `sensor.sync.lost` 事件有 1 秒限流，日志里的“次数”是事件数，不等于
  丢失样本数；以录制 bag 的时间戳间隔为准。
- 相机 `CameraInfo` 目前是占位值（`fx=fy=max(w,h)`，主点居中），直到通过
  `camera_info_url`（cam0）或 `camera_info_url_cam1`（cam1）提供标定 YAML。
  无论是否标定，topic 都会发布；用于 VIO/SLAM 前请先看日志和诊断。
- 相机实时时间戳用 RTSP PTS 加设备锚点播种的偏移（`camera_time_source: rtsp_pts`）。如果设备的 RTSP 发送端不能保持稳定 PTS，改成 `arrival`，
  并把实时时间戳当作近似值；精确时间走录制会话。设备侧或主机侧重启 RTSP
  管线后 PTS 会从 0 重新计数；相机节点在每次重建管线和检测到 PTS 回跳时
  会清空旧偏移重新播种，避免时间戳回退（2026-12-15 实测重启后无回跳）。
- **流中拍照**：0.0.8 已修好媒体进程，`control_photo_require_idle` 默认
  `false`，相机流活跃时也可以直接拍照（单张约 0.5–0.6 s，画面掉 1–2 帧，
  流不中断）。0.0.6 旧镜像请把该参数设为 `true`，否则可能卡住
  `media-pipeline`/`camerad`；`control_photo_retry_s`（默认 3 秒）负责
  停流后第一次 `internal error` 的重试。
- **提前停止视频 Capture/Record**：0.0.8 上取消路径正常（6 秒取消约
  6.9 s 返回 CANCELED，设备保持响应）；0.0.6 上可能卡住 `camerad`，旧镜像
  建议优先用 `duration_s` 自然结束。音频取消不受影响。
- **流切换协调**：`StreamControl` 成功后会向
  `/regoggles/camera/stream_control` 发布 `{"cam":N,"start":bool}`；相机节点
  据此保持“已停止”状态，不会被看门狗自动拉起，start 后约 2 秒恢复首帧。
  独占使用相机节点时无需额外配置。
- **相机已在 0.0.6 / 0.0.8 上验证**：cam0 与 cam1 都是 1280×720@30
  走 RTSP（UDP），在 ROS 里稳定发布各自的 `image_compressed` 和
  `camera_info`；两路可同时跑。Allwinner 的 RTSP 服务不支持 TCP
  interleaved，所以保持 `camera_rtsp_protocols: udp`。主机侧还有两个必需且
  已实现的细节：`camera.stream.start` 之后先等 RTSP `OPTIONS` 返回 200
  再起 GStreamer（媒体进程需要几秒）；给 `rtspsrc`/RTCP 跑一个 GLib main
  loop（ROS executor 不会驱动它）。另外，在这个镜像上必须先导入 GStreamer
  （`gi`/`Gst`）再导入 OpenCV/cv_bridge，反过来会让 `rclpy.Node` 创建段错误。
- 温度策略 2 级会让设备停掉相机流。camera 节点会记录并重试；
  `regoggles_health` 会报告温度级别。
- 设备的出厂密码门必须先清掉，才能调用登录之外的方法；桥接会明确报错。
  全量烧录后出厂密码是 `regoggles`；第一次登录会返回
  `must_change_password`，必须先调 `auth.password.set` 才能继续。

## 10. 测试

纯 Python 单元测试（不需要 ROS2）：

```bash
cd integrations/ros2/src/regoggles_ros2
PYTHONPATH=. python3 -m pytest -q test
```
