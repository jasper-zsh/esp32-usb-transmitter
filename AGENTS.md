# Repository Development Guide

## Hardware Single Source of Truth (SSOT)

本项目目标硬件为 **Waveshare ESP32-S3-GEEK（PCB V1.1）**。

**在编写、修改任何引脚定义、外设驱动、供电/时钟配置或 `sdkconfig` 之前，必须先查阅硬件适配手册：**

- 硬件适配手册：[`docs/HARDWARE.md`](docs/HARDWARE.md)
- 官方原理图 PDF（V1.1 本地归档）：[`docs/reference/ESP32-S3-GEEK-Schematic1.pdf`](docs/reference/ESP32-S3-GEEK-Schematic1.pdf)
- 官方 Wiki：https://www.waveshare.com/wiki/ESP32-S3-GEEK

## Key Hardware Guardrails

1. **MCU / Flash / PSRAM**：`ESP32-S3R2`（2 MB **Quad** PSRAM）+ `16 MB` Quad Flash（`W25Q128JVSIQ`）。**严禁**开启 Octal PSRAM/Flash（会与 TF 卡槽 `GPIO33`–`GPIO37` 冲突）。
2. **LCD（1.14" ST7789P3, 240×135）**：`SPI2_HOST`，`CLK=12`, `MOSI=11`, `CS=10`, `DC=8`, `RST=9`, `BL=7`（高有效，硬件 10 kΩ 上拉默认亮；初始化前先拉低防花屏）。默认横屏配置：`swap_xy=true, mirror_x=true, mirror_y=false, gap=(40, 53), invert_color=true, RGB order`。
3. **USB 接口**：`GPIO19 (D-)` / `GPIO20 (D+)` 直连原生 USB，板载无 USB-UART 桥片、无物理 RESET 键。若启用 TinyUSB/USB-OTG，会接管原生 USB-Serial/JTAG，重新烧录需按住 `BOOT (GPIO0)` 上电进入下载模式。
4. **TF 卡槽与外部接口**：TF 卡槽（`GPIO33`–`38`）和 I2C（`GPIO16/17`）均无板载外部上拉；GPIO 接口 `H2`（`GPIO13/14/6`）无 GND 引脚；`GPIO6` 为 `ADC1_CH5`（非官方示例注释误写的 `ADC2_CH2`）。

## Build & Flash Workflow (ESP-IDF)

- 使用 `idf.py` 构建，不要直接调用 `cmake`。
- 修改硬件引脚或配置时，同步更新 `docs/HARDWARE.md` 中的实机验收状态，不要将未实测的推测写成已确认规范。
