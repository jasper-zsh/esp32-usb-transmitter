# Waveshare ESP32-S3-GEEK 硬件适配手册

本手册面向**从零开发独立 ESP-IDF 应用**，作为本仓库的唯一硬件事实源（SSOT）。文档严格区分：

1. **硬件固定连接与实机已验证规格**（依据官方原理图 `V1.1`、外壳丝印与 `esptool` 实机探测）
2. **官方资料已知冲突与硬件注意事项**（明确标注冲突，不把推测写成确定规范）
3. **原厂软件参考配置**（仅作为驱动参数参考与证据来源）
4. **独立 BSP 最小初始化流程与实机验收清单**

---

## 1. 官方文档与原始资料索引

| 资料 | 位置 / 链接 | 用途 |
|---|---|---|
| 官方 Wiki（英文） | https://www.waveshare.com/wiki/ESP32-S3-GEEK | 产品规格、示例说明、FAQ |
| 官方 Wiki（中文） | https://www.waveshare.net/wiki/ESP32-S3-GEEK | 中文说明与资源入口 |
| 官方原理图 PDF（本地归档） | [`docs/reference/ESP32-S3-GEEK-Schematic1.pdf`](reference/ESP32-S3-GEEK-Schematic1.pdf) | **硬件连线最高权威依据**（PCB 版本 `ESP32-S3-GEEK V1.1`） |
| 官方原理图 PDF（源站） | https://files.waveshare.com/wiki/ESP32-S3-GEEK/ESP32-S3-GEEK-Schematic1.pdf | 源站下载链接 |
| LCD 驱动芯片手册（ST7789P3） | https://files.waveshare.com/wiki/ESP32-S3-GEEK/ST7789P3.pdf | 显示控制器寄存器与时序规范 |
| ESP32-S3 Datasheet | https://files.waveshare.com/upload/f/f7/Esp32-s3_datasheet_en_%281%29.pdf | SoC 电气与外设规格 |
| ESP32-S3 Technical Reference Manual | https://files.waveshare.com/upload/9/9e/Esp32-s3_technical_reference_manual_en_%281%29.pdf | SoC 寄存器与外设架构 |
| 官方示例包（Arduino / MicroPython / ESP-IDF） | https://files.waveshare.com/wiki/ESP32-S3-GEEK/ESP32-S3-GEEK_Code.zip | 驱动参数与初始化序列参考 |

---

## 2. 硬件固定连接与实机已验证规格

### 2.1 主控、存储与电源（原理图 V1.1 + 实机 `esptool` 验证）

| 项目 | 规格 | 验证来源 |
|---|---|---|
| 主控芯片 | **ESP32-S3R2**（QFN56，revision `v0.2`），Xtensa LX7 双核最高 240 MHz，512 KB SRAM，384 KB ROM | 实机 `esptool.py flash_id` + 原理图 U2 |
| 片内 PSRAM | **2 MB Quad SPI PSRAM**（`AP_3v3`，3.3V） | 实机 `esptool.py flash_id` |
| 外部 Flash | **16 MB Quad NOR Flash**，Winbond `W25Q128JVSIQ`（`ef:4018`），`VDD_SPI = 3.3V`，eFuse = `quad` | 实机 `esptool.py flash_id` + 原理图 U3 |
| 主晶振 | `40 MHz`（`X1`，15 pF 负载电容 C21/C23） | 实机 `esptool.py flash_id` + 原理图 |
| USB 接口 | USB-A 公头（`J1`），`D-` 经 `R6 (22 Ω)` 接 **`GPIO19`**，`D+` 经 `R7 (22 Ω)` 接 **`GPIO20`**；直连 ESP32-S3 原生 USB-OTG / USB-Serial/JTAG（**板载无 CH343/CP2102 等 USB 转串口芯片**） | 原理图 J1/U2 + 实机枚举 `303a:1001` |
| 供电架构 | USB `VBUS` (`VSYS`, 5V) -> `U1` (`ME6217C33M5G` LDO) -> `3V3` -> 经 `IND1 (2.0 nH)` 滤波至 `P3V3`（模拟/RF 电源） | 原理图 U1 |
| 复位电路 | `CHIP_PU` 经 `R4 (10 kΩ)` 上拉至 `3V3`、`C18 (0.1 µF)` 接地（纯上电 RC 复位，**板载无物理 RESET 按键**） | 原理图 U2 |
| 无线与天线 | 2.4 GHz Wi-Fi (802.11 b/g/n) + BLE 5，板载天线 `J2` 经 `L1 (0 Ω)` 接入 `LNA_IN` | 原理图 J2 |

> **关键约束（PSRAM 与 GPIO33–37）**：本板搭载的是 **2 MB Quad PSRAM**，**不是** Octal PSRAM/Flash。因此：
> - ESP-IDF 必须配置 `CONFIG_SPIRAM_MODE_QUAD=y`，**严禁**配置为 Octal 模式。
> - `GPIO33`–`GPIO37` 未被八线 Flash/PSRAM 占用，已固定布线至 TF 卡槽。

---

### 2.2 板载 1.14 英寸 IPS LCD（`LCD1`，ST7789P3，240×135）

| 信号名 | ESP32-S3 GPIO | 硬件说明 |
|---|---|---|
| `LCD_MOSI` (SDA) | `GPIO11` | SPI 数据输出（未引出 MISO，单向写） |
| `LCD_CLK` (SCL) | `GPIO12` | SPI 时钟 |
| `LCD_CS` | `GPIO10` | 片选，低有效 |
| `LCD_DC` (RS) | `GPIO8` | 数据/命令选择（低=命令，高=数据） |
| `LCD_RST` | `GPIO9` | 硬件复位，低有效 |
| `LCD_BL` | `GPIO7` | 背光控制，**高有效**（见下方驱动电路说明） |

**背光驱动电路（原理图右上角 `T1`）**：
- `LCD_BL (GPIO7)` 经 `R2 (1 kΩ)` 接 NPN 三极管 `T1 (SS8050)` 基极，基极同时由 **`R3 (10 kΩ)` 上拉至 `3V3`**；发射极接地，集电极经 `R1 (10 Ω)` 接背光阴极 `LEDK`，背光阳极 `LEDA` 接 `3V3`。
- 极性：**`GPIO7 = HIGH`（或高占空比 PWM）导通 `T1`，背光亮；`GPIO7 = LOW` 关断 `T1`，背光灭**。
- 上电默认状态：**由于 `R3 (10 kΩ)` 硬件上拉，芯片复位期间 `GPIO7` 为高阻态时背光默认点亮**。独立 BSP 若需避免 LCD 初始化前出现短暂白屏/花屏，应在启动早期先将 `GPIO7` 设为输出低电平，待首帧写入 GRAM 并开启显示后再拉高或启动 PWM。

---

### 2.3 板载 TF 卡槽（`TF1`，TF-110）

| SDMMC 4-bit 信号 | SPI 模式信号 | ESP32-S3 GPIO | TF 卡引脚 |
|---|---|---|---|
| `SDIO_SCK` | `SD_SCK` | `GPIO36` | Pin 5 (CLK) |
| `SDIO_CMD` | `SD_MOSI` | `GPIO35` | Pin 3 (CMD) |
| `SDIO_D0` | `SD_MISO` | `GPIO37` | Pin 7 (D0) |
| `SDIO_D1` | — | `GPIO33` | Pin 8 (D1) |
| `SDIO_D2` | — | `GPIO38` | Pin 1 (D2) |
| `SDIO_D3` | `SD_CS` | `GPIO34` | Pin 2 (CD/D3) |
| `CD`（在位检测） | — | **未接 GPIO（直接接地）** | Pin 9 (CD) -> `GND` |

**硬件限制**：
- 原理图中 `CMD / D0 / D1 / D2 / D3` **均无外部 10 kΩ 上拉电阻**。使用 SDMMC 或 SDSPI 时必须在软件中启用内部上拉（`SDMMC_SLOT_FLAG_INTERNAL_PULLUP` 或 GPIO 上拉）；高速 SDMMC 模式下稳定性受限于内部弱上拉，需实机测试确认时钟上限。
- 无硬件卡在位检测引脚，需通过挂载/探测流程判断插卡状态。

---

### 2.4 按键与外部 SH1.0 接口（外壳丝印与原理图 V1.1 一致）

| 接口 / 器件 | 物理引脚顺序（外壳从左至右，面向背面标签且 USB-A 在左） | ESP32-S3 GPIO / 电源 | 硬件说明 |
|---|---|---|---|
| `Key1` (`BOOT` 按键) | 外壳侧边按钮 | `GPIO0` | 低有效，`R5 (10 kΩ)` 外部上拉至 `3V3`；按住插 USB 进入 ROM 下载模式，运行期可作用户按键 |
| `H3` (`UART`, 3-pin SH1.0) | `1: RX`, `2: GND`, `3: TX` | `GPIO44 (U0RXD)`, `GND`, `GPIO43 (U0TXD)` | UART0 引出接口 |
| `H2` (`GPIO`, 3-pin SH1.0) | `1: GP13`, `2: GP14`, `3: GP6` | `GPIO13 (ADC2_CH2)`, `GPIO14 (ADC2_CH3)`, `GPIO6 (ADC1_CH5)` | **该插座不含 GND 引脚**，接外部信号或 ADC 采样时须从 `H1` 或 `H3` 共地 |
| `H1` (`I2C`, 4-pin SH1.0) | `1: GND`, `2: 3V3`, `3: SDA`, `4: SCL` | `GND`, `3V3`, `GPIO16 (SDA)`, `GPIO17 (SCL)` | **板载无 I2C 外部上拉电阻**，需外设模块自带上拉或启用内部弱上拉 |

---

### 2.5 全板 GPIO 分配总表

| GPIO | 固定用途 | 备注 |
|---|---|---|
| `GPIO0` | `BOOT` 按键 (`Key1`) | Strapping 引脚，外部 10 kΩ 上拉，低有效 |
| `GPIO3` | 未连接 | Strapping 引脚（JTAG 源选择） |
| `GPIO6` | `H2` Pin 3 | `ADC1_CH5`（与 Wi-Fi 无冲突） |
| `GPIO7` | `LCD_BL` | 背光控制，高有效，外部 10 kΩ 上拉至 3V3（经 NPN 驱动） |
| `GPIO8` | `LCD_DC` | ST7789P3 数据/命令 |
| `GPIO9` | `LCD_RST` | ST7789P3 硬件复位，低有效 |
| `GPIO10` | `LCD_CS` | ST7789P3 片选，低有效 |
| `GPIO11` | `LCD_MOSI` | ST7789P3 SPI MOSI |
| `GPIO12` | `LCD_CLK` | ST7789P3 SPI SCLK |
| `GPIO13` | `H2` Pin 1 | `ADC2_CH2` |
| `GPIO14` | `H2` Pin 2 | `ADC2_CH3` |
| `GPIO16` | `H1` Pin 3 (`I2C SDA`) | 通用 GPIO / I2C SDA |
| `GPIO17` | `H1` Pin 4 (`I2C SCL`) | 通用 GPIO / I2C SCL |
| `GPIO19` | `USB D-` | 经 22 Ω 串联电阻接 USB-A |
| `GPIO20` | `USB D+` | 经 22 Ω 串联电阻接 USB-A |
| `GPIO33` | `SDIO_D1` | TF 卡 4-bit 数据线 D1 |
| `GPIO34` | `SDIO_D3 / SD_CS` | TF 卡 D3 / SPI CS |
| `GPIO35` | `SDIO_CMD / SD_MOSI` | TF 卡 CMD / SPI MOSI |
| `GPIO36` | `SDIO_SCK / SD_SCK` | TF 卡 CLK / SPI SCLK |
| `GPIO37` | `SDIO_D0 / SD_MISO` | TF 卡 D0 / SPI MISO |
| `GPIO38` | `SDIO_D2` | TF 卡 4-bit 数据线 D2 |
| `GPIO43` | `H3` Pin 3 (`U0TXD`) | UART0 TX |
| `GPIO44` | `H3` Pin 1 (`U0RXD`) | UART0 RX |
| `GPIO45` | 未连接 | Strapping 引脚（`VDD_SPI` 电压选择） |
| `GPIO46` | 未连接 | Strapping 引脚（ROM 日志/启动配置） |

> 注：未列出的其余 QFN56 封装引脚（`GPIO1/2/4/5/15/18/21/39-42` 等）在原理图 V1.1 上均未引出至任何焊盘或外设；`SPI0` 专用引脚（`SPICS0/SPICLK/SPID/SPIQ/SPIWP/SPIHD`）已固定连接 `W25Q128` 与片内 Quad PSRAM。

---

## 3. 官方资料已知冲突与硬件注意事项

以下冲突经比对**原理图 V1.1**、**官方 Wiki**、**官方源码**及**实机探测**后显式标注，避免后续开发踩坑：

1. **Wiki “Onboard Resources” 文字粘贴错误**：
   - 官方 Wiki 的 Onboard Resources 表格中误写为 `"packaged with 8MB of PSRAM"` 及 `"selection is made by switch 15"`（明显为其他开发板模板残留）。
   - **事实**：原理图 V1.1 与 `esptool.py flash_id` 实机探测均证实本板为 **ESP32-S3R2（2 MB Quad PSRAM）+ 16 MB Flash（W25Q128JV）**，板载无切换开关、无 USB 转串口桥片。
2. **官方 `ADC_Read.ino` 宏命名错误**：
   - 官方示例将 `GPIO6` 命名为 `#define PIN_ADC2_CH2 6`。
   - **事实**：ESP32-S3 的 `GPIO6` 是 **`ADC1_CH5`**（启用 Wi-Fi 时仍可稳定采样）；`GPIO13` 才是 `ADC2_CH2`。
3. **官方 Arduino `LCD_Driver.cpp` 与 `TFT_eSPI` / MicroPython 驱动参数差异**：
   - 颜色通道顺序：官方 `LCD_Driver.cpp` 与 MicroPython `lcd_example.py` 均使用 `MADCTL bit3 = 0`（**RGB 顺序**），官方打包的 `TFT_eSPI` `Setup25_TTGO_T_Display.h` 因启用 `CGRAM_OFFSET` 未定义 `TFT_RGB_ORDER` 而隐式配置为 `BGR`。**实机目视验收已确认本板使用 `LCD_RGB_ELEMENT_ORDER_RGB` + `invert_color = true` 色彩准确（黑底及 R/G/B 三原色均无反相或互换）**。
   - 初始化 `CS` 时序问题：官方 Arduino `LCD_Driver.cpp` 在 `LCD_Reset()` 中拉低 `CS` 后未拉高就直接发首条 `0x36 = 0x70`，实际导致 `0x36` 未生效、芯片维持默认竖屏 `MADCTL = 0x00`（进而与代码里 `X+52, Y+40` 的竖屏偏移及软件 `Paint_SetRotate(90)` 巧合抵消）。编写原生 `esp_lcd` 驱动时**不要照搬该 bug**，应按标准 ST7789P3 方向与偏移表配置。
4. **USB-Serial/JTAG 与 USB-OTG（Host / Device）互斥与供电要求**：
   - 启用 USB-OTG（无论 TinyUSB Device 还是 ESP-IDF USB Host）后会接管 `GPIO19/20`，默认的 USB-Serial/JTAG 串口与自动复位随即失效；本仓库已将调试控制台与配置 CLI 切换至 `H3 (UART0: TX=GPIO43, RX=GPIO44)`。
   - 重烧录时需**按住 `BOOT`（`GPIO0`）再插入电脑 USB** 进入 ROM 下载模式，烧录完成后重新拔插上电。
   - `J1` 为 USB-A 公头，`VBUS` 直接连 `VSYS -> U1 (3V3)`，无升压与独立 5V 供电口；作为 USB Host 接外设时需通过外部 5V 供电注入（Y 型线/供电 OTG 线）同时为本板和下游 USB 设备供电。

---

## 4. 原厂软件参考配置（证据与驱动参数）

### 4.1 ST7789P3 面板几何与偏移表

面板有效分辨率为 **`135 × 240`**，位于 ST7789P3 `240 × 320` 控制器 GRAM 中央：
- 短边（135 px，物理列 0..239）：两侧余量分别为 `52` 与 `53`（`52 + 135 + 53 = 240`）
- 长边（240 px，物理行 0..319）：两侧余量均为 `40`（`40 + 240 + 40 = 320`）

| 方向 | 逻辑分辨率 (W×H) | `esp_lcd` 设置 (`swap_xy`, `mirror_x`, `mirror_y`) | 等效 `MADCTL` (RGB=0) | `set_gap(x, y)` | 相对机身方向（面向屏幕） |
|---|---|---|---|---|---|
| 竖屏 0° | `135 × 240` | `(false, false, false)` | `0x00` | `(52, 40)` | 待实机确认上下端 |
| **横屏 90°（推荐默认）** | **`240 × 135`** | **`(true, true, false)`** | **`0x60`**（原厂 MPY 用 `0x70` 含 `ML=1`） | **`(40, 53)`** | USB-A 在左、TF 卡槽在下（与官方 `OneButton` 实拍图一致） |
| 竖屏 180° | `135 × 240` | `(false, true, true)` | `0xC0` | `(53, 40)` | 竖屏 0° 倒置 |
| 横屏 270° | `240 × 135` | `(true, false, true)` | `0xA0` | `(40, 52)` | USB-A 在右、TF 卡槽在上 |

### 4.2 ST7789P3 驱动关键参数（综合原厂 Arduino / MPY / TFT_eSPI）

- **SPI 总线**：`SPI2_HOST`，仅使用 `SCLK=GPIO12`、`MOSI=GPIO11`、`CS=GPIO10`、`DC=GPIO8`
- **SPI 时钟与模式**：原厂 `TFT_eSPI` 用 27 MHz，MicroPython 用 50 MHz（Mode 0），Arduino `DEV_Config.cpp` 用 Mode 3。ESP-IDF `esp_lcd` 推荐 **`SPI Mode 0`、`40 MHz`**（ESP32-S3 80 MHz 整数分频）。
- **像素格式**：16-bit RGB565（`COLMOD 0x3A = 0x55` / `0x05`），SPI 线上按大端字节序（高字节在前）传输。
- **反色设置**：**必须开启显示反色 `INVON (0x21)`**（`esp_lcd_panel_invert_color(panel, true)`），否则黑白与色彩全部反相。
- **色彩顺序**：`LCD_RGB_ELEMENT_ORDER_RGB`（`MADCTL bit 3 = 0`）。
- **背光调光**：`GPIO7` 使用 LEDC PWM（如 1 kHz–5 kHz，高电平有效，占空比 0 = 熄灭，满占空比 = 最亮）。

### 4.3 ESP-IDF 推荐基础 `sdkconfig.defaults`

```ini
CONFIG_IDF_TARGET="esp32s3"

# Flash: 16MB Quad (W25Q128JVSIQ, 实机验证)
CONFIG_ESPTOOLPY_FLASHMODE_QIO=y
CONFIG_ESPTOOLPY_FLASHFREQ_80M=y
CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y

# PSRAM: 2MB Quad (ESP32-S3R2, 实机验证，严禁设为 OCT)
CONFIG_SPIRAM=y
CONFIG_SPIRAM_MODE_QUAD=y
CONFIG_SPIRAM_SPEED_80M=y

# CPU 240MHz
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y

# 调试控制台：默认走板载原生 USB-Serial/JTAG（启用 TinyUSB 时需改为 UART0 或 None）
CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y
```

---

## 5. 独立 BSP 最小初始化流程

面向本仓库独立固件的推荐启动顺序：

1. **背光先熄灭（防上电花屏）**：尽早将 `GPIO7` 配置为输出 `LOW`（或初始化 LEDC PWM 占空比为 0），抑制 `R3 (10 kΩ)` 上拉导致的未初始化 GRAM 闪烁。
2. **初始化 LCD SPI 总线**：`spi_bus_initialize(SPI2_HOST, {sclk=12, mosi=11, miso=-1, max_transfer_sz=...}, SPI_DMA_CH_AUTO)`。
3. **创建 ST7789 Panel IO 与 Panel 句柄**：
   - `esp_lcd_new_panel_io_spi(..., {cs=10, dc=8, spi_mode=0, pclk_hz=40MHz, lcd_cmd_bits=8, lcd_param_bits=8})`
   - `esp_lcd_new_panel_st7789(io, {reset_gpio_num=9, rgb_ele_order=LCD_RGB_ELEMENT_ORDER_RGB, bits_per_pixel=16}, &panel)`
4. **面板复位与几何配置**：
   - `esp_lcd_panel_reset(panel)`
   - `esp_lcd_panel_init(panel)`
   - `esp_lcd_panel_invert_color(panel, true)`
   - `esp_lcd_panel_swap_xy(panel, true)`
   - `esp_lcd_panel_mirror(panel, true, false)`
   - `esp_lcd_panel_set_gap(panel, 40, 53)`
5. **写入首帧并开启显示与背光**：
   - 先将清屏/首屏图像通过 `esp_lcd_panel_draw_bitmap(panel, 0, 0, 240, 135, fb)` 写入 GRAM
   - 调用 `esp_lcd_panel_disp_on_off(panel, true)`
   - 将 `GPIO7` 背光拉高（或设置 LEDC PWM 目标亮度）
6. **按需初始化其余外设**：
   - `BOOT` 按键：`GPIO0` 输入模式（外部已有 10 kΩ 上拉，低电平按下）
   - TF 卡槽：SDMMC（`SPI` 外设独立，无总线冲突，启用内部上拉）或 `SPI3_HOST` SDSPI（`CLK=36, MOSI=35, MISO=37, CS=34`）
   - 外部 `I2C`（`SDA=16, SCL=17`）、`UART0`（`TX=43, RX=44`）、`GPIO/ADC`（`13/14/6`）

---

## 6. 实机验收清单

| 验收项 | 当前状态 | 说明 / 依据 |
|---|---|---|
| USB-Serial/JTAG 枚举与自动复位下载 | **已实机验证** | macOS `/dev/cu.usbmodem21301`，VID/PID `303a:1001`，`esptool.py flash_id` 通过 |
| 芯片型号 / Flash 16MB Quad / PSRAM 2MB Quad | **已实机验证** | `ESP32-S3 (QFN56) rev v0.2`，Winbond `W25Q128JV` (`ef:4018`)，2MB PSRAM (`AP_3v3`) |
| 上电自动点亮屏幕并清晰显示文字 | **已实机验证** | 2026-11-23 实机目视确认：上电即显示标题、状态与每秒递增运行时间 |
| 横屏方向（USB-A 在左时正立）与边框裁切（40, 53） | **已实机验证** | 2026-11-23 实机目视确认：`swap_xy=true, mirror_x=true, mirror_y=false, gap=(40,53)` 方向正立且 1px 外框贴齐无偏移 |
| 色彩极性（黑底不发白）与 RGB 通道顺序（R/G/B 色块准确） | **已实机验证** | 2026-11-23 实机目视确认：`invert_color=true` + `LCD_RGB_ELEMENT_ORDER_RGB`，深色背景与右上角红/绿/蓝三原色校色点均准确 |
| `BOOT` 按键（`GPIO0`）运行期响应 | **待实机验证** | 已在固件绑定短按切模式（释放触发）、长按 3s 清 BLE 配对 / 开启或退出 SoftAP 配网，待完整实测 |
| USB-OTG Host（含 Hub 与 704B HID 描述符） | **已实机验证** | 2026-11-23/24 实机验证：已启用 `CONFIG_USB_HOST_HUBS_SUPPORTED=y`、`CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE=1024`，成功枚举 `wch.cn 27c0:0859 TouchScreen` |
| Wi-Fi STA / SoftAP 配网 / mDNS 自动发现 / USB-IP 透传 | **已实机验证** | 2026-11-24 workstation 实机全链路验收通过：mDNS 发布 `esp32-usbtx-29f4.local` (`_usbip._tcp` / `_http._tcp`)、`esp32-usbip-attach.service` 自动 `usbip attach` 挂入 `vhci_hcd`、`hid-multitouch` 原生绑定 `27c0:0859` |
| `WIFI HID` (`/dev/uhid`) / `BLE HOGP` 透传 | **待实机验证** | 固件零告警编过且主机单测与 TCP 回环测试全绿，待真机切模式联调验收 |
| TF 卡 4-bit SDMMC / SDSPI 挂载与稳定时钟上限 | **未使用 / 待实机验证** | 本项目所有配置持久化走片上 64 KB NVS，不依赖 TF 卡 |
| 外部 `H1 (I2C)` / `H2 (GPIO/ADC)` / `H3 (UART0)` 接口 | **待实机验证** | 控制台与配置 CLI 已切至 `H3 (UART0: TX=43, RX=44)`，待实机接线验证 |
