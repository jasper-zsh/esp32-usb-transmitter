#!/usr/bin/env python3
"""
Pure Python 3 stdlib mDNS / DNS-SD (RFC 6762 / RFC 6763) discovery module & CLI.

Zero third-party dependencies. Coexists cleanly with avahi-daemon / systemd-resolved /
macOS mDNSResponder via SO_REUSEADDR + SO_REUSEPORT, with automatic fallback to
RFC 6762 unicast-response (QU) queries on an ephemeral port if port 5353 cannot be bound.

Default ESP32-S3-GEEK services:
  - _usbip._tcp.local.  (WIFI USB/IP server, TCP 3240)
  - _uhid._tcp.local.   (WIFI HID server, TCP 5555)
  - _http._tcp.local.   (Embedded Web config UI, TCP 80)
"""

from __future__ import annotations

import argparse
import dataclasses
import logging
import socket
import struct
import subprocess
import sys
import time
from typing import Dict, List, Optional, Sequence, Set, Tuple

LOG = logging.getLogger("mdns_discover")

MDNS_ADDR = "224.0.0.251"
MDNS_PORT = 5353

SERVICE_USBIP = "_usbip._tcp.local"
SERVICE_UHID = "_uhid._tcp.local"
SERVICE_HTTP = "_http._tcp.local"

DNS_TYPE_A = 1
DNS_TYPE_PTR = 12
DNS_TYPE_TXT = 16
DNS_TYPE_SRV = 33
DNS_TYPE_ANY = 255

DNS_CLASS_IN = 1
DNS_CLASS_QU = 0x8001  # Unicast-response bit (RFC 6762 §5.4)
DNS_CLASS_FLUSH = 0x8000


def normalize_service_type(service_type: str) -> str:
    """Normalize a DNS-SD service type to lowercase without trailing dot, ending in .local."""
    s = service_type.strip().rstrip(".")
    if not s:
        return ""
    if not s.lower().endswith(".local"):
        s = f"{s}.local"
    return s.lower()


def encode_dns_name(name: str) -> bytes:
    """Encode a DNS domain name into RFC 1035 wire format (uncompressed)."""
    cleaned = name.strip().rstrip(".")
    if not cleaned:
        return b"\x00"
    out = bytearray()
    for label in cleaned.split("."):
        raw = label.encode("utf-8")
        if not raw or len(raw) > 63:
            raise ValueError(f"invalid DNS label: {label!r}")
        out.append(len(raw))
        out.extend(raw)
    out.append(0)
    return bytes(out)


def decode_dns_name(pkt: bytes, offset: int) -> Tuple[str, int]:
    """Decode an RFC 1035 DNS name (supporting compression pointers) safely."""
    labels: List[str] = []
    pos = offset
    next_offset: Optional[int] = None
    jumps = 0
    pkt_len = len(pkt)

    while True:
        if pos >= pkt_len:
            raise ValueError("truncated DNS name")
        length = pkt[pos]
        if length == 0:
            pos += 1
            if next_offset is None:
                next_offset = pos
            break
        if (length & 0xC0) == 0xC0:
            if pos + 2 > pkt_len:
                raise ValueError("truncated DNS compression pointer")
            ptr = ((length & 0x3F) << 8) | pkt[pos + 1]
            if ptr >= pkt_len:
                raise ValueError(f"out-of-range DNS compression pointer: {ptr}")
            if next_offset is None:
                next_offset = pos + 2
            pos = ptr
            jumps += 1
            if jumps > 32:
                raise ValueError("DNS compression pointer loop")
            continue
        if (length & 0xC0) != 0:
            raise ValueError(f"invalid DNS label header: 0x{length:02x}")
        pos += 1
        if pos + length > pkt_len:
            raise ValueError("truncated DNS label")
        labels.append(pkt[pos : pos + length].decode("utf-8", errors="replace"))
        pos += length

    return ".".join(labels), next_offset if next_offset is not None else pos


def parse_txt_rdata(rdata: bytes) -> Dict[str, str]:
    """Parse RFC 6763 DNS-SD TXT RDATA into a lowercase-key dictionary."""
    result: Dict[str, str] = {}
    pos = 0
    end = len(rdata)
    while pos < end:
        slen = rdata[pos]
        pos += 1
        if pos + slen > end:
            break
        raw = rdata[pos : pos + slen]
        pos += slen
        if not raw:
            continue
        text = raw.decode("utf-8", errors="replace")
        if "=" in text:
            k, v = text.split("=", 1)
            key = k.strip().lower()
            if key and key not in result:
                result[key] = v
        else:
            key = text.strip().lower()
            if key and key not in result:
                result[key] = ""
    return result


def encode_txt_rdata(txt: Dict[str, str]) -> bytes:
    """Encode a key-value dict into RFC 6763 TXT RDATA (empty dict -> single 0x00 byte)."""
    if not txt:
        return b"\x00"
    out = bytearray()
    for k, v in txt.items():
        entry = f"{k}={v}".encode("utf-8")
        if len(entry) > 255:
            entry = entry[:255]
        out.append(len(entry))
        out.extend(entry)
    return bytes(out)


def build_mdns_query(
    questions: Sequence[Tuple[str, int]],
    unicast_response: bool = False,
) -> bytes:
    """Build an RFC 6762 mDNS query packet for one or more (qname, qtype) tuples."""
    header = struct.pack("!HHHHHH", 0, 0, len(questions), 0, 0, 0)
    qclass = DNS_CLASS_QU if unicast_response else DNS_CLASS_IN
    body = bytearray()
    for qname, qtype in questions:
        body.extend(encode_dns_name(qname))
        body.extend(struct.pack("!HH", qtype, qclass))
    return header + bytes(body)


def build_mdns_response(
    service_type: str,
    instance_label: str,
    hostname: str,
    ipv4: str,
    port: int,
    txt: Dict[str, str],
    ttl: int = 120,
) -> bytes:
    """
    Build a standard RFC 6762/6763 mDNS response containing PTR + SRV + TXT + A records.
    Useful for deterministic loopback tests and synthetic responders.
    """
    svc = normalize_service_type(service_type)
    fq_instance = f"{instance_label}.{svc}"
    fq_host = hostname.strip().rstrip(".")
    if not fq_host.lower().endswith(".local"):
        fq_host = f"{fq_host}.local"

    def _rr(name: str, rtype: int, rclass: int, rttl: int, rdata: bytes) -> bytes:
        return encode_dns_name(name) + struct.pack("!HHIH", rtype, rclass, rttl, len(rdata)) + rdata

    ptr_rdata = encode_dns_name(fq_instance)
    srv_rdata = struct.pack("!HHH", 0, 0, port) + encode_dns_name(fq_host)
    txt_rdata = encode_txt_rdata(txt)
    a_rdata = socket.inet_aton(ipv4)

    answers = [
        _rr(svc, DNS_TYPE_PTR, DNS_CLASS_IN, ttl, ptr_rdata),
        _rr(fq_instance, DNS_TYPE_SRV, DNS_CLASS_IN | DNS_CLASS_FLUSH, ttl, srv_rdata),
        _rr(fq_instance, DNS_TYPE_TXT, DNS_CLASS_IN | DNS_CLASS_FLUSH, ttl, txt_rdata),
        _rr(fq_host, DNS_TYPE_A, DNS_CLASS_IN | DNS_CLASS_FLUSH, ttl, a_rdata),
    ]
    header = struct.pack("!HHHHHH", 0, 0x8400, 0, len(answers), 0, 0)
    return header + b"".join(answers)


@dataclasses.dataclass
class DnsRecord:
    name: str
    rtype: int
    rclass: int
    ttl: int
    ptr: Optional[str] = None
    srv: Optional[Tuple[int, int, int, str]] = None  # (priority, weight, port, target)
    txt: Optional[Dict[str, str]] = None
    ipv4: Optional[str] = None


def parse_mdns_packet(pkt: bytes) -> List[DnsRecord]:
    """Parse an mDNS response packet and return all decoded PTR/SRV/TXT/A resource records."""
    if len(pkt) < 12:
        return []
    _txid, flags, qdcount, ancount, nscount, arcount = struct.unpack_from("!HHHHHH", pkt, 0)
    # Only process DNS responses (QR bit = 1)
    if (flags & 0x8000) == 0:
        return []

    pos = 12
    try:
        for _ in range(qdcount):
            _, pos = decode_dns_name(pkt, pos)
            if pos + 4 > len(pkt):
                return []
            pos += 4

        total_rrs = ancount + nscount + arcount
        records: List[DnsRecord] = []
        for _ in range(total_rrs):
            name, pos = decode_dns_name(pkt, pos)
            if pos + 10 > len(pkt):
                break
            rtype, rclass_raw, ttl, rdlength = struct.unpack_from("!HHIH", pkt, pos)
            pos += 10
            if pos + rdlength > len(pkt):
                break
            rdata_off = pos
            rdata = pkt[pos : pos + rdlength]
            pos += rdlength

            rclass = rclass_raw & 0x7FFF
            if rclass != DNS_CLASS_IN:
                continue

            if rtype == DNS_TYPE_PTR:
                target, _ = decode_dns_name(pkt, rdata_off)
                records.append(DnsRecord(name=name, rtype=rtype, rclass=rclass, ttl=ttl, ptr=target))
            elif rtype == DNS_TYPE_SRV and rdlength >= 6:
                prio, weight, port = struct.unpack_from("!HHH", pkt, rdata_off)
                target, _ = decode_dns_name(pkt, rdata_off + 6)
                records.append(
                    DnsRecord(
                        name=name,
                        rtype=rtype,
                        rclass=rclass,
                        ttl=ttl,
                        srv=(prio, weight, port, target),
                    )
                )
            elif rtype == DNS_TYPE_TXT:
                records.append(
                    DnsRecord(
                        name=name,
                        rtype=rtype,
                        rclass=rclass,
                        ttl=ttl,
                        txt=parse_txt_rdata(rdata),
                    )
                )
            elif rtype == DNS_TYPE_A and rdlength == 4:
                ip_str = socket.inet_ntoa(rdata)
                records.append(DnsRecord(name=name, rtype=rtype, rclass=rclass, ttl=ttl, ipv4=ip_str))
        return records
    except ValueError:
        return []


@dataclasses.dataclass
class DiscoveredService:
    service_type: str
    instance: str
    name: str
    hostname: str
    ip: str
    port: int
    txt: Dict[str, str]
    expires_at: float = 0.0

    @property
    def device_id(self) -> str:
        return self.txt.get("id", "").lower()

    @property
    def mode(self) -> str:
        return self.txt.get("mode", "").lower()

    @property
    def usb_attached(self) -> bool:
        return self.txt.get("usb") == "1"

    @property
    def busid(self) -> str:
        return self.txt.get("busid", "none")

    @property
    def vid(self) -> str:
        return self.txt.get("vid", "0000")

    @property
    def pid(self) -> str:
        return self.txt.get("pid", "0000")

    @property
    def product(self) -> str:
        return self.txt.get("product", "")

    @property
    def ifaces(self) -> int:
        try:
            return int(self.txt.get("ifaces", "0"))
        except ValueError:
            return 0


class MdnsCache:
    """In-memory DNS-SD cache with TTL expiry and RFC 6762 goodbye (TTL=0) eviction."""

    def __init__(self) -> None:
        # svc_lower -> {inst_lower: (inst_display, expires_at)}
        self._ptrs: Dict[str, Dict[str, Tuple[str, float]]] = {}
        # inst_lower -> (host_display, port, expires_at)
        self._srvs: Dict[str, Tuple[str, int, float]] = {}
        # inst_lower -> (txt_dict, expires_at)
        self._txts: Dict[str, Tuple[Dict[str, str], float]] = {}
        # host_lower -> (ipv4, expires_at)
        self._addrs: Dict[str, Tuple[str, float]] = {}

    def ingest(
        self,
        records: Sequence[DnsRecord],
        now: Optional[float] = None,
    ) -> Tuple[Set[str], Set[str]]:
        """
        Apply decoded mDNS records to cache.
        Returns (unresolved_instances, unresolved_hosts) for optional follow-up queries.
        """
        t = time.monotonic() if now is None else now
        seen_instances: Set[str] = set()
        seen_hosts: Set[str] = set()

        for rec in records:
            name_l = rec.name.rstrip(".").lower()
            if rec.rtype == DNS_TYPE_PTR and rec.ptr is not None:
                inst_disp = rec.ptr.rstrip(".")
                inst_l = inst_disp.lower()
                bucket = self._ptrs.setdefault(name_l, {})
                if rec.ttl == 0:
                    bucket.pop(inst_l, None)
                    self._srvs.pop(inst_l, None)
                    self._txts.pop(inst_l, None)
                else:
                    bucket[inst_l] = (inst_disp, t + rec.ttl)
                    seen_instances.add(inst_disp)
            elif rec.rtype == DNS_TYPE_SRV and rec.srv is not None:
                _prio, _weight, port, target = rec.srv
                host_disp = target.rstrip(".")
                if rec.ttl == 0:
                    self._srvs.pop(name_l, None)
                    self._txts.pop(name_l, None)
                    for bucket in self._ptrs.values():
                        bucket.pop(name_l, None)
                else:
                    self._srvs[name_l] = (host_disp, port, t + rec.ttl)
                    seen_hosts.add(host_disp)
            elif rec.rtype == DNS_TYPE_TXT and rec.txt is not None:
                if rec.ttl == 0:
                    self._txts.pop(name_l, None)
                else:
                    self._txts[name_l] = (dict(rec.txt), t + rec.ttl)
            elif rec.rtype == DNS_TYPE_A and rec.ipv4 is not None:
                if rec.ttl == 0:
                    self._addrs.pop(name_l, None)
                else:
                    self._addrs[name_l] = (rec.ipv4, t + rec.ttl)

        self.prune(t)

        need_srv_or_txt: Set[str] = set()
        for inst in seen_instances:
            il = inst.lower()
            if il not in self._srvs or il not in self._txts:
                need_srv_or_txt.add(inst)

        need_addr: Set[str] = set()
        for host in seen_hosts:
            if host.lower() not in self._addrs:
                need_addr.add(host)

        return need_srv_or_txt, need_addr

    def prune(self, now: Optional[float] = None) -> None:
        t = time.monotonic() if now is None else now
        for svc_l in list(self._ptrs.keys()):
            bucket = self._ptrs[svc_l]
            for inst_l in list(bucket.keys()):
                if bucket[inst_l][1] <= t:
                    del bucket[inst_l]
            if not bucket:
                del self._ptrs[svc_l]
        for k in [k for k, v in self._srvs.items() if v[2] <= t]:
            del self._srvs[k]
        for k in [k for k, v in self._txts.items() if v[1] <= t]:
            del self._txts[k]
        for k in [k for k, v in self._addrs.items() if v[1] <= t]:
            del self._addrs[k]

    def resolve_services(
        self,
        service_type: str,
        device_id: str = "",
        now: Optional[float] = None,
    ) -> List[DiscoveredService]:
        t = time.monotonic() if now is None else now
        self.prune(t)
        svc_l = normalize_service_type(service_type)
        want_id = device_id.strip().lower()
        out: List[DiscoveredService] = []

        # Collect instances registered via PTR, plus any SRV whose suffix matches svc_l
        # (handles unsolicited TXT/SRV updates where PTR wasn't re-sent).
        candidates: Dict[str, Tuple[str, float]] = dict(self._ptrs.get(svc_l, {}))
        suffix = f".{svc_l}"
        for inst_l, (_host, _port, srv_exp) in self._srvs.items():
            if inst_l.endswith(suffix) and inst_l not in candidates:
                # Only promote SRV-only entry if it was not explicitly goodbye'd via PTR
                candidates[inst_l] = (inst_l, srv_exp)

        for inst_l, (inst_disp, ptr_exp) in candidates.items():
            srv = self._srvs.get(inst_l)
            if srv is None:
                continue
            host_disp, port, srv_exp = srv
            addr = self._addrs.get(host_disp.lower())
            if addr is None:
                continue
            ip_str, addr_exp = addr
            txt_entry = self._txts.get(inst_l)
            txt = dict(txt_entry[0]) if txt_entry is not None else {}

            short_name = inst_disp
            if short_name.lower().endswith(suffix):
                short_name = short_name[: -len(suffix)]

            svc_obj = DiscoveredService(
                service_type=svc_l,
                instance=inst_disp,
                name=short_name,
                hostname=host_disp,
                ip=ip_str,
                port=port,
                txt=txt,
                expires_at=min(ptr_exp, srv_exp, addr_exp),
            )
            if want_id and svc_obj.device_id != want_id:
                continue
            out.append(svc_obj)

        out.sort(key=lambda s: (s.hostname.lower(), s.ip, s.port))
        return out


def _detect_local_ipv4_addrs() -> List[str]:
    """Best-effort enumeration of non-loopback local IPv4 addresses for multi-NIC multicast join."""
    addrs: List[str] = []
    try:
        proc = subprocess.run(
            ["ip", "-4", "-o", "addr", "show", "scope", "global"],
            capture_output=True,
            text=True,
            timeout=1.5,
            check=False,
        )
        if proc.returncode == 0:
            for line in proc.stdout.splitlines():
                parts = line.split()
                if "inet" in parts:
                    idx = parts.index("inet")
                    if idx + 1 < len(parts):
                        ip = parts[idx + 1].split("/", 1)[0]
                        if ip and not ip.startswith("127.") and ip not in addrs:
                            addrs.append(ip)
    except OSError:
        pass
    return addrs


class MdnsBrowser:
    """
    Lightweight pure-stdlib mDNS / DNS-SD browser supporting both one-shot discovery
    and continuous listening for unsolicited announcements & goodbye packets.
    """

    def __init__(
        self,
        iface: str = "",
        group: str = MDNS_ADDR,
        port: int = MDNS_PORT,
        bind_host: str = "",
        use_multicast: bool = True,
    ) -> None:
        self.iface = iface.strip()
        self.group = group
        self.port = port
        self.bind_host = bind_host
        self.use_multicast = use_multicast
        self.cache = MdnsCache()
        self._sock: Optional[socket.socket] = None
        self._unicast_fallback = False
        self._tx_ifaces: List[str] = []

    def open(self) -> None:
        if self._sock is not None:
            return
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        if hasattr(socket, "SO_REUSEPORT"):
            try:
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
            except OSError:
                pass

        if self.use_multicast:
            try:
                sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 255)
                sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
            except OSError:
                pass

            try:
                sock.bind((self.bind_host, self.port))
                self._unicast_fallback = False
            except OSError as exc:
                LOG.warning(
                    "Could not bind UDP :%d (%s); falling back to ephemeral QU mDNS socket",
                    self.port,
                    exc,
                )
                sock.bind((self.bind_host, 0))
                self._unicast_fallback = True

            join_ifaces = [self.iface] if self.iface else _detect_local_ipv4_addrs()
            joined_any = False
            for ip in join_ifaces:
                try:
                    mreq = socket.inet_aton(self.group) + socket.inet_aton(ip)
                    sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, mreq)
                    self._tx_ifaces.append(ip)
                    joined_any = True
                except OSError:
                    continue
            if not joined_any:
                try:
                    mreq = struct.pack("=4sl", socket.inet_aton(self.group), socket.INADDR_ANY)
                    sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, mreq)
                except OSError as exc:
                    LOG.debug("IP_ADD_MEMBERSHIP(INADDR_ANY) failed: %s", exc)
        else:
            # Unicast loopback mode (used by deterministic host tests)
            sock.bind((self.bind_host or "127.0.0.1", 0))
            self._unicast_fallback = True

        self._sock = sock

    def close(self) -> None:
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None

    def __enter__(self) -> "MdnsBrowser":
        self.open()
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def _send_raw(self, payload: bytes) -> None:
        if self._sock is None:
            return
        if self.use_multicast and self._tx_ifaces:
            for ip in self._tx_ifaces:
                try:
                    self._sock.setsockopt(
                        socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(ip)
                    )
                    self._sock.sendto(payload, (self.group, self.port))
                except OSError:
                    continue
        else:
            try:
                self._sock.sendto(payload, (self.group, self.port))
            except OSError as exc:
                LOG.debug("mDNS sendto(%s:%d) failed: %s", self.group, self.port, exc)

    def send_query(self, service_type: str, unicast: Optional[bool] = None) -> None:
        svc = normalize_service_type(service_type)
        use_qu = self._unicast_fallback if unicast is None else unicast
        pkt = build_mdns_query([(svc, DNS_TYPE_PTR)], unicast_response=use_qu)
        self._send_raw(pkt)

    def poll(self, timeout_s: float = 0.5) -> bool:
        """
        Wait up to timeout_s for an mDNS packet, ingest it into cache, and issue any
        follow-up SRV/TXT/A queries needed. Returns True if a valid response was processed.
        """
        if self._sock is None:
            self.open()
        assert self._sock is not None
        self._sock.settimeout(max(0.01, timeout_s))
        try:
            data, _addr = self._sock.recvfrom(4096)
        except socket.timeout:
            self.cache.prune()
            return False
        except OSError:
            return False

        records = parse_mdns_packet(data)
        if not records:
            return False

        need_insts, need_hosts = self.cache.ingest(records)
        if need_insts or need_hosts:
            follow_qs: List[Tuple[str, int]] = []
            for inst in need_insts:
                follow_qs.append((inst, DNS_TYPE_SRV))
                follow_qs.append((inst, DNS_TYPE_TXT))
            for host in need_hosts:
                follow_qs.append((host, DNS_TYPE_A))
            self._send_raw(build_mdns_query(follow_qs, unicast_response=self._unicast_fallback))
        return True

    def services(self, service_type: str, device_id: str = "") -> List[DiscoveredService]:
        return self.cache.resolve_services(service_type, device_id=device_id)


def discover_services(
    service_type: str,
    timeout_s: float = 3.0,
    device_id: str = "",
    iface: str = "",
    stop_early: bool = False,
    group: str = MDNS_ADDR,
    port: int = MDNS_PORT,
    use_multicast: bool = True,
) -> List[DiscoveredService]:
    """Query the LAN for `service_type` over mDNS / DNS-SD and return matching services."""
    svc = normalize_service_type(service_type)
    with MdnsBrowser(
        iface=iface, group=group, port=port, use_multicast=use_multicast
    ) as browser:
        deadline = time.monotonic() + timeout_s
        next_query = 0.0
        while True:
            now = time.monotonic()
            remaining = deadline - now
            if remaining <= 0:
                break
            if now >= next_query:
                browser.send_query(svc)
                next_query = now + 1.0
            browser.poll(min(remaining, 0.25))
            if stop_early:
                found = browser.services(svc, device_id=device_id)
                if found:
                    return found
        return browser.services(svc, device_id=device_id)


def discover_first(
    service_type: str,
    timeout_s: float = 4.0,
    device_id: str = "",
    iface: str = "",
    group: str = MDNS_ADDR,
    port: int = MDNS_PORT,
    use_multicast: bool = True,
) -> Optional[DiscoveredService]:
    """Return the first matching service discovered over mDNS / DNS-SD, or None on timeout."""
    found = discover_services(
        service_type=service_type,
        timeout_s=timeout_s,
        device_id=device_id,
        iface=iface,
        stop_early=True,
        group=group,
        port=port,
        use_multicast=use_multicast,
    )
    return found[0] if found else None


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Discover ESP32-S3-GEEK USB/HID/HTTP services on the LAN via mDNS / DNS-SD"
    )
    parser.add_argument(
        "--service",
        default="all",
        help="Service type (e.g. _uhid._tcp.local, _usbip._tcp.local, _http._tcp.local, or 'all')",
    )
    parser.add_argument("--device-id", default="", help="Filter by 4-hex ESP32 device id (TXT id=)")
    parser.add_argument("--iface", default="", help="Local IPv4 interface address for multicast")
    parser.add_argument("--timeout", type=float, default=3.0, help="Discovery window in seconds")
    parser.add_argument("--verbose", action="store_true", help="Enable debug logs")
    args = parser.parse_args()

    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(asctime)s %(levelname)s [%(name)s] %(message)s",
    )

    targets = (
        [SERVICE_USBIP, SERVICE_UHID, SERVICE_HTTP]
        if args.service.lower() == "all"
        else [normalize_service_type(args.service)]
    )

    with MdnsBrowser(iface=args.iface) as browser:
        deadline = time.monotonic() + args.timeout
        next_query = 0.0
        while True:
            now = time.monotonic()
            remaining = deadline - now
            if remaining <= 0:
                break
            if now >= next_query:
                for svc in targets:
                    browser.send_query(svc)
                next_query = now + 1.0
            browser.poll(min(remaining, 0.25))

        total = 0
        for svc in targets:
            items = browser.services(svc, device_id=args.device_id)
            for item in items:
                total += 1
                txt_str = " ".join(f"{k}={v}" for k, v in sorted(item.txt.items()))
                print(
                    f"{item.service_type:<18} {item.name:<28} "
                    f"{item.hostname} ({item.ip}:{item.port})  {txt_str}"
                )
        if total == 0:
            print("No matching mDNS services found.")
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
