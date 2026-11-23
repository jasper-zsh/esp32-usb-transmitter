# esp32-usb-transmitor

基于 **Waveshare ESP32-S3-GEEK**（ESP32-S3R2 + 16 MB Flash + 2 MB PSRAM + 1.14" 240×135 ST7789P3 IPS LCD）的 ESP-IDF 固件仓库。

## 硬件参考文档

所有硬件引脚定义、原理图依据、已知官方资料冲突及 BSP 初始化约定统一维护在：

- 硬件适配手册：[`docs/HARDWARE.md`](docs/HARDWARE.md)
- 官方原理图（V1.1）：[`docs/reference/ESP32-S3-GEEK-Schematic1.pdf`](docs/reference/ESP32-S3-GEEK-Schematic1.pdf)
- Waveshare 官方 Wiki：https://www.waveshare.com/wiki/ESP32-S3-GEEK
- ST7789P3 数据手册：https://files.waveshare.com/wiki/ESP32-S3-GEEK/ST7789P3.pdf

## 当前固件（上电屏幕显示 Demo）

上电后自动完成 ST7789P3 初始化与首帧绘制，再点亮背光，在 1.14" 横屏（240×135）上立即显示：

- 项目与开发板标题（`ESP32-S3-GEEK`）
- 状态文本（`USB Transmitor` / `Power-On Display Ready`）
- 实时运行时间计数与右上角 R/G/B 三原色校色点（便于目视确认 RGB 通道顺序与反色极性）

## 构建与烧录

需要 ESP-IDF v5.5（已验证 `v5.5.5`）：

```bash
source ~/esp/v5.5.5/esp-idf/export.sh
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/cu.usbmodem21301 flash
```

> 如设备当前运行了占用 USB-OTG 的固件导致无法自动复位烧录，请按住侧边 `BOOT` 按键（`GPIO0`）后插入 USB 进入下载模式，烧录完成后重新拔插上电。
