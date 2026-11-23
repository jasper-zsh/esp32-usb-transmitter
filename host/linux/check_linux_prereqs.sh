#!/usr/bin/env bash
# Read-only prerequisite checker for generic Linux host deployment.
# Verifies kernel support for WIFI_HID (/dev/uhid), WIFI_USBIP (vhci-hcd + usbip),
# HID Multi-Touch, and LAN mDNS / DNS-SD discovery.
set -euo pipefail

echo "=== Kernel ==="
uname -a

echo ""
echo "=== 1. BLE_HID & WIFI_HID prerequisite: /dev/uhid ==="
if [ -e /dev/uhid ]; then
    ls -l /dev/uhid
    echo "[OK] /dev/uhid present (BLE HOGP + WIFI_HID ready)"
else
    if modprobe -n uhid 2>/dev/null; then
        echo "[WARN] /dev/uhid not loaded yet; run: sudo modprobe uhid"
    else
        echo "[MISS] uhid kernel module not found (CONFIG_UHID needed for BLE HOGP & WIFI_HID)"
    fi
fi

echo ""
echo "=== 2. WIFI_USBIP prerequisite: vhci-hcd + usbip CLI ==="
if lsmod | grep -q '^vhci_hcd'; then
    echo "[OK] vhci-hcd already loaded"
elif modprobe -n vhci-hcd 2>/dev/null; then
    echo "[OK] vhci-hcd module available (load with: sudo modprobe vhci-hcd)"
else
    echo "[MISS] vhci-hcd kernel module not found (CONFIG_USBIP_CORE & CONFIG_USBIP_VHCI_HCD needed)"
fi

if command -v usbip >/dev/null 2>&1; then
    echo "[OK] usbip CLI found: $(command -v usbip)"
else
    echo "[MISS] usbip CLI missing (install: sudo apt install linux-tools-generic or usbip)"
fi

echo ""
echo "=== 3. HID Multi-Touch kernel driver ==="
if lsmod | grep -q '^hid_multitouch' || modprobe -n hid-multitouch 2>/dev/null; then
    echo "[OK] hid-multitouch driver available"
else
    echo "[INFO] Check built-in HID_MULTITOUCH via /proc/config.gz if present"
fi

echo ""
echo "=== 4. LAN mDNS / DNS-SD discovery (UDP 5353, 224.0.0.251) ==="
if command -v python3 >/dev/null 2>&1; then
    echo "[OK] python3 found: $(python3 --version) (built-in stdlib mDNS discovery ready)"
else
    echo "[MISS] python3 not found"
fi
if command -v avahi-browse >/dev/null 2>&1; then
    echo "[OK] avahi-browse available (optional CLI inspection: avahi-browse -rt _uhid._tcp _usbip._tcp)"
else
    echo "[INFO] avahi-browse not installed (optional; host/linux/mdns_discover.py works without avahi)"
fi
