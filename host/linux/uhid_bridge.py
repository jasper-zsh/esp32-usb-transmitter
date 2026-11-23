#!/usr/bin/env python3
"""
Generic Linux /dev/uhid bridge daemon for ESP32-S3-GEEK WIFI_HID mode.

Auto-discovers ESP32-S3-GEEK on the LAN via standard mDNS / DNS-SD (`_uhid._tcp.local.`),
connects over TCP (default port 5555), receives arbitrary USB HID interfaces (exact VID/PID,
Report Descriptor up to 4096B, Input Reports, bidirectional GET_REPORT / SET_REPORT), and
injects them directly into Linux kernel /dev/uhid (e.g. hid-multitouch -> /dev/input/eventX).

Zero third-party dependencies (Python 3 stdlib only).
"""

from __future__ import annotations

import argparse
import errno
import logging
import os
import select
import signal
import socket
import struct
import sys
import threading
import time
from typing import Callable, Dict, Optional, Tuple

from mdns_discover import SERVICE_UHID, DiscoveredService, discover_first

LOG = logging.getLogger("uhid_bridge")

# Wire protocol constants matching main/uhid_proto.h
UHID_PROTO_MAGIC = b"UH"
UHID_PROTO_VERSION = 1
UHID_PROTO_HEADER_FMT = "<2sBBI"
UHID_PROTO_HEADER_SIZE = 8
UHID_PROTO_MAX_PAYLOAD = 4096

MSG_DEV_ATTACH = 0x01
MSG_DEV_DETACH = 0x02
MSG_INPUT_REPORT = 0x03
MSG_OUTPUT_REPORT = 0x04
MSG_GET_REPORT_REQ = 0x05
MSG_GET_REPORT_RSP = 0x06
MSG_PING = 0x07
MSG_PONG = 0x08

# Linux UAPI include/uapi/linux/uhid.h constants & packed event structures
UHID_DESTROY = 1
UHID_START = 2
UHID_STOP = 3
UHID_OPEN = 4
UHID_CLOSE = 5
UHID_OUTPUT = 6
UHID_GET_REPORT = 9
UHID_GET_REPORT_REPLY = 10
UHID_CREATE2 = 11
UHID_INPUT2 = 12
UHID_SET_REPORT = 13
UHID_SET_REPORT_REPLY = 14

BUS_USB = 0x0003
UHID_DATA_MAX = 4096
UHID_EVENT_SIZE = 4380  # sizeof(struct uhid_event)

DEFAULT_TCP_PORT = 5555
DEFAULT_MDNS_SERVICE = SERVICE_UHID


def pack_wire_frame(msg_type: int, payload: bytes = b"") -> bytes:
    if len(payload) > UHID_PROTO_MAX_PAYLOAD:
        raise ValueError(f"payload too large: {len(payload)}")
    hdr = struct.pack(
        UHID_PROTO_HEADER_FMT,
        UHID_PROTO_MAGIC,
        UHID_PROTO_VERSION,
        msg_type,
        len(payload),
    )
    return hdr + payload


def unpack_wire_header(data: bytes) -> Tuple[int, int]:
    if len(data) != UHID_PROTO_HEADER_SIZE:
        raise ValueError("short header")
    magic, version, msg_type, payload_len = struct.unpack(UHID_PROTO_HEADER_FMT, data)
    if magic != UHID_PROTO_MAGIC or version != UHID_PROTO_VERSION:
        raise ValueError(f"bad header magic={magic!r} ver={version}")
    if payload_len > UHID_PROTO_MAX_PAYLOAD:
        raise ValueError(f"payload too large: {payload_len}")
    return msg_type, payload_len


def parse_dev_attach_payload(payload: bytes) -> dict:
    """Decode MSG_DEV_ATTACH payload: iface(1) vid(2) pid(2) bcd(2) nlen(1) name rlen(2) rdesc."""
    if len(payload) < 10:
        raise ValueError("attach payload too short")
    iface, vid, pid, bcd, nlen = struct.unpack_from("<BHHHB", payload, 0)
    off = 8
    if off + nlen + 2 > len(payload):
        raise ValueError("attach name truncated")
    name = payload[off : off + nlen].decode("utf-8", errors="replace")
    off += nlen
    (rlen,) = struct.unpack_from("<H", payload, off)
    off += 2
    if off + rlen > len(payload):
        raise ValueError("attach rdesc truncated")
    rdesc = payload[off : off + rlen]
    return {
        "iface": iface,
        "vid": vid,
        "pid": pid,
        "bcd": bcd,
        "name": name,
        "rdesc": rdesc,
    }


def pack_uhid_create2(
    name: str,
    phys: str,
    uniq: str,
    vid: int,
    pid: int,
    version: int,
    rdesc: bytes,
    bus: int = BUS_USB,
    country: int = 0,
) -> bytes:
    if len(rdesc) > UHID_DATA_MAX:
        raise ValueError("rdesc exceeds 4096 bytes")
    return struct.pack(
        "<I128s64s64sHHIIII4096s",
        UHID_CREATE2,
        name.encode("utf-8", errors="replace")[:127],
        phys.encode("utf-8", errors="replace")[:63],
        uniq.encode("utf-8", errors="replace")[:63],
        len(rdesc),
        bus,
        vid,
        pid,
        version,
        country,
        rdesc,
    )


def pack_uhid_input2(report: bytes) -> bytes:
    if len(report) > UHID_DATA_MAX:
        raise ValueError("input report exceeds 4096 bytes")
    return struct.pack("<IH4096s", UHID_INPUT2, len(report), report)


def pack_uhid_destroy() -> bytes:
    return struct.pack("<I", UHID_DESTROY)


def pack_uhid_get_report_reply(req_id: int, err: int, data: bytes) -> bytes:
    return struct.pack("<IIHH4096s", UHID_GET_REPORT_REPLY, req_id, err, len(data), data)


def pack_uhid_set_report_reply(req_id: int, err: int) -> bytes:
    return struct.pack("<IIH", UHID_SET_REPORT_REPLY, req_id, err)


class KernelUhidDevice:
    """Manages one virtual HID device backed by /dev/uhid."""

    def __init__(
        self,
        info: dict,
        on_output: Callable[[int, int, int, bytes], None],
        on_get_report: Callable[[int, int, int, int], None],
        uhid_path: str = "/dev/uhid",
    ):
        self.iface = info["iface"]
        self.on_output = on_output
        self.on_get_report = on_get_report
        self._closed = False
        self._lock = threading.Lock()
        self.fd = os.open(uhid_path, os.O_RDWR | os.O_NONBLOCK)

        dev_name = f"{info['name'] or 'ESP32-USB-HID'} (if{self.iface})"
        phys = f"esp32-wifi-hid/if{self.iface}"
        uniq = f"{info['vid']:04x}:{info['pid']:04x}:{self.iface}"
        ev = pack_uhid_create2(
            name=dev_name,
            phys=phys,
            uniq=uniq,
            vid=info["vid"],
            pid=info["pid"],
            version=info["bcd"],
            rdesc=info["rdesc"],
        )
        os.write(self.fd, ev)
        LOG.info(
            "Created /dev/uhid device iface=%d %04x:%04x '%s' (rdesc=%dB)",
            self.iface,
            info["vid"],
            info["pid"],
            dev_name,
            len(info["rdesc"]),
        )

        self._reader = threading.Thread(
            target=self._read_loop, name=f"uhid-if{self.iface}", daemon=True
        )
        self._reader.start()

    def send_input(self, data: bytes) -> None:
        with self._lock:
            if self._closed:
                return
            try:
                os.write(self.fd, pack_uhid_input2(data))
            except OSError as exc:
                LOG.warning("UHID_INPUT2 write error (iface=%d): %s", self.iface, exc)

    def reply_get_report(self, req_id: int, err: int, data: bytes) -> None:
        with self._lock:
            if self._closed:
                return
            try:
                os.write(self.fd, pack_uhid_get_report_reply(req_id, err, data))
            except OSError as exc:
                LOG.warning("UHID_GET_REPORT_REPLY error (iface=%d): %s", self.iface, exc)

    def _read_loop(self) -> None:
        while not self._closed:
            try:
                rlist, _, _ = select.select([self.fd], [], [], 0.25)
                if not rlist:
                    continue
                raw = os.read(self.fd, UHID_EVENT_SIZE)
                if len(raw) < 4:
                    continue
                (ev_type,) = struct.unpack_from("<I", raw, 0)
                if ev_type == UHID_OUTPUT and len(raw) >= 4 + UHID_DATA_MAX + 3:
                    data_buf, size, rtype = struct.unpack_from("<4096sHB", raw, 4)
                    payload = data_buf[:size]
                    rnum = payload[0] if payload else 0
                    self.on_output(self.iface, rtype, rnum, payload)
                elif ev_type == UHID_SET_REPORT and len(raw) >= 12:
                    req_id, rnum, rtype, size = struct.unpack_from("<IBBH", raw, 4)
                    payload = raw[12 : 12 + size]
                    self.on_output(self.iface, rtype, rnum, payload)
                    with self._lock:
                        if not self._closed:
                            os.write(self.fd, pack_uhid_set_report_reply(req_id, 0))
                elif ev_type == UHID_GET_REPORT and len(raw) >= 10:
                    req_id, rnum, rtype = struct.unpack_from("<IBB", raw, 4)
                    self.on_get_report(self.iface, req_id, rnum, rtype)
            except OSError as exc:
                if exc.errno in (errno.EAGAIN, errno.EINTR):
                    continue
                if not self._closed:
                    LOG.warning("UHID read loop error (iface=%d): %s", self.iface, exc)
                break

    def destroy(self) -> None:
        with self._lock:
            if self._closed:
                return
            self._closed = True
            try:
                os.write(self.fd, pack_uhid_destroy())
            except OSError:
                pass
            try:
                os.close(self.fd)
            except OSError:
                pass
        LOG.info("Destroyed /dev/uhid device iface=%d", self.iface)


def recv_exact(sock: socket.socket, n: int) -> Optional[bytes]:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            return None
        buf.extend(chunk)
    return bytes(buf)


class UhidBridgeClient:
    """Connects to ESP32-S3 WIFI_HID TCP server and manages virtual UHID devices."""

    def __init__(
        self,
        device_factory: Optional[Callable] = None,
        ping_interval_s: float = 3.0,
    ):
        self._device_factory = device_factory or KernelUhidDevice
        self._ping_interval_s = ping_interval_s
        self._devices: Dict[int, KernelUhidDevice] = {}
        self._tx_lock = threading.Lock()
        self._sock: Optional[socket.socket] = None
        self._stop_ev = threading.Event()

    def stop(self) -> None:
        self._stop_ev.set()
        with self._tx_lock:
            if self._sock is not None:
                try:
                    self._sock.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass

    def _send_frame(self, msg_type: int, payload: bytes = b"") -> None:
        frame = pack_wire_frame(msg_type, payload)
        with self._tx_lock:
            if self._sock is None:
                return
            try:
                self._sock.sendall(frame)
            except OSError as exc:
                LOG.warning("TCP send failed: %s", exc)

    def _on_kernel_output(self, iface: int, rtype: int, rnum: int, data: bytes) -> None:
        payload = struct.pack("<BBB", iface, rtype, rnum) + data
        self._send_frame(MSG_OUTPUT_REPORT, payload)

    def _on_kernel_get_report(self, iface: int, req_id: int, rnum: int, rtype: int) -> None:
        payload = struct.pack("<BIBB", iface, req_id, rnum, rtype)
        self._send_frame(MSG_GET_REPORT_REQ, payload)

    def _destroy_all_devices(self) -> None:
        for dev in list(self._devices.values()):
            dev.destroy()
        self._devices.clear()

    def _ping_loop(self, sock: socket.socket, done_ev: threading.Event) -> None:
        seq = 0
        while not done_ev.wait(self._ping_interval_s):
            seq = (seq + 1) & 0xFFFFFFFF
            self._send_frame(MSG_PING, struct.pack("<I", seq))

    def run_session(self, host: str, port: int) -> None:
        LOG.info("Connecting to ESP32 WIFI_HID at %s:%d ...", host, port)
        sock = socket.create_connection((host, port), timeout=5.0)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        sock.settimeout(12.0)

        with self._tx_lock:
            self._sock = sock

        done_ev = threading.Event()
        pinger = threading.Thread(target=self._ping_loop, args=(sock, done_ev), daemon=True)
        pinger.start()

        LOG.info("Connected to ESP32 WIFI_HID %s:%d", host, port)
        try:
            while not self._stop_ev.is_set():
                hdr = recv_exact(sock, UHID_PROTO_HEADER_SIZE)
                if hdr is None:
                    break
                msg_type, plen = unpack_wire_header(hdr)
                payload = recv_exact(sock, plen) if plen > 0 else b""
                if payload is None:
                    break
                self._handle_message(msg_type, payload)
        except (OSError, ValueError) as exc:
            LOG.warning("Session ended (%s:%d): %s", host, port, exc)
        finally:
            done_ev.set()
            with self._tx_lock:
                self._sock = None
            try:
                sock.close()
            except OSError:
                pass
            self._destroy_all_devices()
            LOG.info("Disconnected from %s:%d; all virtual HID devices destroyed", host, port)

    def _handle_message(self, msg_type: int, payload: bytes) -> None:
        if msg_type == MSG_DEV_ATTACH:
            info = parse_dev_attach_payload(payload)
            iface = info["iface"]
            if iface in self._devices:
                self._devices[iface].destroy()
            self._devices[iface] = self._device_factory(
                info, self._on_kernel_output, self._on_kernel_get_report
            )
        elif msg_type == MSG_DEV_DETACH and len(payload) >= 1:
            iface = payload[0]
            dev = self._devices.pop(iface, None)
            if dev is not None:
                dev.destroy()
        elif msg_type == MSG_INPUT_REPORT and len(payload) >= 2:
            iface = payload[0]
            dev = self._devices.get(iface)
            if dev is not None:
                dev.send_input(payload[1:])
        elif msg_type == MSG_GET_REPORT_RSP and len(payload) >= 7:
            iface, req_id, err = struct.unpack_from("<BIH", payload, 0)
            dev = self._devices.get(iface)
            if dev is not None:
                dev.reply_get_report(req_id, err, payload[7:])
        elif msg_type == MSG_PING and len(payload) >= 4:
            self._send_frame(MSG_PONG, payload[:4])
        elif msg_type == MSG_PONG:
            pass


def discover_esp32_hid(
    service_type: str = DEFAULT_MDNS_SERVICE,
    timeout_s: float = 4.0,
    device_id: str = "",
    iface: str = "",
) -> Optional[DiscoveredService]:
    """Discover an ESP32-S3-GEEK WIFI_HID bridge via standard mDNS / DNS-SD."""
    return discover_first(
        service_type=service_type,
        timeout_s=timeout_s,
        device_id=device_id,
        iface=iface,
    )


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Linux /dev/uhid bridge daemon for ESP32-S3 WIFI_HID (mDNS / DNS-SD auto-discovery)"
    )
    parser.add_argument(
        "--host", default="", help="Fixed ESP32 IP or .local hostname (empty = mDNS auto-discover)"
    )
    parser.add_argument("--port", type=int, default=DEFAULT_TCP_PORT, help="ESP32 TCP port (5555)")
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
    parser.add_argument("--verbose", action="store_true", help="Enable debug logging")
    args = parser.parse_args()

    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(asctime)s %(levelname)s [%(name)s] %(message)s",
    )

    client = UhidBridgeClient()

    def _sig_handler(signum, frame):
        LOG.info("Received signal %d, shutting down...", signum)
        client.stop()

    signal.signal(signal.SIGINT, _sig_handler)
    signal.signal(signal.SIGTERM, _sig_handler)

    logged_searching = False
    while not client._stop_ev.is_set():
        target_host = args.host
        target_port = args.port
        if not target_host:
            if not logged_searching:
                LOG.info("Searching for ESP32 WIFI_HID via mDNS (%s)...", args.service)
                logged_searching = True
            else:
                LOG.debug("Still searching for ESP32 WIFI_HID via mDNS (%s)...", args.service)
            svc = discover_esp32_hid(
                service_type=args.service,
                timeout_s=4.0,
                device_id=args.device_id,
                iface=args.iface,
            )
            if svc is None:
                continue
            logged_searching = False
            target_host, target_port = svc.ip, svc.port
            LOG.info(
                "Discovered %s (%s) at %s:%d (usb=%s %s:%s '%s')",
                svc.name,
                svc.hostname,
                target_host,
                target_port,
                svc.usb_attached,
                svc.vid,
                svc.pid,
                svc.product,
            )
        try:
            client.run_session(target_host, target_port)
        except OSError as exc:
            LOG.warning("Connect failed (%s:%d): %s", target_host, target_port, exc)
        if not client._stop_ev.is_set():
            time.sleep(2.0)

    return 0


if __name__ == "__main__":
    sys.exit(main())
