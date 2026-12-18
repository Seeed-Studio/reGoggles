# samd21-bridge — MODULE2 SAMD21 IO 扩展固件

**协议与架构的唯一权威定义: [SPEC.md](SPEC.md)（先读它，再动代码）。**

## 当前状态（2026-12-16）

- **协议 v2.3，BUILD_ID `0x26121602`（`YYMMDDNN` 规则）**：GPIO / PWM / ADC +
  下游 I2C 转发引擎 + `0x70-0x7F` 芯片 128 位 UUID + **8 路中断聚合**。
- **中断聚合**：8 个扩展 GPIO 都是 EIC 边沿源（PA16–PA21 = EXTINT0–5，
  PB22/PB23 = EXTINT6/7），每路独立上升/下降掩码；任一路触发就置
  `INTFWD_SRC` 挂起位并把 PA15 拉低保持，经模组电平转换送到 V881 的
  PH6。宿主读源掩码判断是哪一路，W1C 清完后 PA15 回高（寄存器
  0x13-0x16、0x24-0x2A，见 SPEC §4.6）。V881 侧驱动提供标准 gpiochip
  irqchip/irq_domain 与 threaded PH6。**硬件前提**：EVT2 MODULE2 原理图上
  PA15 没有网络标签，需要飞线或新版本模组把它接到 PH6/TOF_INTR 网络；
  PB22/PB23 的 EIC 路由已于 2026-12-16 实板验证。
- 应用 A/B 双槽 + bootloader + I2C OTA 已在 EVT2 全链路验证。
- **下游转发（SERCOM2 → 下游总线，Linux `i2c-4`）**：`i2cdetect -y 4` 与
  `i2cdetect -y -r 4` 全扫约 2 秒、只看到 0x53；普通寄存器读写与
  SI1151 FORCE 采样（IR / 可见光）均验证通过。
- 已知硬件特性：SI1151 地址比较器偶发毛刺（驱动用 3 取 2 过滤）；
  从机长拉伸/事务截断后 SERCOM2 会停 OWNER（引擎用硬复位处理）。
  机制与证据见 SPEC §4.5。

## 结构

```
mcu/samd21-bridge/
├── SPEC.md                  协议规范（唯一权威 — 改协议先改这里）
├── include/
│   ├── samd21_proto.h       ★ 协议唯一代码来源（app 与 bootloader 共用）
│   └── nvstore.h            持久化块读写接口
├── src/                     应用固件（app / app_b 各自链接，可放 A/B 槽）
│   ├── main.cpp             仅 setup/loop 编排
│   ├── config.cpp           配置两阶段提交、试用期、复位调度
│   ├── regs.cpp             寄存器分发
│   ├── hal.cpp              GPIO / PWM / ADC 寄存器层
│   ├── i2c_slave.cpp        Wire 从机（SERCOM3）、总线自愈
│   ├── i2c_fwd.cpp          SERCOM2 下游主机 + 双 GO 转发引擎
│   └── boot_main.cpp        bootloader（env:boot 编译，链接 0x0000）
├── lib/nvstore/             FlashClass 封装（固定绝对地址）
├── lib/FlashStorage/        vendored 库（LGPL-2.1, Arduino LLC）
├── link/{app,app_b,boot}.ld 三份链接脚本（0x6000 / 0x20000 / 0x0000）
├── boards/rego_m2mod.json   自定义板子定义（SAMD21G18A, arduino_zero 变体）
├── tools/                   OTA / 压力测试 / 坏镜像工具
├── prebuilt/                J-Link 烧录脚本
└── platformio.ini           env：app / app_b / boot
```

## 构建

```sh
cd mcu/samd21-bridge
pio run -e app     # 应用，链接 0x6000（槽 A）  → .pio/build/app/firmware.bin
pio run -e app_b   # 应用，链接 0x20000（槽 B） → .pio/build/app_b/firmware.bin
pio run -e boot    # bootloader，链接 0x0        → .pio/build/boot/firmware.bin
pio run            # 全部编译

# 两个槽的应用打成一个固件包（眼镜只认这一个文件）
python3 tools/mkfw.py --build 0x26121606 \
    --a .pio/build/app/firmware.bin --b .pio/build/app_b/firmware.bin
#   → samd21-fw-26121606-dual.bin（构建号就是 platformio.ini 里的 RG_BUILD_ID）
```

> 槽 A 和槽 B 必须用**各自链接**的镜像：位置相关的代码拷到另一个槽，复位向量
> 仍指向原槽，bootloader 会拒绝并回退（SPEC §6.1）。所以固件包里两份都带着，
> 安装器按不用的那个槽取对应的一份，并在动手前校验复位向量，不对就拒绝且不影响当前活动槽。

首次构建需要代理（PlatformIO 拉包）：`export http_proxy=http://<proxy-host>:<port>`
（包已缓存后不需要）。

> 若 `~/.platformio` 不可写（沙箱/权限），把 core 目录指到工作区：
> `PLATFORMIO_CORE_DIR=<repo>/.pio-core`，并在该目录软链 `packages`/`platforms`。

## 烧录（调试口：SWDIO=PA30, SWCLK=PA31, RESET, 3V3, GND）

v2.0 起有三个镜像，**顺序不能反**：

```sh
# 1) bootloader → 地址 0x0
JLinkExe -device ATSAMD21G18A -if SWD -speed 1000 -autoconnect 1 \
  -CommanderScript <(echo 'loadfile .pio/build/boot/firmware.elf'; echo r; echo g; echo qc)

# 2) 应用 → 地址 0x6000（槽 A）
JLinkExe -device ATSAMD21G18A -if SWD -speed 1000 -autoconnect 1 \
  -CommanderScript <(echo 'loadfile .pio/build/app/firmware.elf'; echo r; echo g; echo qc)
```

应用单独 SWD 直烧也能运行（VTOR 由运行时基址推导），但没有 bootloader 就没有
回滚能力。槽 B 的直烧镜像用 `app_b` 的 ELF（链接 0x20000）。

## I2C 在线升级（OTA）

产品路径（推荐，走板上 otad，支持 A/B 翻转与回滚）：

```sh
adb push samd21-fw-26121606-dual.bin /mnt/UDISK/
adb shell "ubus call regoggles.ota ota.samd21.install \
  '{\"path\":\"/mnt/UDISK/samd21-fw-26121606-dual.bin\"}'"
adb shell "ubus call regoggles.ota ota.samd21.status"
```

完整流程与验收见 `doc/mcu/YANDI/01-I2C-OTA-使用手册.md`。

台架协议级工具（走 `/dev/i2c-1`）：

```sh
python3 tools/samd21_ota.py <image.bin> <slot: 0=A, 1=B>
```

台架工具要的是单个槽的镜像，必须与目标槽匹配（`app` 给 0，`app_b` 给 1）；产品路径（otad）只认固件包。流程：app 写 `0x53=0xB0` 交棒 →
bootloader 在 0x21 提供 OTA 服务 → 分片写入（128 B/帧，Wire 接收缓冲 256 B）→
`FINALIZE` 校验 CRC32 → `ACTIVATE` 切槽复位。任何一步失败都不影响当前活动槽。

- **ACTIVATE 后的交棒自检**：bootloader 把自检 trial 记在 `rg_meta.reserved`；
  otad 在新应用起来后写 `0x53=0xB0`，bootloader 接管即清 trial，并在 5 s 内
  没有 OTA 会话时重新启动应用。交棒失败时重发 0xB0 驱动启动，trial 超过
  bootlimit 后 bootloader 自动回滚旧槽。应用自己的 boot confirm 不能清 trial，
  所以“能跑但交不了棒”的镜像会被回滚，而不是把 OTA 通道永久锁死。

## 下游 I2C 转发（i2c-4）

- 内核驱动 `samd21-bridge` 把 FWD 邮箱注册成标准 i2c_adapter
  `samd21-bridge-fwd`；下游总线上的器件直接挂在该适配器下。
- **两种事务形状**：寄存器读写（num=2）用 combined（GO `0x5C`，写阶段后
  repeated START 接读阶段，读末 NACK+STOP）；单写/单读用分离 STOP
  （GO `0x5A`）。每段事务都必须以 STOP 收尾，缺 STOP 会在成功事务后钳住
  SCL，是历史大量失步症状的总根源。
- **每个 GO 前硬复位 SERCOM2**（`fwd_master_reset()`：ENABLE 0→1 →
  BUSSTATE=IDLE）。成功 STOP 后 BUSSTATE 读回 IDLE 并不代表下一笔 ADDR
  一定能发出（BMP280 实测会交替丢地址）；每笔复位后芯片 ID 10/10。
- **探测与正常访问两档时限**：正常 5 s；`i2cdetect` 探测用 GO key `0x5B/0x5D`
  的 100 ms 短时限。OWNER 下写 BUSSTATE=IDLE 无效，只有 ENABLE 0→1 能清。
- 适配器把 SMBus QUICK 与 READ_BYTE 翻译成「写指针 0x00 + repeated START
  读 1 字节」，并按 3 取 2 判定地址存在，作为器件级地址比较器毛刺的兜底。
  引擎侧根因（事务形状、成功 STOP 后下一笔 ADDR 丢失）已由 combined +
  每笔 GO 前硬复位修复；验收中 quick 扫描仍出现过 1/10 次未显示 0x53
  （read 10/10，重扫即恢复），不承诺绝对零漏检。
- **单次读回上限 31 字节**：SAMD21 从机 `RG_READ_BURST=40`（2 字节
  STAT/RESLEN + 31 字节数据）；旧值 8 只能带回 6 字节，尾部是 0xFF。
- 快速验证：
  ```sh
  i2cdetect -y 4                          # 约 2 s，只应出现实际在位的器件
  i2ctransfer -f -y 4 w1@0x77 0xD0 r1     # BMP280 CHIP_ID → 0x58
  i2ctransfer -f -y 4 w1@0x77 0x88 r26    # BMP280 26 字节标定一次读完
  i2ctransfer -f -y 4 w1@0x53 0x00 r1     # SI1151 PART_ID → 0x51（如已装）
  ```
- 实测：Grove Barometer Sensor BMP280 @0x77 在 normal mode
  （0xF4=0x27、0xF5=0xA0）下 T≈25.6 °C、P≈1006.7 hPa；连续 20 次数据读
  全部有效；`i2cdetect -y/-y -r 4` 均只显示 0x77。

SI1151 的 FORCE 采样需要先通过参数空间配置通道（复位后裸 FORCE 可能读回全零）；
完整命令、参数号和光照判据见 `doc/mcu/YANDI/04 §7.3`，协议细节见 SPEC §4.5。

## 关键实现事实（为什么是这样）

- **Wire 从机模式**（不是手写 SERCOM）: `Wire.begin(addr)` 即从机；该变体的 Wire =
  SERCOM3，正好是 MODULE2 的 TWI1 引脚
- **SERCOM SLOW 时钟必须补**: Wire 的 initClockNVIC 只开 CORE 不开 SLOW，从机地址
  检测需要 SLOW — 不补则 AMATCH 永不触发（板上实证）
- **GCLK 连写陷阱**: 连续 CLKCTRL 写必须等 GCLK SYNCBUSY，否则静默丢弃
- **GPIO 的 OUT 锁存双重职责**: 输出值 + 上拉方向，输入脚必须强制 OUT=1
- **ADC 不能在读请求里转换**: 会超出主机超时（v1.3 修复）
- **flash 擦除粒度是 1 KB 行**: 配置行与元数据行必须分开（02 页 ≠ 1 行）
- **`FlashStorage(name, T)` 宏不可用**: 它把存储区编进镜像、跟着槽走；必须用
  `FlashClass` + 固定绝对地址（SPEC §6.5）
- **SERCOM2 状态机必须显式复位**: 事务被时限截断后停在 OWNER，写 BUSSTATE=IDLE
  被忽略；恢复顺序是 ENABLE=0 → 1 → BUSSTATE=IDLE（SPEC §4.5）
- **零长度写只在裸 TWI 驱动上会卡**: 内核已由 `patches/bsp/0021-twi-quick-write-fix.patch`
  修复；下游 i2c-4 适配器自行翻译探测形状，两种 `i2cdetect` 模式都可直接使用
