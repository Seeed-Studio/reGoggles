# SAMD21 固件（预编译，2026-10-22）

## 推荐：烧这一个文件

| 文件 | 烧到 | 大小 | sha256 |
|---|---|---|---|
| **`samd21-combined-0x0000.bin`** | **0x0000** | 42,224 B | `2df06323…5f28` |

它已经包含 bootloader 和应用程序，各在最终地址：

```
0x0000  bootloader  (15,932 B)
0x3E3C  ── 0xFF 填充 ──
0x6000  应用程序     (17,648 B，槽 A)
0xA4F0  ← 文件结束
```

**一条命令就够**（把 `.bin` 和 `flash.jlink` 放同一文件夹，在该文件夹打开 cmd）：

```cmd
"C:\Program Files\SEGGER\JLink_V940\JLink.exe" -CommanderScript flash.jlink
```

成功标志：`O.K.` ×1 + `Script processing completed.`

## 分开烧（需要单独更新某一半时）

| 文件 | 地址 | 说明 |
|---|---|---|
| `samd21-bootloader-0x0000.bin` | `0x0000` | 与 `flash-all.jlink` 配套 |
| `samd21-app-slotA-0x6000.bin` | `0x6000` | 与 `flash-app-a.jlink` 配套，只更新应用 |
| `samd21-app-slotB-0x20000.bin` | `0x20000` | 槽 B 专用，**不可与槽 A 镜像混用** |

> 槽 A / 槽 B 的镜像不是同一个文件：代码位置相关，A 的复位向量指向 0x6000 段，
> B 指向 0x20000 段。拿 A 烧 B 会被 bootloader 拒绝并回退（已实测）。

`flash-all.jlink` = erase + bootloader + 槽 A 应用，等价于合并镜像的效果，
只是分两条 `loadbin`。

## 烧完之后

从 V881 侧读回验收（`-f` 强制，内核驱动可能已占用）：

```sh
i2cget -f -y 1 0x21 0x00     # → 0x21  身份
i2cget -f -y 1 0x21 0x01     # → 0x20  应用在跑（0x10 = 停在 bootloader）
i2cget -f -y 1 0x21 0x06     # → FW_STATE
i2cget -f -y 1 0x21 0x12     # → 0xff  GPIO 安全态
```

## 接线与供电

调试口：`SWDIO=PA30`、`SWCLK=PA31`、`RESET`、`3V3`（参考）、`GND`。
目标板必须上电 —— SAMD21 由 V881 主板供电，主板不亮时 J-Link 连不上。

## 已知限制

- `erase` 会清掉已保存的 I2C 地址与上电配置（回到出厂：地址 0x21、安全态）。
  已有配置的板子只用 `flash-app-a.jlink`。
- 合并镜像只含槽 A 的应用；槽 B 需经 I2C OTA 安装（`tools/samd21_ota.py`），
  或单独烧 `samd21-app-slotB-0x20000.bin`。
- 二进制由 `pio run` 生成，源码在 `mcu/samd21-ioexp/`；请勿手改二进制。