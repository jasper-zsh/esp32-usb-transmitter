# Repository Development Guide

## Hardware Single Source of Truth (SSOT)

本项目支持两款 Waveshare ESP32-S3 开发板（通过 `Kconfig` `CONFIG_USBTX_BOARD_*` 切换）：

1. **Waveshare ESP32-S3-GEEK（PCB V1.1，默认目标）**
   - 硬件适配手册：[`docs/HARDWARE.md`](docs/HARDWARE.md)
   - 官方原理图 PDF（V1.1 本地归档）：[`docs/reference/ESP32-S3-GEEK-Schematic1.pdf`](docs/reference/ESP32-S3-GEEK-Schematic1.pdf)
   - 官方 Wiki：https://www.waveshare.com/wiki/ESP32-S3-GEEK
2. **Waveshare ESP32-S3-Zero（ESP32-S3FH4R2 裸板）**
   - 硬件适配手册：[`docs/HARDWARE_ZERO.md`](docs/HARDWARE_ZERO.md)
   - 官方原理图 PDF（本地归档）：[`docs/reference/ESP32-S3-Zero-Sch.pdf`](docs/reference/ESP32-S3-Zero-Sch.pdf)
   - 官方 Wiki：https://www.waveshare.com/wiki/ESP32-S3-Zero

**在编写、修改任何引脚定义、外设驱动、供电/时钟配置或 `sdkconfig` 之前，必须先查阅对应板型的硬件适配手册。**

## Key Hardware Guardrails

1. **MCU / Flash / PSRAM**：
   - GEEK：`ESP32-S3R2`（2 MB **Quad** PSRAM）+ `16 MB` Quad Flash（`W25Q128JVSIQ`），使用 `partitions.csv`。
   - Zero：`ESP32-S3FH4R2`（2 MB **Quad** PSRAM）+ `4 MB` Quad Flash，使用 `sdkconfig.defaults.zero` 与 `partitions_4mb.csv`。
   - **两款板均严禁开启 Octal PSRAM/Flash**。
2. **显示 / 指示灯（`main/board.h` 分发）**：
   - GEEK：1.14" ST7789P3 LCD（`SPI2_HOST`，`CLK=12, MOSI=11, CS=10, DC=8, RST=9, BL=7` 高有效，硬件 10 kΩ 上拉默认亮；初始化前先拉低防花屏）。
   - Zero：单颗 `WS2812B-0807` RGB LED 接 `GPIO21`（1 kΩ 上拉至 `3V3`，默认色序 `RGB`，可通过 Kconfig 切换 `GRB`），由 `ui_led.c` + `led_status_logic.c` 驱动。
3. **USB 接口与按键**：`GPIO19 (D-)` / `GPIO20 (D+)` 直连原生 USB，两款板均无 USB-UART 桥片；用户按键均为 `BOOT (GPIO0)`（外部 10 kΩ 上拉，低有效）。Zero 额外配备硬件 `RESET (CHIP_PU)` 键，且 Type-C `VBUS` 直通 `5V` 排针、`CC1/CC2` 焊死 `5.1 kΩ` 下拉。
4. **TF 卡槽与外部接口（仅 GEEK）**：TF 卡槽（`GPIO33`–`38`）和 I2C（`GPIO16/17`）均无板载外部上拉；GPIO 接口 `H2`（`GPIO13/14/6`）无 GND 引脚；`GPIO6` 为 `ADC1_CH5`。

## Build & Flash Workflow (ESP-IDF)

- 使用 `idf.py` 构建，不要直接调用 `cmake`。
- 构建 Zero 时务必使用独立构建目录与独立 `sdkconfig`：`idf.py -B build-zero -D SDKCONFIG="$(pwd)/build-zero/sdkconfig" -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.zero" build`。
- 修改硬件引脚或配置时，同步更新 `docs/HARDWARE.md` 或 `docs/HARDWARE_ZERO.md` 中的实机验收状态，不要将未实测的推测写成已确认规范。
