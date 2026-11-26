# esp32-usb-transmitter

多模式无线 USB 透传固件与通用 Linux 宿主机套件，支持两款 Waveshare ESP32-S3 开发板：

- **Waveshare ESP32-S3-GEEK**（默认）：ESP32-S3R2 + 16 MB Quad Flash + 2 MB Quad PSRAM + 1.14" 240×135 ST7789P3 LCD
- **Waveshare ESP32-S3-Zero**（裸板）：ESP32-S3FH4R2 + 4 MB Quad Flash + 2 MB Quad PSRAM + 板载 `GPIO21` WS2812B RGB 状态指示灯

所有配置完全保存在**片上 64 KB NVS**，不依赖 TF 卡。

## 支持模式（单键 `BOOT / GPIO0` 循环切换，掉电记忆）

| 模式 | 无线栈 | 能力与适用场景 | Linux 宿主机接入 |
|---|---|---|---|
| **`WIFI USB/IP`** | Wi-Fi STA（多 SSID 优先级） | 标准 Linux **USB/IP v1.1.1 服务端（TCP 3240）**，透传任意 Full-Speed (12M) / Low-Speed (1.5M) USB 设备（触控/键鼠/串口/CAN/U 盘等），经 mDNS `_usbip._tcp` 自动发现 | 内核 `vhci-hcd` + [`host/linux/usbip_auto_attach.py`](host/linux/usbip_auto_attach.py) |
| **`WIFI HID`** | Wi-Fi STA（多 SSID 优先级） | 通用 USB HID 透传（TCP 5555，原样转发任意长度 Report Descriptor 与双向 Feature/Output 报文），经 mDNS `_uhid._tcp` 自动发现 | [`host/linux/uhid_bridge.py`](host/linux/uhid_bridge.py) → `/dev/uhid` |
| **`BLE HID`** | 原生 NimBLE HOGP（Wi-Fi 关闭） | 直接模拟标准蓝牙多点触控屏（5 槽位 Hybrid 兼容 10 指，匹配 `27c0:0859` 坐标空间）+ 键鼠 | **零守护进程**（BlueZ HOG → `/dev/uhid` → `hid-multitouch`） |

### 按键交互（`BOOT / GPIO0`：GEEK 为侧边 `Key1`，Zero 为板载 `K2`）
- **短按松手**：循环切换 `WIFI USB/IP → WIFI HID → BLE HID`（Wi-Fi 两模式间热切换不断网；跨 Wi-Fi ↔ BLE 写入 NVS 后 ~0.8 s 干净软重启，单射频无共存抖动）。
- **长按 3 秒**：
  - `BLE HID` 模式：清除 NVS 中所有蓝牙绑定（Bonding）并重新广播；
  - `WIFI_*` 模式：**开启 / 退出 SoftAP Captive Portal 配网热点**（退出时同步清除退避并立即全信道重扫，优先切回最高优先级可用 AP；若 NVS 尚无已存 Wi-Fi 凭证，拒绝退出并保持热点）。
- **进入 ROM 下载模式**：因运行期 `GPIO19/20` 由 USB Host 接管，GEEK 需**按住 `BOOT` 插入电脑 USB**，Zero 可**按住 `BOOT (K2)` 点按 `RESET (K1)`** 进入下载模式。

## 片上 NVS 多 SSID 优先级配置与 SoftAP 配网（无 TF 卡、免串口）

优先级数字越小越高（`1` = 最高，如车载 AP；`2` = 手机热点；`3` = 桌面 Wi-Fi，最多 8 条），支持以下方式写入片上 NVS：

1. **SoftAP Captive Portal 无线配网（推荐，无需串口）**：
   - **首次/空 NVS**：切换到 `WIFI USB/IP` 或 `WIFI HID` 时**自动开启**无密码配网热点 `USBTX-Setup-XXXX`（GEEK 由 LCD 展示热点名与 `http://192.168.4.1`；Zero 由板载 RGB LED **琥珀黄慢呼吸**指示配网状态，手机直连该热点即可弹出 `http://192.168.4.1`）。
   - **已有配置随时修改**：Wi-Fi 模式下无论已连网或未连网，**长按 `BOOT` 3 秒**即可手动开启/退出配网热点（手动开启后 5 分钟无客户端连入自动关闭回纯 STA）。
   - 手机/电脑连上热点后通过 **DHCP Option 114 + DNS 泛解析 + HTTP 302** 自动弹出配网页（或访问 `http://192.168.4.1/`），支持点选周边扫描到的 SSID、连续 `Save Only` 添加多条优先级 AP、以及 `Save & Connect` / `Connect & Finish`（`APSTA` 下试连验证：成功展示新 IP 3 秒后自动关热点切回纯 STA，失败保持热点并报具体错误原因）。
2. **局域网 Web / HTTP 配置页（Wi-Fi 连网后监听 `http://esp32-usbtx-<xxxx>.local/` 或 `http://<ESP32-IP>/`）**：浏览器或 `curl` 直接增删多 SSID 优先级、触发扫描与切换模式（接口绝不回传明文密码）。
3. **编译期初始种子（可选）**：
   ```bash
   cp main/wifi_secrets.example.h main/wifi_secrets.h
   # 编辑 main/wifi_secrets.h（已 .gitignore，不入库）后重新构建
   ```
4. **UART0 CLI（可选调试，`TX=GPIO43, RX=GPIO44, GND`，115200 8N1；GEEK 位于 `H3` 接口，Zero 位于 `P15 Pin1/Pin2`）**：支持 `wifi list / add / del / scan / setup`、`mode`、`ble clear`、`cfg reset`。

> 高优先级回切策略：当前连在低优先级 AP 且无活跃宿主机转发会话时，周期低频检测更高优先级 AP；仅在 `RSSI >= -75 dBm` 连续命中 2 次后才切回，活跃触控/传输期间不触发全信道扫描。

## 局域网自动发现（标准 mDNS / DNS-SD，RFC 6762 / 6763）

Wi-Fi 模式连网后，固件通过 `espressif/mdns` 发布标准局域网主机名 `esp32-usbtx-<xxxx>.local`（`<xxxx>` 为 STA MAC 后 2 字节，支持同局域网多设备不冲突）及以下 DNS-SD 服务：

| 服务类型 | 端口 | 发布时机 | TXT 记录字段 |
|---|---|---|---|
| **`_usbip._tcp.local.`** | `3240` | `WIFI USB/IP` 模式（切模式/进配网/切 BLE 时立即发送 TTL=0 Goodbye） | `v=1`, `mode=usbip`, `id=<xxxx>`, `usb=0\|1`, `busid=1-1\|none`, `vid`, `pid`, `product` |
| **`_uhid._tcp.local.`** | `5555` | `WIFI HID` 模式（USB 插拔时实时主动推送更新后的 TXT） | `v=1`, `mode=hid`, `proto=uhid-v1`, `id=<xxxx>`, `usb=0\|1`, `ifaces=<N>`, `vid`, `pid`, `product` |
| **`_http._tcp.local.`** | `80` | 任一 Wi-Fi STA 连网模式 | `path=/`, `mode=usbip\|hid`, `id=<xxxx>` |

验证局域网发现（任意同网段主机）：

```bash
# 内置纯 Python 零依赖发现工具（Linux / macOS 通用）
python3 host/linux/mdns_discover.py

# Linux（若已装 avahi-utils）
avahi-browse -rt _usbip._tcp _uhid._tcp _http._tcp

# macOS（系统自带 Bonjour）
dns-sd -B _usbip._tcp local.
dns-sd -B _uhid._tcp local.
```

## 构建与烧录

需要 ESP-IDF v5.5+ / v6.0（已验证 `v6.0.2`）：

```bash
source ~/.espressif/v6.0.2/esp-idf/export.sh

# 1) Waveshare ESP32-S3-GEEK（默认，16 MB Flash + LCD）
idf.py set-target esp32s3
idf.py build
# 按住侧边 BOOT 键插上电脑进入下载模式后烧录：
idf.py -p /dev/cu.usbmodem21301 flash

# 2) Waveshare ESP32-S3-Zero（4 MB Flash + GPIO21 WS2812B RGB LED，独立构建目录与 sdkconfig）
idf.py -B build-zero \
    -D SDKCONFIG="$(pwd)/build-zero/sdkconfig" \
    -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.zero" \
    build
# 按住 BOOT 点按 RESET 进入下载模式后烧录：
idf.py -B build-zero -p /dev/cu.usbmodem21301 flash
```

## 本地主机单元测试

```bash
# C 固件纯逻辑单测（ASan + UBSan：704B 真实触控描述符、BLE Report Map 位校验、USB/IP 协议、多 SSID 漫游、Captive Portal DNS、mDNS TXT 构造、Zero RGB LED 状态机）
mkdir -p tests/host/build
cc -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -Imain \
    tests/host/test_firmware_logic.c main/touch_hid_codec.c main/usbip_proto.c main/wifi_priority.c main/dns_portal.c main/mdns_service.c main/led_status_logic.c \
    -o tests/host/build/test_firmware_logic && ./tests/host/build/test_firmware_logic

# Linux 宿主机守护进程单测（mDNS/DNS-SD 编解码与回环发现 + /dev/uhid UAPI + TCP 回环）
python3 tests/host/test_linux_daemons.py
```

## Linux 宿主机部署文件

位于 [`host/linux/`](host/linux/)（仅依赖 Python 3 标准库，无第三方包，不强依赖 `avahi-daemon`）：

- [`host/linux/check_linux_prereqs.sh`](host/linux/check_linux_prereqs.sh)：部署前检查 `/dev/uhid`、`vhci-hcd`、`usbip` CLI、`hid-multitouch` 与 mDNS 环境
- [`host/linux/mdns_discover.py`](host/linux/mdns_discover.py)：纯 Python 3 标准库 RFC 6762/6763 mDNS / DNS-SD 自动发现模块与命令行浏览工具
- [`host/linux/uhid_bridge.py`](host/linux/uhid_bridge.py)：`WIFI HID` 模式 mDNS 自动发现（`_uhid._tcp.local.`）+ TCP 5555 → `/dev/uhid` 桥接（断链自动销毁防卡死长按）
- [`host/linux/usbip_auto_attach.py`](host/linux/usbip_auto_attach.py)：`WIFI USB/IP` 模式 mDNS 自动发现（`_usbip._tcp.local.`）+ 自动 `usbip attach/detach`（响应 USB 插拔与 mDNS Goodbye）
- [`host/linux/systemd/`](host/linux/systemd/)：对应的 systemd 服务单元模板

## 硬件参考文档

- ESP32-S3-GEEK 硬件适配手册：[`docs/HARDWARE.md`](docs/HARDWARE.md) · 官方原理图：[`ESP32-S3-GEEK-Schematic1.pdf`](docs/reference/ESP32-S3-GEEK-Schematic1.pdf)
- ESP32-S3-Zero 硬件适配手册与 RGB 灯语表：[`docs/HARDWARE_ZERO.md`](docs/HARDWARE_ZERO.md) · 官方原理图：[`ESP32-S3-Zero-Sch.pdf`](docs/reference/ESP32-S3-Zero-Sch.pdf)
