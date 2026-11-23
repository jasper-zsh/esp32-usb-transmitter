#!/usr/bin/env python3
"""
Linux USB/IP auto-attach daemon for ESP32-S3-GEEK WIFI_USBIP mode.

Listens for ESP32 UDP discovery beacons (port 3241) or polls a fixed --host,
automatically loads vhci-hcd and attaches exported busid (e.g. 1-1) via `usbip attach`,
and cleanly detaches stale ports when ESP32 switches modes or disconnects.

Zero third-party dependencies (Python 3 stdlib only).
"""

from __future__ import annotations

import argparse
import logging
import re
import signal
import socket
import subprocess
import sys
import time
from typing import Optional, Tuple

LOG = logging.getLogger("usbip_attach")

DEFAULT_USBIP_PORT = 3240
DEFAULT_BEACON_PORT = 3241


def parse_usbip_beacon(line: str) -> Optional[Tuple[str, int, str, str]]:
    """Parse 'ESP32-USBTX|v1|usbip|<ip>|<port>|<busid>|<vid:pid>|<prod>'."""
    parts = line.strip().split("|")
    if len(parts) >= 7 and parts[0] == "ESP32-USBTX" and parts[1] == "v1" and parts[2] == "usbip":
        try:
            return parts[3], int(parts[4]), parts[5], parts[6]
        except ValueError:
            return None
    return None


def find_attached_port(host: str, busid: str) -> Optional[str]:
    """Return vhci port number (e.g. '00') if (host, busid) is already attached."""
    proc = subprocess.run(["usbip", "port"], capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        return None
    current_port = None
    for line in proc.stdout.splitlines():
        m_port = re.match(r"^Port\s+(\d+):", line.strip())
        if m_port:
            current_port = m_port.group(1)
            continue
        if current_port is not None and f"usbip://{host}:" in line and f"/{busid}" in line:
            return current_port
    return None


def detach_port(port_num: str) -> None:
    LOG.info("Detaching stale USB/IP port %s", port_num)
    subprocess.run(["usbip", "detach", "-p", port_num], check=False)


def attach_device(host: str, port: int, busid: str) -> bool:
    cmd = ["usbip", "--tcp-port", str(port), "attach", "-r", host, "-b", busid]
    LOG.info("Running: %s", " ".join(cmd))
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if proc.returncode == 0:
        LOG.info("Successfully attached %s:%d/%s", host, port, busid)
        return True
    LOG.warning("usbip attach failed (rc=%d): %s", proc.returncode, proc.stderr.strip())
    return False


def main() -> int:
    parser = argparse.ArgumentParser(description="Linux auto-attach daemon for ESP32-S3 USB/IP")
    parser.add_argument("--host", default="", help="Fixed ESP32 IP (empty = UDP auto-discover)")
    parser.add_argument("--port", type=int, default=DEFAULT_USBIP_PORT, help="USB/IP TCP port (3240)")
    parser.add_argument("--busid", default="1-1", help="Expected busid when --host is fixed")
    parser.add_argument(
        "--beacon-port", type=int, default=DEFAULT_BEACON_PORT, help="UDP beacon port (3241)"
    )
    args = parser.parse_args()

    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s [%(name)s] %(message)s")

    running = True

    def _stop(signum, frame):
        nonlocal running
        running = False

    signal.signal(signal.SIGINT, _stop)
    signal.signal(signal.SIGTERM, _stop)

    subprocess.run(["modprobe", "vhci-hcd"], check=False)

    if args.host:
        while running:
            if find_attached_port(args.host, args.busid) is None:
                attach_device(args.host, args.port, args.busid)
            time.sleep(3.0)
        return 0

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("", args.beacon_port))
    sock.settimeout(3.0)
    LOG.info("Listening for ESP32 USB/IP UDP beacons on port %d...", args.beacon_port)

    last_host = ""
    last_busid = ""
    while running:
        try:
            data, _ = sock.recvfrom(512)
        except socket.timeout:
            continue
        parsed = parse_usbip_beacon(data.decode("utf-8", errors="replace"))
        if parsed is None:
            continue
        host, tcp_port, busid, vidpid = parsed
        if busid == "none":
            if last_host and last_busid:
                p = find_attached_port(last_host, last_busid)
                if p is not None:
                    detach_port(p)
            continue
        last_host, last_busid = host, busid
        if find_attached_port(host, busid) is None:
            LOG.info("Discovered ESP32 USB/IP device %s (%s) at %s:%d", busid, vidpid, host, tcp_port)
            attach_device(host, tcp_port, busid)

    sock.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
