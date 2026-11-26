# Waveshare ESP32-S3-Zero 硬件适配手册

本手册作为 **Waveshare ESP32-S3-Zero 裸板** 的硬件事实源（SSOT），所有引脚定义与电路参数均直接对照微雪官方原理图核实。

> 当前实机验收状态：**待实机验收**（已完成官方原理图核对、4 MB 固件编译验证与 LED 状态机主机单测；WS2812B 实板色序与物理插拔/OTG 供电待首次上板复核）。

---

## 1. 官方文档与原始资料索引

| 资料 | 位置 / 链接 | 用途 |
|---|---|---|
| 官方 Wiki | https://www.waveshare.com/wiki/ESP32-S3-Zero | 产品规格、引脚图、FAQ |
| 官方原理图 PDF（本地归档） | [`docs/reference/ESP32-S3-Zero-Sch.pdf`](reference/ESP32-S3-Zero-Sch.pdf) | **硬件连线最高权威依据** |
| 官方原理图 PDF（源站） | https://files.waveshare.com/wiki/ESP32-S3-Zero/ESP32-S3-Zero-Sch.pdf | 源站下载链接 |
| WS2812B-0807 数据手册 | https://files.waveshare.com/wiki/common/XL-0807RGBC-WS2812B.pdf | 板载 RGB LED 电气与光学参数 |
| `arduino-esp32` Variant 定义 | https://github.com/espressif/arduino-esp32/blob/master/variants/waveshare_esp32_s3_zero/pins_arduino.h | 官方 `GPIO21` / `RGB` 色序参考 |

---

## 2. 硬件固定连接（原理图核实）

### 2.1 主控、存储与电源

| 项目 | 规格 | 原理图依据 |
|---|---|---|
| 主控芯片 | **ESP32-S3FH4R2**（QFN56，Xtensa LX7 双核 240 MHz，512 KB SRAM） | `U2` |
| 片内 Flash | **4 MB Quad NOR Flash**（封装内集成，3.3V） | `ESP32-S3FH4R2` 型号规格；需使用 `partitions_4mb.csv` |
| 片内 PSRAM | **2 MB Quad SPI PSRAM**（封装内集成，3.3V） | 必须配置 `CONFIG_SPIRAM_MODE_QUAD=y`，**严禁**开启 Octal PSRAM |
| 主晶振 | `40 MHz`（`X1`，11 pF 负载电容 `C6/C10`） | `X1 / C6 / C10` |
| 3.3V 稳压 | `U3` (`ME6217C33M5G`) LDO，最大输出 `800 mA` | `U3` |
| 无线天线 | 2.4 GHz 陶瓷天线 `J1`，经匹配网络接 `LNA_IN` | `J1 / IND1 / C2 / C3` |

### 2.2 按键、RGB LED 与接口

| 外设 / 接口 | ESP32-S3 引脚 | 硬件电路与注意事项 |
|---|---|---|
| **`BOOT` 按键 (`K2`)** | `GPIO0` | 外部 `R3 (10 kΩ)` 上拉至 `3V3`，按下接地（低有效）；**唯一可供固件读取的用户按键** |
| **`RESET` 按键 (`K1`)** | `CHIP_PU` | 外部 `R2 (10 kΩ)` 上拉至 `3V3`，纯硬件复位；烧录时可 `按住 BOOT -> 点按 RESET -> 松开 BOOT` 进入下载模式 |
| **WS2812B RGB LED (`U1`)** | `GPIO21` (`DIN`) | `WS2812B-0807`（`XL-0807RGBC-WS2812B`），`DIN` 经 `R1 (1 kΩ)` 上拉至 `3V3`，`VDD = 3V3`，`DOUT` 悬空。官方 `arduino-esp32` 定义色序为 **`RGB`**（可通过 `CONFIG_USBTX_ZERO_LED_COLOR_ORDER` 切换 `RGB` / `GRB`） |
| **USB Type-C (`Type_C1`)** | `GPIO19 (D-)` / `GPIO20 (D+)` | 各串 `22 Ω`（`R7 / R8`）直连原生 USB-OTG，无 USB-UART 桥片。<br>- **`VBUS` 直通排针 `5V (P15 Pin18)` 与 `U3 VIN`**（无防倒灌二极管），作为 USB Host 时可从 `5V/GND` 排针统一注入外部 5V 同时为板子和下游 USB 设备供电。<br>- `CC1/CC2` 各焊死 `5.1 kΩ` 下拉电阻（`R4/R5`，UFP 态）；常规 USB-C 公转 USB-A 母 OTG 转接头可正常工作，纯双头 C-to-C 直连 USB-C 外设可能无法触发供电角色协商 |
| **调试串口 `UART0`** | `GPIO43 (TX)` / `GPIO44 (RX)` | 引出至边缘排针 `P15 Pin1/Pin2`（`TX` 串 `499 Ω` 保护电阻 `R6`），复用现有 `uart_cli`（115200 8N1） |
| **其余引出 GPIO** | 边缘半孔 `GPIO1–13`；背面焊盘 `GPIO14–18`, `GPIO38–42`, `GPIO45` | `GPIO33–37`、`GPIO46–48` 未引出（注：微雪 Wiki 称 GPIO33–37 预留给 Octal PSRAM 为文档简化表述，本芯片实际为 Quad PSRAM） |

---

## 3. 指示灯与按键交互规范（已定稿：方案 A + 单击 + 3s 长按）

### 3.1 按键逻辑（`BOOT / GPIO0`）

与 ESP32-S3-GEEK 保持 100% 一致：

- **单击（50 ms–1200 ms 松手触发）**：循环切换工作模式 `WIFI USB/IP → WIFI HID → BLE HID → WIFI USB/IP`（Wi-Fi 两模式热切换不断网；跨 Wi-Fi ↔ BLE 写入 NVS 后软重启 ~0.8 s）。
- **长按过程提示（> 1.2 s 未满 3.0 s）**：LED 切换为**暖白快闪**，提示正进入长按触发区；提前松手自动取消并恢复原状态。
- **长按 3 秒（≥ 3000 ms）**：
  - Wi-Fi 模式：开启 / 退出 SoftAP Captive Portal 配网热点（实际触发切换时 LED **琥珀黄快闪 3 次**确认；若空 NVS 尚无已存 Wi-Fi 凭证时尝试退出配网，固件保持 SoftAP 并以 **红色快闪 2 次**提示拒绝）；
  - BLE 模式：清除全部 BLE 绑定并重新广播（LED **品红快闪 3 次**确认，可立即松手）。

### 3.2 单颗 RGB LED 状态表（默认最大亮度 `50/255` ≈ 20%）

**正交原则**：颜色 = 模式/大类（与 GEEK LCD Header 配色一致），节奏 = 无线链路 × USB 外设就绪状态。

| 优先级 / 场景 | 颜色 | 灯效节奏 | 含义 |
|---|---|---|---|
| **P1 启动致命错误** | 红色 | 标准摩尔斯 SOS（`··· --- ···`，单元 `120 ms`，总周期 `4.08 s`） | `BOOT_CHECK` 失败停机 |
| **P2 跨栈切模式重启** | 目标模式色 | 常亮（重启前 `250 ms`） | 即将软重启切入目标模式 |
| **P3 按键确认 / 拒绝反馈** | 目标模式色 / 琥珀黄 / 品红 / 红色 | 急闪 2 次（热切模式 / 红色=操作被拒）/ 3 次（SoftAP 切换、清 BLE 绑定） | 操作生效或拒绝提示 |
| **P4 按住 BOOT > 1.2 s** | 暖白色 | 快脉冲（`240 ms` 周期） | 长按预备提示，继续按满 3 s 触发 |
| **P5 USB 插拔瞬态** | 白色 / 橙红 | 白闪 2 次（接入）/ 橙红闪 1 次（拔出） | USB 枚举成功 / 断开即时确认 |
| **P6 SoftAP 配网** | 琥珀黄 | 慢呼吸（待连）/ 常亮（手机已连）/ 快闪（试连目标 Wi-Fi） | 覆盖当前 Wi-Fi 模式色 |
| **P6 Wi-Fi 连网中** | 青色 (`USB/IP`) / 翠绿 (`HID`) | 快闪（`300 ms` 周期） | 扫描或连接 AP 中（无配置回退为红慢闪） |
| **P6 Wi-Fi 已连、等宿主机** | 青色 / 翠绿 | **USB 已插**：慢呼吸（`2.0 s`）<br>**USB 未插**：单次短心跳（`2.0 s`） | 已拿 IP，按节奏一眼区分 USB 是否枚举 |
| **P6 Wi-Fi + 宿主机已连** | 青色 / 翠绿 | **USB 已插**：冷静常亮 + 透传数据微闪（≤8 Hz）<br>**USB 未插**：双闪心跳（`1.5 s`） | 全链路在线 / 链路通但缺 USB 外设 |
| **P6 BLE HID** | 蓝紫色 | 广播待连：同上（慢呼吸 / 单心跳）<br>已连未订阅：快闪（`400 ms`）<br>已订阅 LIVE：同上（常亮微闪 / 双闪心跳） | 对应 `BLE_STATE_*` |

---

## 4. 构建与烧录命令

使用独立构建目录 `build-zero/` 与独立 `sdkconfig`，与默认 GEEK 构建完全隔离：

```bash
source ~/.espressif/v6.0.2/esp-idf/export.sh

# 编译 ESP32-S3-Zero（4 MB Flash + partitions_4mb.csv + WS2812B LED）
idf.py -B build-zero \
  -D SDKCONFIG="$(pwd)/build-zero/sdkconfig" \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.zero" \
  build

# 按住 BOOT 点按 RESET 进入下载模式后烧录：
idf.py -B build-zero -p /dev/cu.usbmodemXXXX flash
```

若实板 LED 红绿互换，可在 `menuconfig`（或覆盖 `-D` / `sdkconfig.defaults.zero`）中将 `CONFIG_USBTX_ZERO_LED_ORDER_RGB` 切换为 `CONFIG_USBTX_ZERO_LED_ORDER_GRB`。

---

## 5. 实机验收清单（待实机验收）

- [ ] `esptool.py flash_id` 确认芯片型号 `ESP32-S3FH4R2`、4 MB Flash 与 2 MB Quad PSRAM
- [ ] 上电目视验证 WS2812B 色序（Wi-Fi USB/IP=青、Wi-Fi HID=绿、BLE HID=蓝紫、SoftAP=琥珀黄；若红绿颠倒则切 `GRB`）
- [ ] 验证 `BOOT` 单击热切模式、跨栈软重启切换及 `1.2 s` 暖白预备闪 → `3.0 s` 确认闪
- [ ] 验证外接 5V 排针供电 + USB-C OTG 转接头下，USB 外设插拔白/橙闪及双闪心跳 → 常亮微闪切换
- [ ] 验证 Web `/api/status` 返回 `"board":"ESP32-S3-Zero"` 及 mDNS / USB/IP / HID / BLE 全链路透传
