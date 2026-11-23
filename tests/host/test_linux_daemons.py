#!/usr/bin/env python3
"""Host unit, mDNS / DNS-SD, and TCP loopback tests for Linux host daemons."""

import os
import socket
import struct
import sys
import threading
import time
import unittest

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.join(REPO_ROOT, "host", "linux"))

import mdns_discover as md
import uhid_bridge as ub
import usbip_auto_attach as ua


class FakeUhidDevice:
    def __init__(self, info, on_output, on_get_report):
        self.info = info
        self.on_output = on_output
        self.on_get_report = on_get_report
        self.inputs = []
        self.get_replies = []
        self.destroyed = False
        self.got_input_ev = threading.Event()
        self.got_reply_ev = threading.Event()

    def send_input(self, data: bytes) -> None:
        self.inputs.append(data)
        self.got_input_ev.set()

    def reply_get_report(self, req_id: int, err: int, data: bytes) -> None:
        self.get_replies.append((req_id, err, data))
        self.got_reply_ev.set()

    def destroy(self) -> None:
        self.destroyed = True


class TestLinuxDaemons(unittest.TestCase):
    def test_linux_uhid_uapi_struct_sizes(self):
        # Exact packed sizes per Linux include/uapi/linux/uhid.h (ARM64 & x86_64)
        c2 = ub.pack_uhid_create2(
            "TouchScreen", "esp32/if0", "27c0:0859:0", 0x27C0, 0x0859, 0x0150, b"\x05\x0d"
        )
        self.assertEqual(len(c2), 4376)
        self.assertEqual(struct.unpack_from("<I", c2, 0)[0], ub.UHID_CREATE2)
        self.assertEqual(struct.unpack_from("<HH", c2, 4 + 128 + 64 + 64), (2, ub.BUS_USB))

        in2 = ub.pack_uhid_input2(b"\x0d" + bytes(53))
        self.assertEqual(len(in2), 4102)
        self.assertEqual(struct.unpack_from("<IH", in2, 0), (ub.UHID_INPUT2, 54))

        self.assertEqual(len(ub.pack_uhid_destroy()), 4)
        self.assertEqual(len(ub.pack_uhid_get_report_reply(7, 0, b"\x0a\x0f")), 4108)
        self.assertEqual(len(ub.pack_uhid_set_report_reply(8, 0)), 10)

    def test_mdns_wire_codec_and_compression(self):
        # Build a packet with DNS compression pointer: "_uhid._tcp.local" at offset 12,
        # and PTR pointing to "ESP32-A1B2" + pointer 0xC00C.
        q = md.build_mdns_query([(md.SERVICE_UHID, md.DNS_TYPE_PTR)], unicast_response=True)
        self.assertEqual(struct.unpack_from("!HHHHHH", q, 0), (0, 0, 1, 0, 0, 0))
        qname, off = md.decode_dns_name(q, 12)
        self.assertEqual(qname, "_uhid._tcp.local")
        qtype, qclass = struct.unpack_from("!HH", q, off)
        self.assertEqual((qtype, qclass), (md.DNS_TYPE_PTR, md.DNS_CLASS_QU))

        # Pointer loop protection must fail cleanly without hanging
        bad_pkt = b"\x00" * 12 + b"\xC0\x0C"
        with self.assertRaises(ValueError):
            md.decode_dns_name(bad_pkt, 12)

        # Synthetic compressed PTR response
        svc_wire = md.encode_dns_name("_uhid._tcp.local")
        ptr_rdata = b"\x0aESP32-A1B2\xC0\x0C"
        pkt = (
            struct.pack("!HHHHHH", 0, 0x8400, 0, 1, 0, 0)
            + svc_wire
            + struct.pack("!HHIH", md.DNS_TYPE_PTR, md.DNS_CLASS_IN, 120, len(ptr_rdata))
            + ptr_rdata
        )
        recs = md.parse_mdns_packet(pkt)
        self.assertEqual(len(recs), 1)
        self.assertEqual(recs[0].name, "_uhid._tcp.local")
        self.assertEqual(recs[0].ptr, "ESP32-A1B2._uhid._tcp.local")

    def test_mdns_cache_resolve_update_and_goodbye(self):
        cache = md.MdnsCache()
        now = 1000.0

        pkt_hid = md.build_mdns_response(
            service_type=md.SERVICE_UHID,
            instance_label="ESP32 USB Transmitter A1B2",
            hostname="esp32-usbtx-a1b2.local",
            ipv4="192.168.10.42",
            port=5555,
            txt={
                "v": "1",
                "mode": "hid",
                "proto": "uhid-v1",
                "id": "a1b2",
                "usb": "1",
                "ifaces": "3",
                "vid": "27c0",
                "pid": "0859",
                "product": "TouchScreen",
            },
            ttl=120,
        )
        need_inst, need_host = cache.ingest(md.parse_mdns_packet(pkt_hid), now=now)
        self.assertEqual(need_inst, set())
        self.assertEqual(need_host, set())

        found = cache.resolve_services(md.SERVICE_UHID, now=now + 1.0)
        self.assertEqual(len(found), 1)
        svc = found[0]
        self.assertEqual(svc.ip, "192.168.10.42")
        self.assertEqual(svc.port, 5555)
        self.assertEqual(svc.hostname, "esp32-usbtx-a1b2.local")
        self.assertEqual(svc.device_id, "a1b2")
        self.assertTrue(svc.usb_attached)
        self.assertEqual(svc.ifaces, 3)
        self.assertEqual((svc.vid, svc.pid, svc.product), ("27c0", "0859", "TouchScreen"))

        # Device ID filter
        self.assertEqual(len(cache.resolve_services(md.SERVICE_UHID, device_id="a1b2", now=now + 1.0)), 1)
        self.assertEqual(len(cache.resolve_services(md.SERVICE_UHID, device_id="ffff", now=now + 1.0)), 0)

        # Goodbye packet (PTR ttl=0) must immediately evict the service
        goodbye = (
            struct.pack("!HHHHHH", 0, 0x8400, 0, 1, 0, 0)
            + md.encode_dns_name(md.SERVICE_UHID)
            + struct.pack(
                "!HHIH",
                md.DNS_TYPE_PTR,
                md.DNS_CLASS_IN,
                0,
                len(md.encode_dns_name("ESP32 USB Transmitter A1B2._uhid._tcp.local")),
            )
            + md.encode_dns_name("ESP32 USB Transmitter A1B2._uhid._tcp.local")
        )
        cache.ingest(md.parse_mdns_packet(goodbye), now=now + 2.0)
        self.assertEqual(cache.resolve_services(md.SERVICE_UHID, now=now + 2.0), [])

    def test_mdns_udp_loopback_discovery_for_uhid_and_usbip(self):
        # Mock ESP32 mDNS responder on localhost ephemeral UDP port
        responder = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        responder.bind(("127.0.0.1", 0))
        resp_port = responder.getsockname()[1]
        responder.settimeout(2.0)
        stop_ev = threading.Event()

        def responder_loop():
            while not stop_ev.is_set():
                try:
                    data, peer = responder.recvfrom(2048)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if len(data) < 12:
                    continue
                qname, _ = md.decode_dns_name(data, 12)
                if qname.lower() == md.SERVICE_UHID:
                    rsp = md.build_mdns_response(
                        service_type=md.SERVICE_UHID,
                        instance_label="ESP32 USB Transmitter BEEF",
                        hostname="esp32-usbtx-beef.local",
                        ipv4="192.168.50.88",
                        port=5555,
                        txt={"v": "1", "mode": "hid", "id": "beef", "usb": "1", "vid": "27c0", "pid": "0859"},
                    )
                    responder.sendto(rsp, peer)
                elif qname.lower() == md.SERVICE_USBIP:
                    rsp = md.build_mdns_response(
                        service_type=md.SERVICE_USBIP,
                        instance_label="ESP32 USB Transmitter BEEF",
                        hostname="esp32-usbtx-beef.local",
                        ipv4="192.168.50.88",
                        port=3240,
                        txt={
                            "v": "1",
                            "mode": "usbip",
                            "id": "beef",
                            "usb": "1",
                            "busid": "1-1",
                            "vid": "27c0",
                            "pid": "0859",
                            "product": "TouchScreen",
                        },
                    )
                    responder.sendto(rsp, peer)

        t = threading.Thread(target=responder_loop, daemon=True)
        t.start()
        try:
            hid_svc = md.discover_first(
                md.SERVICE_UHID,
                timeout_s=2.0,
                group="127.0.0.1",
                port=resp_port,
                use_multicast=False,
            )
            self.assertIsNotNone(hid_svc)
            self.assertEqual((hid_svc.ip, hid_svc.port, hid_svc.device_id), ("192.168.50.88", 5555, "beef"))

            usbip_svc = md.discover_first(
                md.SERVICE_USBIP,
                timeout_s=2.0,
                group="127.0.0.1",
                port=resp_port,
                use_multicast=False,
            )
            self.assertIsNotNone(usbip_svc)
            self.assertEqual(
                (usbip_svc.ip, usbip_svc.port, usbip_svc.busid, usbip_svc.product),
                ("192.168.50.88", 3240, "1-1", "TouchScreen"),
            )
        finally:
            stop_ev.set()
            responder.close()
            t.join(timeout=2.0)

    def test_usbip_reconcile_attach_detach_and_goodbye(self):
        attached = {}  # (host, busid) -> port_num
        events = []

        def fake_find(host, busid):
            return attached.get((host, busid))

        def fake_attach(host, port, busid):
            events.append(("attach", host, port, busid))
            attached[(host, busid)] = "00"
            return True

        def fake_detach(port_num):
            events.append(("detach", port_num))
            for k, v in list(attached.items()):
                if v == port_num:
                    del attached[k]

        tracked = {}
        svc_attached = md.DiscoveredService(
            service_type=md.SERVICE_USBIP,
            instance="ESP32 USB Transmitter A1B2._usbip._tcp.local",
            name="ESP32 USB Transmitter A1B2",
            hostname="esp32-usbtx-a1b2.local",
            ip="192.168.10.42",
            port=3240,
            txt={"v": "1", "mode": "usbip", "id": "a1b2", "usb": "1", "busid": "1-1", "vid": "27c0", "pid": "0859"},
        )
        # 1. USB attached -> auto-attach
        ua.reconcile_discovered_services(
            [svc_attached], tracked, fake_find, fake_attach, fake_detach, now=100.0
        )
        self.assertEqual(events, [("attach", "192.168.10.42", 3240, "1-1")])

        # 2. Rapid mDNS packet 100ms later while kernel vhci_hcd is still initializing
        #    (find_port temporarily returns None) -> MUST NOT spawn duplicate attach
        ua.reconcile_discovered_services(
            [svc_attached], tracked, lambda _h, _b: None, fake_attach, fake_detach, now=100.1
        )
        self.assertEqual(len(events), 1)

        # 3. After grace window, port is visible -> idempotent, no duplicate attach
        ua.reconcile_discovered_services(
            [svc_attached], tracked, fake_find, fake_attach, fake_detach, now=110.0
        )
        self.assertEqual(len(events), 1)

        # 4. USB unplugged (TXT usb=0, busid=none) -> auto-detach
        svc_detached = md.DiscoveredService(
            service_type=md.SERVICE_USBIP,
            instance=svc_attached.instance,
            name=svc_attached.name,
            hostname=svc_attached.hostname,
            ip="192.168.10.42",
            port=3240,
            txt={"v": "1", "mode": "usbip", "id": "a1b2", "usb": "0", "busid": "none"},
        )
        ua.reconcile_discovered_services(
            [svc_detached], tracked, fake_find, fake_attach, fake_detach, now=111.0
        )
        self.assertEqual(events[-1], ("detach", "00"))

        # 5. Re-attach then mDNS goodbye (service disappears) -> auto-detach
        ua.reconcile_discovered_services(
            [svc_attached], tracked, fake_find, fake_attach, fake_detach, now=112.0
        )
        self.assertEqual(events[-1], ("attach", "192.168.10.42", 3240, "1-1"))
        ua.reconcile_discovered_services(
            [], tracked, fake_find, fake_attach, fake_detach, now=113.0
        )
        self.assertEqual(events[-1], ("detach", "00"))

    def test_uhid_bridge_tcp_loopback_roundtrip(self):
        created = []

        def factory(info, on_output, on_get_report):
            dev = FakeUhidDevice(info, on_output, on_get_report)
            created.append(dev)
            return dev

        # Start fake ESP32 WIFI_HID server on ephemeral localhost port
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", 0))
        port = srv.getsockname()[1]
        srv.listen(1)

        rdesc = bytes([0x05, 0x0D, 0x09, 0x04]) * 176  # 704 bytes
        sample_report = bytes([0x0D]) + bytes(range(53))
        server_got_get_req = []

        def server_fn():
            conn, _ = srv.accept()
            try:
                name = b"TouchScreen"
                attach_payload = (
                    struct.pack("<BHHHB", 0, 0x27C0, 0x0859, 0x0150, len(name))
                    + name
                    + struct.pack("<H", len(rdesc))
                    + rdesc
                )
                conn.sendall(ub.pack_wire_frame(ub.MSG_DEV_ATTACH, attach_payload))
                conn.sendall(ub.pack_wire_frame(ub.MSG_INPUT_REPORT, bytes([0]) + sample_report))

                # Wait for GET_REPORT_REQ from client
                conn.settimeout(3.0)
                while True:
                    hdr = ub.recv_exact(conn, ub.UHID_PROTO_HEADER_SIZE)
                    if not hdr:
                        break
                    mtype, plen = ub.unpack_wire_header(hdr)
                    pl = ub.recv_exact(conn, plen) if plen else b""
                    if mtype == ub.MSG_GET_REPORT_REQ:
                        iface, req_id, rnum, rtype = struct.unpack("<BIBB", pl)
                        server_got_get_req.append((iface, req_id, rnum, rtype))
                        rsp = struct.pack("<BIH", iface, req_id, 0) + b"\x0a\x0f"
                        conn.sendall(ub.pack_wire_frame(ub.MSG_GET_REPORT_RSP, rsp))
                        time.sleep(0.15)
                        break
            finally:
                conn.close()
                srv.close()

        st = threading.Thread(target=server_fn, daemon=True)
        st.start()

        client = ub.UhidBridgeClient(device_factory=factory, ping_interval_s=10.0)
        ct = threading.Thread(target=client.run_session, args=("127.0.0.1", port), daemon=True)
        ct.start()

        # Wait until client creates virtual device and receives first input report
        deadline = time.monotonic() + 3.0
        while not created and time.monotonic() < deadline:
            time.sleep(0.02)
        self.assertEqual(len(created), 1)
        dev = created[0]
        self.assertTrue(dev.got_input_ev.wait(2.0))
        self.assertEqual(dev.info["vid"], 0x27C0)
        self.assertEqual(dev.info["pid"], 0x0859)
        self.assertEqual(len(dev.info["rdesc"]), 704)
        self.assertEqual(dev.inputs[0], sample_report)

        # Simulate kernel UHID_GET_REPORT(req_id=99, rnum=0x0A, rtype=FEATURE)
        dev.on_get_report(0, 99, 0x0A, 0)
        self.assertTrue(dev.got_reply_ev.wait(2.0))
        self.assertEqual(server_got_get_req, [(0, 99, 0x0A, 0)])
        self.assertEqual(dev.get_replies, [(99, 0, b"\x0a\x0f")])

        # Server closes socket -> client must destroy virtual device cleanly (no stuck touches!)
        ct.join(timeout=3.0)
        self.assertFalse(ct.is_alive())
        self.assertTrue(dev.destroyed)


if __name__ == "__main__":
    unittest.main(verbosity=2)
