#!/usr/bin/env python3
"""
Generic Linux USB/IP auto-attach daemon for ESP32-S3-GEEK WIFI_USBIP mode.

Discovers ESP32-S3-GEEK on the LAN via standard mDNS / DNS-SD (`_usbip._tcp.local.`)
or polls a fixed --host, automatically loads `vhci-hcd`, attaches exported busid (e.g. `1-1`)
via `usbip attach`, and cleanly detaches stale ports when the USB device is unplugged or the
ESP32 switches modes / emits an mDNS goodbye packet (TTL=0).

Zero third-party dependencies (Python 3 stdlib only).
"""

from __future__ import annotations

import argparse
import logging
import re
import signal
import subprocess
import sys
import time
from typing import Dict, Optional, Tuple

from mdns_discover import SERVICE_USBIP, DiscoveredService, MdnsBrowser

LOG = logging.getLogger("usbip_attach")

DEFAULT_USBIP_PORT = 3240
DEFAULT_MDNS_SERVICE = SERVICE_USBIP
ATTACH_GRACE_S = 5.0
SUBPROCESS_TIMEOUT_S = 8.0


def parse_usbip_port_output(stdout: str, host: str, busid: str) -> Optional[str]:
    """Parse `usbip port` stdout and return vhci port number (e.g. '00') if attached."""
    current_port = None
    for line in stdout.splitlines():
        m_port = re.match(r"^Port\s+(\d+):", line.strip())
        if m_port:
            current_port = m_port.group(1)
            continue
        if current_port is not None and f"usbip://{host}:" in line and f"/{busid}" in line:
            return current_port
    return None


def find_attached_port(host: str, busid: str) -> Optional[str]:
    """Return vhci port number (e.g. '00') if (host, busid) is already attached."""
    try:
        proc = subprocess.run(
            ["usbip", "port"],
            capture_output=True,
            text=True,
            timeout=SUBPROCESS_TIMEOUT_S,
            check=False,
        )
    except subprocess.TimeoutExpired:
        LOG.warning("usbip port timed out after %.1fs", SUBPROCESS_TIMEOUT_S)
        return None
    if proc.returncode != 0:
        return None
    return parse_usbip_port_output(proc.stdout, host, busid)


def detach_port(port_num: str) -> None:
    LOG.info("Detaching stale USB/IP port %s", port_num)
    try:
        subprocess.run(
            ["usbip", "detach", "-p", port_num],
            timeout=SUBPROCESS_TIMEOUT_S,
            check=False,
        )
    except subprocess.TimeoutExpired:
        LOG.warning("usbip detach -p %s timed out", port_num)


def attach_device(host: str, port: int, busid: str) -> bool:
    cmd = ["usbip", "--tcp-port", str(port), "attach", "-r", host, "-b", busid]
    LOG.info("Running: %s", " ".join(cmd))
    try:
        proc = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            timeout=SUBPROCESS_TIMEOUT_S,
            check=False,
        )
    except subprocess.TimeoutExpired:
        LOG.warning("usbip attach timed out after %.1fs for %s:%d/%s", SUBPROCESS_TIMEOUT_S, host, port, busid)
        return False
    if proc.returncode == 0:
        LOG.info("Successfully attached %s:%d/%s", host, port, busid)
        return True
    LOG.warning("usbip attach failed (rc=%d): %s", proc.returncode, proc.stderr.strip())
    return False


def reconcile_discovered_services(
    services: list[DiscoveredService],
    tracked: Dict[str, Tuple[str, str, float]],
    find_port_fn=find_attached_port,
    attach_fn=attach_device,
    detach_fn=detach_port,
    now: Optional[float] = None,
    attach_grace_s: float = ATTACH_GRACE_S,
) -> None:
    """
    Reconcile live mDNS `_usbip._tcp.local.` records against local `vhci-hcd` attachments.

    `tracked` maps `instance_key -> (ip, busid, last_attach_ts)` for currently attached services.
    """
    t = time.monotonic() if now is None else now
    active_keys = set()

    for svc in services:
        key = svc.instance.lower()
        active_keys.add(key)

        if not svc.usb_attached or svc.busid in ("", "none"):
            prev = tracked.pop(key, None)
            if prev is not None:
                p = find_port_fn(prev[0], prev[1])
                if p is not None:
                    detach_fn(p)
            continue

        # If IP or busid changed for this instance, detach previous stale port first
        prev = tracked.get(key)
        if prev is not None and (prev[0], prev[1]) != (svc.ip, svc.busid):
            p = find_port_fn(prev[0], prev[1])
            if p is not None:
                detach_fn(p)
            tracked.pop(key, None)
            prev = None

        # Respect kernel vhci_hcd enumeration grace period after an attach attempt so rapid
        # mDNS announcements cannot trigger a duplicate `usbip attach` while port is initializing.
        if prev is not None and (t - prev[2]) < attach_grace_s:
            continue

        if find_port_fn(svc.ip, svc.busid) is None:
            LOG.info(
                "Discovered %s (%s) USB/IP device %s (%s:%s '%s') at %s:%d",
                svc.name,
                svc.hostname,
                svc.busid,
                svc.vid,
                svc.pid,
                svc.product,
                svc.ip,
                svc.port,
            )
            attach_fn(svc.ip, svc.port, svc.busid)
            # Record timestamp even on transient failure to rate-limit retries
            tracked[key] = (svc.ip, svc.busid, t)
        else:
            tracked[key] = (svc.ip, svc.busid, prev[2] if prev is not None else 0.0)

    # Detach any tracked service that disappeared (mDNS goodbye TTL=0 or expired TTL)
    for gone_key in list(tracked.keys()):
        if gone_key not in active_keys:
            ip, busid, _ts = tracked.pop(gone_key)
            p = find_port_fn(ip, busid)
            if p is not None:
                LOG.info("mDNS service %s disappeared; detaching %s/%s", gone_key, ip, busid)
                detach_fn(p)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Linux USB/IP auto-attach daemon for ESP32-S3 (mDNS / DNS-SD auto-discovery)"
    )
    parser.add_argument(
        "--host", default="", help="Fixed ESP32 IP or .local hostname (empty = mDNS auto-discover)"
    )
    parser.add_argument("--port", type=int, default=DEFAULT_USBIP_PORT, help="USB/IP TCP port (3240)")
    parser.add_argument("--busid", default="1-1", help="Expected busid when --host is fixed")
    parser.add_argument(
        "--service",
        default=DEFAULT_MDNS_SERVICE,
        help=f"DNS-SD service type (default: {DEFAULT_MDNS_SERVICE})",
    )
    parser.add_argument(
        "--device-id",
        default="",
        help="Optional 4-hex ESP32 device ID filter (matches TXT id=xxxx)",
    )
    parser.add_argument(
        "--iface", default="", help="Optional local IPv4 address for mDNS multicast"
    )
    parser.add_argument(
        "--query-interval",
        type=float,
        default=5.0,
        help="Active mDNS refresh query interval in seconds (default: 5.0)",
    )
    parser.add_argument("--verbose", action="store_true", help="Enable debug logging")
    args = parser.parse_args()

    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(asctime)s %(levelname)s [%(name)s] %(message)s",
    )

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

    tracked: Dict[str, Tuple[str, str, float]] = {}
    with MdnsBrowser(iface=args.iface) as browser:
        LOG.info("Browsing mDNS %s for ESP32 USB/IP devices...", args.service)
        next_query = 0.0
        while running:
            now = time.monotonic()
            if now >= next_query:
                browser.send_query(args.service)
                next_query = now + max(1.0, args.query_interval)

            browser.poll(timeout_s=0.5)
            services = browser.services(args.service, device_id=args.device_id)
            reconcile_discovered_services(services, tracked)

    return 0


if __name__ == "__main__":
    sys.exit(main())
