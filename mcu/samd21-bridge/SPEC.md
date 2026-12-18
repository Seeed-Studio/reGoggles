# MODULE2 SAMD21 IO 扩展芯片 — 协议与架构规范

状态: **v2.0 框架落地（2026-10-22）** —— 协议、分区、持久化块与代码骨架已定稿并
编译通过；OTA 写路径已实机验证（2026-10-22 A/B 双向 + 坏镜像回退；2026-12-08 复测，§9）。

本文件与 `include/samd21_proto.h` 是同一份事实的两种表达：**改一处必须改另一处**
（§8）。固件（`src/`）、V881 侧驱动、上位机工具都以此为准。

---

## 1. 系统定位与硬件拓扑（网表实锤，2026-10-21 普查）

```
V881 TWI1 (PA15/PA16, 1.8V 域)
  │  MAIN: U90.47/48 → FPC1: U1.47/48（同铜网络，设计逐跳核对通过）
  │  FPC1: U7.18/19 → 转接板: U50.18/19 → J1.25/26 → MODULE2: J4.25/26
  ▼
R45(0Ω)/R41(0Ω) ── NMOS 电平转换 (Q1/Q2 2SK3018, 栅极=DLOD_M2_1V8)
  ▼
SAMD21 SERCOM3 从机 (PA22=SDA, PA23=SCL, 复用功能 C, 3.3V 域)
```

SAMD21 (ATSAMD21G18A-MU, U7) 向扩展排针（J8/J9，丝印 D0–D17）扩展：

| 功能 | 数量 | 引脚 | 备注 |
|---|---|---|---|
| ADC | 4 | PA04(AIN4) PA05(AIN5) PA06(AIN6) PA07(AIN7) | 12 位, 0–2.0V 量程（INT1V + DIV2）|
| GPIO | 8 | PA16 PA17 PA18 PA19 PA20 PA21 PB22 PB23 | 上电默认输入+内部上拉 |
| PWM | 4 | PA10(TCC1/CC0) PA11(TCC1/CC1) PA12(TCC0/CC2 经 W6) PA14(TC3) | 前三路 ~1kHz, PA14 ~2.9kHz, 8 位占空比 |
| 中断聚合 | 8 | **PA16–PA21 / PB22–PB23 (EIC EXTINT0–7) → PA15 → V881 PH6** | v2.3；任一路所选边沿置挂起位并保持 PA15 低；PA15 需模组接到 PH6/TOF_INTR 网络（EVT2 原理图未引出）|
| 下游 I2C | 2 | **PA08 (SDA) / PA09 (SCL) = D8/D9** | SERCOM2 ALT 主机，3.3 V 域；对应 `i2c-4` |

丝印 D 号与软件通道：D0–D3 = ADC0–3（PA04–PA07），D4–D7 = PWM0–3
（PA10/PA11/PA12/PA14），D8/D9 = 下游 I2C（PA08/PA09），D10–D17 =
GPIO0–7（PA16–PA21/PB22/PB23，GPIO 通道号 = D 号 − 10）。排针编号在模组
版本之间改过，以丝印 D 号和 PA 引脚为准。

调试口：SWDIO=PA30，SWCLK=PA31，RESET，3V3，GND。
时钟: Arduino 核心 48MHz DFLL; PA24/25 (USB) 在本板上不接出。

**总线共存**：同一 I2C 域内另有 camera1/2 (0x10/0x11)、模块 EEPROM (0x50)、
PF8526 VCM (0x58)、ToF (0x29)。ToF 的 I2C 是从相机总线经 R60/R61 串出的**同一根线**，
不是第二路总线。本机地址必须避开这些。

## 2. I2C 事务约定（关键 — 驱动必须遵守）

- 地址: 默认 **7-bit 0x21**，可通过 §5 配置（范围 0x08–0x77）
- 速率: 标准模式 100kHz / 快速模式 400kHz 均可
- **写**: `[reg_ptr] [data0] [data1] ...` — 首字节设寄存器指针，
  后续字节依次写入并指针自增
- **读**: `[reg_ptr]` 写事务（STOP 结束）→ 独立读事务读 N 字节，指针自增

### 2.1 事务形式支持矩阵（v2.0 复核）

| 事务形式 | 结果 | 说明 |
|---|---|---|
| 写[指针,数据] + STOP，再读（两段式）| 可 | **内核驱动推荐**（`i2c_transfer` 两个 msg 天然满足）|
| 写[指针,数据] REP-START 读（combined 带数据）| 可 | v1.4 起正确：onRequest 先排空写阶段残留字节 |
| 空写阶段 + REP-START 读 | 可 | **v1.4 实测 0 秒成功**（此前"会卡"的结论已作废）|
| 纯读（Addr+R，无写阶段）| 可 | `i2cdetect -r` / 无参 `i2cget` 的形态 |
| **单条零长度写（STOP 结束）** | 否 **主机驱动缺陷** | 见 §2.2；与从机无关 |

### 2.2 零长度写为什么失败（归因闭环，2026-10-22）

`i2cdetect -y N` 默认模式按地址分段选探测方式：**0x30–0x37 与 0x50–0x5F 用读，
其余地址用 SMBus quick write（零长度写）**。0x21 落在后者。

主机侧 `twi-sunxi-core.c` 的零长度写路径未特判 `msg->len == 0`：
`set_data_byte(msg->len - 1)` 下溢成 65535，FIFO 为空且 TX_REQ 未使能 → 引擎等不到
完成中断 → `adap.timeout = 3 * HZ` 睡满 3 秒。

实测对照：`i2ctransfer w0@0x50`（对 EEPROM 发零长度写）**同样 3 秒失败**，而 0x50 在
`i2cdetect -y` 里 0 秒通过 —— 因为它落在 0x50–0x5F 段，根本没走快写。
**结论：缺陷与从机无关，只与"是否发零长度写"有关。**

规避：当前内核已应用 `patches/bsp/0021-twi-quick-write-fix.patch`，总线 1
的 `i2cdetect -y` 快写同样可用（2026-12-09 复测 0x21 立即 UU）；未打补丁的
内核仍需 `i2cdetect -y -r 1`。下游 i2c-4 由 samd21-bridge 适配器把
quick / read-byte 探测翻译成寄存器读，不经过这条零长度路径。

## 3. 寄存器映射 v2.1

8 位寄存器; 多字节量（ADC、ID、偏移）小端。未定义地址读 0xFF, 写忽略。

### 3.1 系统区 0x00–0x0F（app 与 bootloader 都实现）

| 地址 | 名称 | 方向 | 说明 |
|---|---|---|---|
| 0x00 | ID | r | 当前 I2C 地址（= 地址，自洽）|
| 0x01 | VERSION | r | 高半字节=主版本（app **0x21 = v2.1**，boot 0x10）|
| 0x02–0x05 | BUILD_ID | r | 构建标识，小端（取 `RG_BUILD_ID` 宏；本仓 platformio.ini 当前设 0x20261208，无宏定义时为 git 短哈希）|
| 0x06 | FW_STATE | r | b0 槽A有效 b1 槽B有效 b2 活动槽=B b3 处于 bootloader |
| 0x07 | BOOT_VERSION | r | bootloader 协议版本 |
| 0x08 | BOOT_COUNT | r | 自上次确认以来的启动次数 |
| 0x0A | CONFIG_ADDR | rw | **暂存**的目标地址（未生效）|
| 0x0B | CONFIG_STATE | r | 0 默认 / 1 已配置 / 2 试用期 |
| 0x0C | CONFIG_CMD | w | 0x01 暂存 0xA5 提交 0x5A 放弃 0xC3 恢复出厂 |
| 0x0D | CONFIG_FLAGS | r | b0 下次启动停在 bootloader b1 试用期 b2 上电配置启用 |

### 3.2 硬件区 0x10–0x3F（仅 app；bootloader 一律回 0xFF）

| 地址 | 名称 | 方向 | 复位值 | 说明 |
|---|---|---|---|---|
| 0x10 | GPIO_DIR | rw | 0x00 | b0..7 = PA16..21,PB22,PB23；1=输出 |
| 0x11 | GPIO_OUT | rw | 0x00 | 输出锁存（写 1 高）|
| 0x12 | GPIO_IN | r | 引脚实际电平 | 与 DIR 无关 |
| 0x09 | EIC_CFG0 | r | — | v2.3 诊断：EIC CONFIG[0] 字节 0（SENSE0-1）|
| 0x0E | EIC_CFG1 | r | — | v2.3 诊断：EIC CONFIG[0] 字节 1（SENSE2-3）|
| 0x0F | EIC_CFG2 | r | — | v2.3 诊断：EIC CONFIG[0] 字节 2（SENSE4-5）|
| 0x17 | EIC_CFG3 | r | — | v2.3 诊断：EIC CONFIG[0] 字节 3（SENSE6-7）|
| 0x1F | EIC_FLAG | r | — | v2.3 诊断：EIC INTFLAG 低 8 位 |
| 0x13 | INTFWD_RISE | rw | 0x00 | 8 位上升沿使能掩码，bit n = GPIO n |
| 0x14 | INTFWD_FALL | rw | 0x00 | 8 位下降沿使能掩码，bit n = GPIO n |
| 0x15 | INTFWD_FIRE | w | — | 写 1 的位手动置起对应源（不依赖边沿）|
| 0x16 | INTFWD_LEVEL | r | — | 8 路源引脚实时电平 |
| 0x24 | INTFWD_CFG | rw | 0x10 | b0 使能聚合；b4 有效电平（0 高 / 1 低，默认低）|
| 0x25 | INTFWD_SRC | rw1c | 0x00 | 8 位挂起源掩码；写 1 清对应位（W1C），最后一位清完 PA15 释放 |
| 0x26–0x29 | INTFWD_CNT | r | 0 | 32 位小端事件总数；写 0x26（任意值）清零 |
| 0x2A | INTFWD_PULSE | rw | 10 | 保留（电平保持模式不使用）|
| 0x18 | BP_ENABLE | w | — | 1=开机应用上电配置 |
| 0x19 | BP_DIR | w | — | 上电配置的方向字节 |
| 0x1A | BP_OUT | w | — | 上电配置的输出字节 |
| 0x1B–0x1E | BP_PWM | w | — | 上电配置的四路占空比 |
| 0x20–0x23 | PWM_DUTY0..3 | rw | 0x00 | 0–255 |
| 0x30–0x37 | ADC0..3 L/H | r | 缓存 | 12 位，后台转换，读永不阻塞 |
| 0x38 | FWD_TGT | w | 0x00 | 下游 7 位目标地址 |
| 0x39 | FWD_WCNT | w | 0x00 | 写阶段字节数 N（≤31；写时清空缓冲）|
| 0x3A | FWD_RCNT | w | 0x00 | 读阶段字节数 M（≤31）|
| 0x3B | FWD_WBUF | w | — | 写数据汇：突发连续写入填充；**写指针停靠 0x3B**（整段突发均入 FIFO），WCNT 写时清空缓冲 |
| 0x3C | FWD_GO | w | — | 0x5A/0x5B = 分离 STOP（正常 5 s / 探测 100 ms）；0x5C/0x5D = combined repeated START（正常 / 探测）。在主循环执行，绝不在从机 ISR 里 |
| 0x3D | FWD_STAT | r | 0x00 | bit0 BUSY / bit1 DONE / bit2 ERR |
| 0x3E | FWD_RESLEN | r | 0x00 | 上次完成后的读回字节数 |
| 0x3F | FWD_RBUF | r | 0xFF | 读 FIFO；**读指针停靠本地址**，突发读连续弹出 |

### 3.3 OTA 区 0x40–0x6F（仅 bootloader；app 对本区读一律 0xFF，仅 0x53 REBOOT_CMD 写由 app 实现）

| 地址 | 名称 | 方向 | 说明 |
|---|---|---|---|
| 0x40 | OTA_STATE | r | 0 空闲 1 擦除 2 写入 3 校验 4 完成 5 错误 |
| 0x41 | OTA_TARGET | rw | 目标槽 0=A 1=B |
| 0x42 | OTA_SLOT_STAT | r | b0 槽A有效 b1 槽B有效 b2 活动槽=B |
| 0x43 | OTA_ERROR | r | 1 无会话 2 槽号非法 3 偏移 4 CRC 5 闪存 6 长度 |
| 0x44–0x47 | OTA_OFFSET | rw | 下一个写入偏移，小端 |
| 0x48–0x4B | OTA_SIZE | rw | 镜像长度，小端 |
| 0x50 | OTA_CMD | w | 1 开始 2 完成校验 3 放弃 4 激活 |
| 0x51 | OTA_DATA | w | 突发写：本寄存器之后的所有字节都是数据 |
| 0x52 | OTA_CRC32 | r | 已接收数据的 CRC32，小端 |
| 0x53 | REBOOT_CMD | w | 0xB0 复位并停在 bootloader；0xB1 复位进 app |
| 0x54–0x57 | OTA_CRC_EXPECT | rw | 期望 CRC32，小端（主机设定，FINALIZE 时比对） |

### 3.4 身份区 0x70–0x7F

| 地址 | 名称 | 方向 | 说明 |
|---|---|---|---|
| 0x70–0x7F | SERIAL | r | 16 字节芯片唯一序列号（SAMD21 UUID：4 字 @0x0080A00C/40/44/48，按地址序、每字小端；出厂固定）|
| 0x80 | HW_REV | r | 硬件版本（自 0x78 迁出以腾出完整 UUID 块；保留读 0xFF）|

## 4. 功能块语义

### 4.1 GPIO

- 复位态: 全部输入 + 内部上拉（约 35kΩ）— 引脚悬空读 1
- 写 DIR 某位为 1 → 该脚立即变输出，锁存为当前 GPIO_OUT 对应位；0 → 回输入+上拉
- GPIO_OUT 只作用于**当前为输出**的脚；输入脚的 OUT 锁存恒为 1（保证上拉而非下拉）
- GPIO_IN 任何时刻可读（输出脚读回自身驱动值）

### 4.2 上电配置（boot profile）

**默认关闭。** 出厂状态下上电即安全态（输入+上拉、PWM 0），由主机重新配置。

启用后（`BP_ENABLE=1` 且 COMMIT），app 在 `setup()` 里、**在 I2C 从机应答之前**应用：
先 DIR 再 OUT，再四路 PWM。这样模块在主机缺席时也能进入既定角色。

启用是**显式产品决策**：它意味着上电瞬间就会驱动负载，不能对未知负载默认打开。

### 4.3 PWM

写 DUTY 即时更新占空比，无需其他使能。DUTY=0 常低，0xFF 常高。DIR 对 PWM 引脚无效。

### 4.4 ADC

后台扫描，每轮循环转换一个通道。读 L/H 都返回最近一次后台转换的缓存值；
**绝不**在读请求里做阻塞转换（会超出主机超时）。

### 4.5 下游 I2C 转发（v2.1，双 GO 协议；2026-12-09 修订事务边界/读序列/扫描探测/组合事务）

SERCOM2 主机（SDA=PA08 (D8)、SCL=PA09 (D9)，ALT 复用）→ 扩展排针下游总线。
**一次寄存器访问 = 一个 GO**：引擎可以把写阶段和读阶段用 repeated START
连成一次总线事务（combined，GO 0x5C/0x5D），也可以分成两次独立事务
（0x5A/0x5B，各自 STOP）。执行永远在主循环（`fwd::service()`），
从机 ISR 只置 armed 标志——上游总线不会被下游事务时钟拉伸。

事务边界与读序列（bench 2026-12-09，BUILD_ID 0x2026120f → 0x20261225）：

- **事务收尾**：分离模式（0x5A/0x5B）每段事务以硬件 STOP 收尾；组合模式
  （0x5C/0x5D）写阶段不 STOP、读阶段的 ADDR 写形成 repeated START，读末字节
  NACK + STOP 收尾。SAMD21 master 在无 CMD=3 时钳住 SCL——缺 STOP 的成功事务
  把总线留在占用态，是历史「SCL 被拉低 / 毛刺 / 从机失步乱 ACK 窗
  （0x60-0x6F、全 ACK、0x08-0x2F 逐会话漂移）」的总根源。
- **读序列 = 官方 core 形态**（Wire::requestFrom）：地址 ACK 后硬件已自动
  收入字节 0——先读 DATA；中间字节 ACKACT=0 + CMD=2 确认已收字节并收入
  下一字节；末字节的 NACK 随 STOP 一起发出（ACKACT=1 后 CMD=3，CMD 写后
  等 SYSOP 同步）。旧形态在读 DATA 之前先发 NACK——健康从机读必 5 s 超时
  （相位 6），无视 NACK 的失步从机则返回错位字节。
- RXNACK 沉降窗：SB/MB 可先于第 9 时钟锁存 ACK 电平置位，裸读漏 NACK——
  有界沉降轮询（8×10 µs）后取终值。

时钟/可靠性要点（bench 2026-12-07/08/09）：

- SERCOM2 时钟使能走 **core SERCOM 类**（initClockNVIC）——手写 CLKCTRL
  写会被 GCLK 写竞态丢弃，后续首个寄存器写挂死 APB 总线并 hard-fault
  （连带杀死 SERCOM3/Wire 从机，TWI1 全死）。
- **事务有界，且探测与正常访问两档时限**：正常访问 5 s
  （`SAMD21_FWD_TXN_TIMEOUT_MS`，GO key 0x5A/0x5C），扫描探测 100 ms
  （`SAMD21_FWD_PROBE_TIMEOUT_MS`，GO key 0x5B/0x5D）。超时映射既有相位码
  （1/3/6），失败且 SCL 仍低则 GPIO bus_clear（9 个 SCL 脉冲，≤10 ms）
  救援——从机拉伸在期限内等它，死总线最多 5 s，永不永久楔死；
  OTA 通道（0xB0 复位服务）随之免疫。**不使能 LOWTOUTEN**：SI115x 类拉伸
  可超 2.5 s 硬件超时（12-07 版曾在 begin() 中使能，已弃）。
- **每个 GO 前硬复位 master 状态机**：SERCOM2 在事务被软件时限截断（或
  从机长时间拉低 SCL）后会停在 BUSSTATE=OWNER；**OWNER 下写
  BUSSTATE=IDLE 被硬件忽略**（J-Link 实测：STATUS=0x24，写 IDLE 后仍
  0x24），只有 `ENABLE=0 → 1 → BUSSTATE=IDLE` 才能清掉。旧版扫描每笔都等
  满时限（124 地址 ≈ 2 分钟）的直接原因就是这个闩锁。现在
  `fwd_master_reset()` 在 service() 的**每个 GO 入口无条件执行**（不再只在
  BUSSTATE≠IDLE 时）：2026-12-09 BMP280 实测，成功 STOP 后 BUSSTATE 读回
  IDLE，下一笔 ADDR 仍会丢（交替成功 / 相位 1 超时）；每笔复位后芯片 ID
  10/10、数据 20/20。复位保留 BAUD/CTRLA.MODE，只清状态机与锁存标志。
- **BUSSTATE 监视器是边沿记账**，总线静止时冻结（曾锁 BUSY 拒绝一切事务，
  J-Link 实测 STATUS=0x30）：单主机设计无仲裁对象——每笔事务前用
  `fwd_master_reset()` 保证 IDLE（不能只写 BUSSTATE：OWNER 下该写被忽略），
  并以**引脚电平**做真实健康检查（任一线低 → 有界恢复；仍低 → 立即报
  相位 8，不再等满时限）。
- INTFLAG（MB/SB/ERROR）为写 1 清除型：每字节前必须清标志，否则旧标志
  导致字节序列错乱。
- **诊断路径**：编译旗标 `RG_FWD_USE_BB` 把下游事务整体切到 GPIO 位拍
  主机（约 50 kHz、拉伸容忍、每笔真 STOP）——与硬件路径二选一，用于隔离
  「模组问题 vs 主机问题」；发布构建默认不启用。

- **扫描探测 = combined 完整寄存器读**：内核把 i2cdetect 的 quick write
  （零长度写）和 read byte（单字节读）都翻译成「写指针 0x00 + repeated
  START 读 1 字节」，用 GO key 0x5D（combined + 100 ms 引擎时限）启动；
  驱动每个地址最多尝试 3 次、以 2 次成功判存在。**引擎侧根因**（成功
  STOP 后下一笔 ADDR 丢失、分离事务形状）已由 0x5D combined + 每笔 GO 前
  硬复位修复；3 取 2 仅作为器件级地址比较器毛刺的兜底。验收口径：
  2026-12-09 在 0x53 上的在位器件上，read 扫描 10/10 正确；quick 扫描
  10 次中 1 次未显示 0x53（重扫即恢复），因此不承诺绝对零漏检。
- 普通 num=2 寄存器读写走 GO key 0x5C（combined repeated START，5 s 时限）；
  单写/单读（num=1）走 0x5A（分离 STOP，5 s）。
- **单次读回上限 31 字节**：SAMD21 从机 `RG_READ_BURST=40`（2 字节
  STAT/RESLEN + 31 字节 fwd 上限）。内核一次 poll 读 2+rlen 字节；旧值 8
  只能带回 6 字节，rlen>6 的尾部是 0xFF 填充。
- 裸 mailbox 的纯地址探测（N=M=0）仍保留，但内核适配器不再发送。
- 板上用 i2c-tools：`i2cdetect -y 4` 与 `i2cdetect -y -r 4` 均可用，
  全扫约 2 s；早期的「必须 -r、全扫 2 分钟」说明已作废。
- 任一阶段 NACK / 总线错 → FWD_STAT=ERR，RESLEN=0（NACK 相位 2/4/5，
  驱动映射 -ENXIO）；读回路径：从 0x3D 一次突发读出 [STAT, RESLEN, 数据...]
  （读指针在 0x3F 停靠）——一次 GO 只需一写一读两个上游事务。
- 内核侧由 samd21-bridge 驱动注册为标准 i2c_adapter（"samd21-bridge-fwd"），
  下游总线上的器件挂成适配器子设备，用各自的原生驱动。
- 实测样机：Grove Sunlight Sensor v2.0（SI1151）@ **0x53**——PART_ID
  0x51 / REV 0x03 / MFR 0x11，FORCE 采样 + 遮光联动（IR 542↔27、可见光
  21↔0，HOSTOUT 高字节在前）全链路验证（2026-12-09）；wiki / RPi 库的
  0x60 在本实板为 NACK。
- 实测样机：Grove Barometer Sensor BMP280 @ **0x77**——CHIP_ID 0x58；
  26 字节标定一次读完；normal mode（0xF4=0x27、0xF5=0xA0）下
  T≈25.6 °C、P≈1006.7 hPa；`i2cdetect -y/-y -r 4` 均只显示 0x77
  （2026-12-09，combined 模式 + 每笔复位）。

### 4.6 中断聚合（v2.3，8 路 EIC → PA15 → V881 PH6）

八个扩展 GPIO（D10–D17）全部是 EIC 边沿源：GPIO0–5 = PA16–PA21 = EXTINT0–5，
GPIO6/7 = PB22/PB23 = EXTINT6/7（PB22/23 在自定义 variant 表里标为
`EXTERNAL_INT_NONE`，但硅片支持 EIC 功能 A；本实现直接配 PMUX/EIC，
绕开 Arduino 表，2026-12-16 实板已验证）。PA15 是聚合输出，经模组电平转换接到
V881 的 **PH6**——与 ToF 的 INTR 是同一根模组侧线（扩展口 2 二选一）。
PH6 两侧都有上拉，空闲为高。

- 每路独立配置 `INTFWD_RISE` / `INTFWD_FALL`；两掩码都为 0 的路不检测。
  EIC 只用一个 NVIC 向量（`EIC_IRQn`），ISR 读 `INTFLAG` 的 8 位。
  **CMSIS 的 SENSE 字段是 4 bit 步长（SENSE0=bit0、SENSE1=bit4、…），
  不是 3 bit**；按 3 bit 写会改到相邻通道（2026-12-16 台架：mask bit3
  改到 channel2、bit7 改到 channel5，出现假中断风暴）。
- 任一路出现所选边沿：ISR 置 `INTFWD_SRC` 对应位、总计数加一、把 PA15
  拉低并**保持**（默认低有效；`CFG.b4=0` 则高有效）。PA15 只在
  `INTFWD_SRC == 0` 时释放，因此 PH6 是真正的电平中断，宿主不会漏事件。
- 宿主读 `INTFWD_SRC` 得到是哪几路触发；处理完后向 0x25 写回读到的位
  （W1C）清除。最后一位清完，PA15 回高。清除前的新边沿会置新的位，
  不会被 W1C 误清。
- V861 父线程对**空源**（SRC=0）或 I2C 读失败有保护：连续 8 次空分发
  就临时关父中断 1 s 再重试。PH6 电平被异常拉低时不会无限重入把用户态
  饿死；模块里已挂起的真实源在重试时仍会送达。
- `INTFWD_FIRE`（0x15）写掩码可手动置源，只在 `CFG.b0=1` 时有效，用于
  台架不接信号源时验证 PA15/PH6 链路；`INTFWD_LEVEL`（0x16）读 8 路
  实时电平，供页面显示。
- 计数是 32 位、只增；I2C 从机与 EIC 同为 NVIC 优先级 0，4 字节突发读
  不会被 EIC 打断（不会撕裂）。
- 聚合使能期间八个脚全部归 EIC 所有：写 `GPIO_DIR` 被忽略（回读 0），
  所有脚保持输入+上拉；关闭后恢复普通 GPIO 输入，宿主可重新设方向。
- 关闭时 PA15 为输入（内部上拉），不驱动 PH6；`INTFWD_SRC` 保留，重新
  使能时若仍有挂起位会立即拉低（宿主可先写 0x25=0xFF 清干净）。
- **V881 侧标准接口**：驱动注册 gpiochip irqchip + irq_domain（2 cell：
  `<line flags>`），`gpio_to_irq()` 取子中断，`irq_set_type()` 选每路边沿；
  PH6 为 `IRQ_TYPE_LEVEL_LOW` 的 threaded parent，父线程读 0x25、W1C 清位、
  `generic_handle_domain_irq()` 分发到对应子中断，见
  `bsp/drivers/misc/samd21-bridge/` 与 DTS。
- **硬件前提**：EVT2 MODULE2 原理图（2026-09-20）上 PA15 只有 U7 引脚号、
  没有网络标签；实际转发需要模组把 PA15 接到 PH6/TOF_INTR 网络（飞线或
  新版本模组），V881 侧 PH6 用的是 1.8 V 域，必须经过模组上的电平转换。

## 5. 配置与恢复策略（brick-proof 设计）

### 5.1 两阶段提交

1. 写 `0x0A` = 目标地址（暂存，不生效）
2. 写 `0x0C` = `0xA5` 提交 → 擦写配置行 → 延时 30 ms → 复位

任何不完整的序列都不会改动 flash。`0xC3` 恢复出厂并复位。

### 5.2 试用期（probation）

提交新地址时置 `CONFIG_FLAGS.b1`。**首次收到任意 I2C 事务即清除**（写一次 flash）。
若 30 秒内从未被寻址，自动回退到 0x21 并复位 —— 地址写错不会让模块失联。

> 该机制只在"改过地址"时产生 1–2 次额外擦写，正常运行不写 flash。

### 5.3 其它保险

| 场景 | 行为 |
|---|---|
| 配置块 CRC 错/空白 | 回落 0x21 + 安全态 |
| 地址越界（<0x08 或 >0x77）| 暂存时拒绝，不落盘 |
| 总线 LOWTOUT/BUSERR | 从机自愈：重新初始化 SERCOM，毫秒级释放 SCL |
| 彻底失联 | SWD（SWDIO=PA30、SWCLK=PA31 + RESET）兜底，不依赖固件 |

## 6. 固件布局与 OTA

### 6.1 分区（256 KB）

| 区域 | 地址 | 大小 | 说明 |
|---|---|---|---|
| Bootloader | `0x00000000` | 24 KB | 校验/跳转/OTA 服务，恒定应答 0x21 |
| 槽 A | `0x00006000` | 104 KB | 应用，**按 0x6000 链接**（`env:app`）|
| 槽 B | `0x00020000` | 104 KB | 应用，**按 0x20000 链接**（`env:app_b`）|

> **每个槽一份独立链接的镜像。** 镜像是位置相关的：链接在 0x6000 的镜像，
> 其复位向量指向槽 A 的代码；把它原样写进槽 B，bootloader 的向量检查会
> 正确拒绝，然后回退到 A。所以 OTA 必须按目标槽选择对应构建产物
> （`link/app.ld` vs `link/app_b.ld`），不能共用一份。

> **发布成一个固件包。** 两个产物由 `tools/mkfw.py` 打成一个文件
> `samd21-fw-<构建号>-dual.bin`：32 字节头部 + 槽 A 镜像 + 槽 B 镜像。头部（小端）：
> 魔数 `"S21D"` u32、格式版本 u16（= 1）、头长 u16（= 32）、构建号 u32、槽 A 镜像的偏移和长度
> u32 × 2、槽 B 同样两个 u32、前 28 字节的 CRC32 u32。眼镜只认固件包：V881 侧的安装器
> （otad `ota.samd21.install`）读头部，按模组当前不用的槽取那一段，校验复位向量后写入。
| 配置行 | `0x0003C000` | 1 KB | 地址 + 上电配置（跨槽共享）|
| 元数据行 | `0x0003C400` | 1 KB | 活动槽/启动计数/槽 CRC |

> 两块持久化数据**必须各占一整行**：FlashStorage 的擦除粒度是 1 KB 行（4×256 B 页），
> 共用一行会互相擦除。

### 6.2 启动流程

```
复位 → bootloader
        ├─ 元数据无效 → 初始化默认值（槽 A，bootlimit 3）
        ├─ 应用请求停留（CONFIG_FLAGS.b0）→ 消费标志 → 清 trial（自检通过）
        │    → 停在 bootloader；5 s 内无 OTA 会话则重新启动活动槽应用
        ├─ self-test trial（rg_meta.reserved≠0）→ 计数；超限回滚到另一槽并清 trial
        ├─ 有升级待确认 → boot_count++；超限则回滚到另一槽并清除升级标志
        ├─ 活动槽可用（元数据已登记，或向量表合法）→ 设置 VTOR → 跳转
        ├─ 活动槽跳不进去 → 回退到另一槽，**并改写 active_slot**
        └─ 两槽都不可用 → 停在 bootloader，恒在 0x21 提供 OTA 服务（可恢复态）
```

**回退必须改写元数据。** 只跳转不记账会有两个后果：每次开机都重试那个坏槽；
以及回退启动的镜像如果照常"确认"，会把升级标志清掉，让 `boot_count` 永远到不了
上限。`JUMP` 目标同时做向量检查（SP 在 SRAM、PC 在目标槽内），不通过就返回。

**只有活动槽的镜像可以确认启动。** app 用运行地址推导自己所在的槽，与
`active_slot` 不一致时不确认。

**自检 trial 由 bootloader 私有持有。** 应用确认只清 UPGRADE/boot_count，
不清 `rg_meta.reserved`（旧应用也原样保留该字节）。ACTIVATE 把 reserved 置 1；
之后每次启动递增，超过 bootlimit 就翻回旧槽。因此“能跑但交不了棒”的镜像
无法靠自己的 confirm 绕过回滚。STAY_BOOT 是自检通过的证据：bootloader 消费
它时清 trial；STAY_BOOT 入口后 5 s 内没有 OTA 会话（BEGIN），bootloader 重新
启动活动槽应用，自检完成后模块回到应用态。

**boot_count 只在"升级待确认"时递增**，正常启动不写 flash（否则一万次擦写会被
开机次数耗尽）。

### 6.3 OTA 流程

```
1. app 写 0x53=0xB0 → 复位 → bootloader 停留
2. 写 0x41 目标槽 → 写 0x50=1(BEGIN)
3. 反复写 0x48 长度 / 0x51 数据突发
4. 写 0x50=2(FINALIZE)：bootloader 计算 CRC32 并与主机值比对，写入元数据
5. 写 0x50=4(ACTIVATE)：切换活动槽，置升级标志 + 自检 trial（reserved=1），复位
6. 新槽启动后由 app 确认（清除升级标志）。**主机必须做交棒自检**：
   - 等新 app 的 VERSION=0x21 且 FW_STATE 的活动槽匹配
   - 写 0x53=0xB0；bootloader VERSION=0x10 出现 = 交棒成功；bootloader 清
     trial，5 s 内没有 OTA 会话就重新启动 app，主机确认 app 返回
   - 没出现 bootloader = 交棒失败：坏 app 只会复位；主机重发 0xB0 驱动启动，
     trial 超过 bootlimit 后 bootloader 自动翻回旧槽；主机读 FW_STATE 确认回滚
7. 自检通过后 otad 才把 install 标记 done；自检失败/已回滚则 install 报错
```

不可恢复的情况只有一种：bootloader 自身损坏。当前**不烧 BOOTPROT**，它仍可被 SWD
重写；量产定型后再熔断锁定（§6.4）。产品交付后 SWD 不可达，因此 §6.2 的启动
验证（登记槽 CRC32 全量校验 + 生产构建禁用收养启发式）保证 OTA 可达域之外的
损伤形状（元数据磨损撕写、登记后槽内容磨损）也全部收敛到"验证过的槽 /
另一槽 / bootloader 常驻等 OTA"三个出口，I2C OTA 即完整恢复通道。

**自检 trial 覆盖“能跑但交不了棒”的镜像**（CRC 自洽、能启动、能确认，但写不进
STAY_BOOT）：自检失败后自动回滚旧槽，不需要 SWD。它不阻止坏镜像被安装——要
阻止任意坏镜像进入，需要发布侧签名/清单校验（当前未实现）。

### 6.4 BOOTPROT 策略与生产构建

**EVT 阶段不锁。** bootloader 仍在演进，熔丝不可逆；不锁时坏 bootloader 可用 SWD 救回。
量产固件定型后统一烧录，届时 bootloader 区变只读。

**生产 bootloader 必须用 `pio run -e boot_prod` 构建**（`RG_BENCH_ADOPTION=0`）：
已登记槽启动前 CRC32 全量校验（~18KB <1ms@48MHz），未登记槽永不执行——bootloader
不运行任何未验证代码。bench 构建（`env:boot`，`RG_BENCH_ADOPTION=1`）保留向量表
收养启发式，SWD 烧录的无登记槽照常启动（台架工作流）；发布镜像禁止使用 bench
bootloader。2026-12-08 实板验证：四种损伤形状（元数据撕写/撕写+槽毁/登记槽磨损/
双槽全毁）在生产固件下全部收敛到三出口并经 OTA 恢复，含 CRC 拦截磨损自动回退
另一槽；bench 收养回归通过（详见 doc/mcu/02 §7.5）。

### 6.5 为什么不用 `FlashStorage(name, T)` 宏

该宏把存储区声明成镜像内的 `const` 数组：配置会**跟着槽走**（A/B 各一份，切槽即丢），
且必须由链接脚本预留页。本项目改用底层 `FlashClass` + **固定绝对地址**，配置在槽外，
OTA 与回滚都不影响它。

## 7. V881 侧驱动（已实现，2026-12-04 实板联调通过）

dts（regoggles board.dts, twi1 下）：

```dts
samd21_ioexp: samd21-bridge@21 {
        compatible = "regoggles,samd21-bridge";
        reg = <0x21>;
};
```

驱动 `bsp/drivers/misc/samd21-bridge/`（i2c client，`CONFIG_SAMD21_BRIDGE=m`，
由 rc.modules 开机自动加载）：

| 接口 | 提供 |
|---|---|
| gpiolib | 8 线 gpiochip（direction/get/set/set_config）|
| pwmchip | 4 通道 |
| IIO | 4 路 ADC（12 位）|
| sysfs | `version` `build_id` `config_state` `boot_count`（寄存器级 OTA 不经 sysfs）|
| i2c adapter | `samd21-bridge-fwd`（VERSION ≥ 0x21 时注册；下游总线）|

OTA 的产品化路径在用户态：`regoggles-otad` 包的 `samd21_ota.c`（2026-12-08 实板验证）
经 `/dev/i2c-1` 以 `I2C_RDWR` 直驱 §6.3 协议，自动写入非活跃槽、校验镜像复位向量、
ACTIVATE 后重绑本驱动刷新缓存。ubus 接口 `ota.samd21.status` / `ota.samd21.install`
（见 `docs/api/objects/ota.md`）。内核驱动本身保持不做多字节 OTA 写。

probe 先读 ID/VERSION 自检：模块不在位则 probe 失败、不注册任何幽灵设备；
模块迟装/热插拔场景有 10 s 有界重试窗口（40 × 250 ms）；识别失败可手动重绑
`echo 1-0021 > /sys/bus/i2c/drivers/samd21-bridge/bind`。

2026-12-04 实板记录：probe 自动绑定（`SAMD21 IO bridge v2.1 build 00c0ffee
at 0x21 + fwd`）、GPIO 方向/输出往返与寄存器核对一致、ADC 四通道端点验证通过
（3.3V/GND 双向注入镜像翻转 + 悬空轮漂移，2026-12-07）、PWM 50% → `PWM_DUTY0 = 0x7F` 精确（引脚复用修复见 §9）、
下游适配器扫描事务完整。

事务一律两段式（§2.1），永不发零长度写。与相机共总线，由内核总线锁串行化。

## 8. 版本规则

- 协议版本 = `VERSION` 寄存器值；app 0x23（v2.3），bootloader 0x10
- 构建号 `RG_BUILD_ID` = 8 位十六进制 BCD `0xYYMMDDNN`（真实日期 + 当日序号，如 `0x26121401` 表示 2026-12-14 第 01 版），单调递增且 `>= 0x20261226`（`otad` 自检门槛）
- 增加寄存器 / 改语义 → 主版本 +1；只改内部实现 → 次版本 +1
- **2026-12-16（owner 决定）：** v2.3 把 0x25 从 STAT 改为 W1C 的 SRC，
  并新增 0x13-0x16 的 8 路掩码/触发/电平，语义与 v2.2 的单源转发不兼容；
  因此按 0x23 发布，`otad` 安装按 0x23 自检，允许从 0x21/0x22 交棒。
- **任何寄存器行为变更必须先改本文件，并同步 `include/samd21_proto.h`**
- 配置块 / 元数据块结构变更 → `RG_CFG_LAYOUT` +1（旧块判为无效并回落默认值）

## 9. 实现状态（2026-12-16 更新）

| 项 | 状态 |
|---|---|
| 协议头 `include/samd21_proto.h` | 定稿 |
| app 骨架（config / nvstore / hal / regs / i2c_slave / i2c_fwd / main）| 编译通过（2026-12-08 重编 18,900 B，BUILD_ID=0x20261208）|
| bootloader（分区决策 / 跳转 / 身份与状态 / OTA 命令帧）| 编译通过（2026-12-08：`boot` 台架版 16,100 B / `boot_prod` 生产版 16,052 B，含登记槽启动前 CRC32 校验与收养门控，见 §6.4）|
| 配置持久化（FlashClass + 两阶段 + 试用期）| 2026-12-04 实板验证：暂存/提交/试用期首事务清除/0xC3 恢复出厂，地址 0x21↔0x22 全程无失联 |
| 上电配置应用（BP_*）| 2026-12-04 实板验证：BP_DIR/OUT/PWM 提交后复位即应用，输入脚 OUT 锁存恒 1 与 §4.1 一致 |
| OTA 写路径（擦/写页、CRC、元数据落盘、回滚）| 已实现并**实机验证**（2026-10-22）：A/B 双向、CRC 校验、坏镜像自动回退、两槽独立链接；2026-12-08 复测：正向双向 + 线上单字节翻转被 FINALIZE 拒绝（err=4）、元数据无损 |
| V881 侧 OTA 安装器（otad `ota.samd21.*`，/dev/i2c-1）| 已实现并实板验证（2026-12-08）：互斥/取消/进度事件/暂存清理/驱动重绑全链路；镜像向量校验在 0xB0 停靠请求之前（错槽镜像被拒不会把模组弹进 bootloader）|
| OTA 压力与断电测试 | **2026-12-08 通过**（PASS=29/FAIL=0，零变砖）：十轮 A/B 交替升级 + 六真中断电窗口（先点火定时 + J-Link 部分写入取证）+ 坏镜像自主回滚 |
| 无 SWD 场景加固（生产 bootloader）| **2026-12-08 实板通过**：`slot_crc_ok()` 登记槽启动前 CRC32 校验 + `boot_prod` 构建禁用收养启发式（`RG_BENCH_ADOPTION=0`，bench 构建保留）；四种损伤形状全收敛三出口、磨损类经 CRC 拦截自动回退另一槽、bench 收养回归通过（§6.4）|
| 序列号 | 已实现：0x70-0x7F 读出芯片 128 位 UUID（出厂固定）|
| HW_REV | 未实现（0x80，按设计读 0xFF，量产项）|
| V881 侧驱动 | 已实现，2026-12-04 实板联调通过（见 §7）|
| SWD 首烧 v2.x（EVT2 模块）| 2026-12-04 完成：erase 全烧 + 合并镜像（bootloader@0x0 + 槽A@0x6000），寄存器验收全过 |
| PWM 引脚复用 | 2026-12-04 逻辑分析仪实测修复：PA10/PA11 须用功能 E（TCC1/WO[0]/WO[1]），F 功能落在 TCC0，原实现致 PWM1 恒低、PWM0 蹭 PWM2 占空比 |
| 中断聚合 | v2.3 已实现：8 路 EIC 掩码、W1C 源、PA15 电平保持、手动触发、实时电平、V881 irqchip/domain 与 threaded PH6。**2026-12-16 实板验证**：8 路逐路空闲无假中断；PA16/EXTINT0、PB22/EXTINT6、PB23/EXTINT7 以 `PA10_PWM` 1 kHz 回环实测约 1960 边沿/秒；`io.irq.fire` / `io.irq.get` 与调试页实板验证；标准 `request_threaded_irq` 消费者 line 7 计数 986，卸载后驱动自动关闭聚合与掩码，无内核告警。PA15 经模组飞线接到 PH6/TOF_INTR（EVT2 原理图未引出）。 |
| ADC 通道映射 | 2026-12-07 修复：变体 A0-A3 原沿用 arduino_zero 映射（PA02/PB08/PB09/PA04），三路指向模块未连接引脚；重映射为 PA04-PA07（AIN4-AIN7 = D0–D3）。端点验证通过：3.3V/GND 双向注入两轮镜像翻转 + 悬空轮中段漂移（三态齐全）。线性区满量程校准仍可选（待注入 1.8V 级已知电压确认 §1 的 0-2.0V/INT1V+DIV2 表述）|
| 上板验证 | v2.1 双镜像在 EVT2 模块运行中（BUILD_ID=20261208，两槽同版本）；OTA 与回退 2026-10-22 实机验证，2026-12-08 经 otad 端到端复测 |

> **迁移注意**：板上现有固件链接在 `0x0` 且没有 bootloader。第一次烧 v2.0 必须先烧
> bootloader（SWD，地址 0），再烧 app（SWD，地址 0x6000）；SWD 直烧 app 也能单独运行
> （VTOR 由运行时基址推导）。
