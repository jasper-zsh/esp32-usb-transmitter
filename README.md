# esp32-usb-transmitter

基于 **Waveshare ESP32-S3-GEEK**（ESP32-S3R2 + 16 MB Quad Flash + 2 MB Quad PSRAM + 1.14" 240×135 ST7789P3 LCD）的多模式无线 USB 透传固件与 Linux 宿主机套件。所有配置完全保存在**片上 64 KB NVS**，不依赖 TF 卡。

## 支持模式（单键 `BOOT / GPIO0` 循环切换，掉电记忆）

| 模式 | 无线栈 | 能力与适用场景 | Linux 宿主机接入 |
|---|---|---|---|
| **`WIFI USB/IP`** | Wi-Fi STA（多 SSID 优先级） | 标准 Linux **USB/IP v1.1.1 服务端（TCP 3240）**，透传任意 Full-Speed (12M) / Low-Speed (1.5M) USB 设备（触控/键鼠/串口/CAN/U 盘等） | 内核 `vhci-hcd` + [`host/linux/usbip_auto_attach.py`](host/linux/usbip_auto_attach.py) |
| **`WIFI HID`** | Wi-Fi STA（多 SSID 优先级） | 通用 USB HID 透传（TCP 5555，原样转发任意长度 Report Descriptor 与双向 Feature/Output 报文） | [`host/linux/uhid_bridge.py`](host/linux/uhid_bridge.py) → `/dev/uhid` |
| **`BLE HID`** | 原生 NimBLE HOGP（Wi-Fi 关闭） | 直接模拟标准蓝牙多点触控屏（5 槽位 Hybrid 兼容 10 指，匹配 `27c0:0859` 坐标空间）+ 键鼠 | **零守护进程**（BlueZ HOG → `/dev/uhid` → `hid-multitouch`） |

### 按键交互（`Key1` / `BOOT`，`GPIO0`）
- **短按松手**：循环切换 `WIFI USB/IP → WIFI HID → BLE HID`（Wi-Fi 两模式间热切换不断网；跨 Wi-Fi ↔ BLE 写入 NVS 后 ~0.8 s 干净软重启，单射频无共存抖动）。
- **长按 3 秒**：
  - `BLE HID` 模式：清除 NVS 中所有蓝牙绑定（Bonding）并重新广播；
  - `WIFI_*` 模式：清除退避并立即全信道重扫，优先切回最高优先级可用 AP。
- **按住 `BOOT` 插入电脑 USB**：进入 ROM 下载模式（因运行期 `GPIO19/20` 由 USB Host 接管）。

## 片上 NVS 多 SSID 优先级配置（无 TF 卡）

优先级数字越小越高（`1` = 最高，如车载 AP；`2` = 手机热点；`3` = 桌面 Wi-Fi），支持 3 种方式写入片上 NVS：

1. **编译期初始种子（可选）**：
   ```bash
   cp main/wifi_secrets.example.h main/wifi_secrets.h
   # 编辑 main/wifi_secrets.h（已 .gitignore，不入库）后重新构建
   ```
2. **UART0 CLI（`H3` 接口：`TX=GPIO43, RX=GPIO44, GND`，115200 8N1，全模式可用）**：
   ```text
   help
   status
   wifi list
   wifi add 1 CarAP-SSID CarAP-Pass
   wifi add 2 PhoneHotspot Pass2
   wifi del OldSSID
   wifi scan
   mode usbip | hid | ble
   ble clear
   cfg reset
   ```
3. **Web / HTTP 配置页（Wi-Fi 模式连网后监听 `http://<ESP32-IP>/`）**：浏览器或 `curl` 直接增删多 SSID 优先级与切换模式（接口绝不回传明文密码）。

> 高优先级回切策略：当前连在低优先级 AP 且无活跃宿主机转发会话时，周期低频检测更高优先级 AP；仅在 `RSSI >= -75 dBm` 连续命中 2 次后才切回，活跃触控/传输期间不触发全信道扫描。

## 构建与烧录

需要 ESP-IDF v5.5（已验证 `v5.5.5`）：

```bash
source ~/esp/v5.5.5/esp-idf/export.sh
idf.py set-target esp32s3
idf.py build
# 按住侧边 BOOT 键插上电脑进入下载模式后烧录：
idf.py -p /dev/cu.usbmodem21301 flash
```

## 本地主机单元测试

```bash
# C 固件纯逻辑单测（ASan + UBSan：704B 真实触控描述符、BLE Report Map 位校验、USB/IP 协议、多 SSID 漫游）
mkdir -p tests/host/build
cc -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -Imain \
    tests/host/test_firmware_logic.c main/touch_hid_codec.c main/usbip_proto.c main/wifi_priority.c \
    -o tests/host/build/test_firmware_logic && ./tests/host/build/test_firmware_logic

# Linux 守护进程单测与 TCP 回环测试
python3 tests/host/test_linux_daemons.py
```

## Linux 宿主机部署文件

位于 [`host/linux/`](host/linux/)（仅依赖 Python 3 标准库，无第三方包）：

- [`host/linux/check_linux_prereqs.sh`](host/linux/check_linux_prereqs.sh)：部署前检查 `/dev/uhid`、`vhci-hcd`、`usbip` CLI 与 `hid-multitouch`
- [`host/linux/uhid_bridge.py`](host/linux/uhid_bridge.py)：`WIFI HID` 模式自动发现（UDP 5556）+ TCP 5555 → `/dev/uhid` 桥接（断链自动销毁防卡死长按）
- [`host/linux/usbip_auto_attach.py`](host/linux/usbip_auto_attach.py)：`WIFI USB/IP` 模式自动发现（UDP 3241）+ 自动 `usbip attach/detach`
- [`host/linux/systemd/`](host/linux/systemd/)：对应的 systemd 服务单元模板

## 硬件参考文档

- 硬件适配手册：[`docs/HARDWARE.md`](docs/HARDWARE.md)
- 官方原理图（V1.1）：[`docs/reference/ESP32-S3-GEEK-Schematic1.pdf`](docs/reference/ESP32-S3-GEEK-Schematic1.pdf)
