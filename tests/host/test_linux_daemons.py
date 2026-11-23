#!/usr/bin/env python3
"""Host unit & TCP loopback tests for Linux host daemons (uhid_bridge.py & usbip_auto_attach.py)."""

import os
import socket
import struct
import sys
import threading
import time
import unittest

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.join(REPO_ROOT, "host", "linux"))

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
        c2 = ub.pack_uhid_create2("TouchScreen", "esp32/if0", "27c0:0859:0", 0x27C0, 0x0859, 0x0150, b"\x05\x0d")
        self.assertEqual(len(c2), 4376)
        self.assertEqual(struct.unpack_from("<I", c2, 0)[0], ub.UHID_CREATE2)
        self.assertEqual(struct.unpack_from("<HH", c2, 4 + 128 + 64 + 64), (2, ub.BUS_USB))

        in2 = ub.pack_uhid_input2(b"\x0d" + bytes(53))
        self.assertEqual(len(in2), 4102)
        self.assertEqual(struct.unpack_from("<IH", in2, 0), (ub.UHID_INPUT2, 54))

        self.assertEqual(len(ub.pack_uhid_destroy()), 4)
        self.assertEqual(len(ub.pack_uhid_get_report_reply(7, 0, b"\x0a\x0f")), 4108)
        self.assertEqual(len(ub.pack_uhid_set_report_reply(8, 0)), 10)

    def test_beacon_parsers(self):
        self.assertEqual(
            ub.parse_beacon("ESP32-USBTX|v1|hid|192.168.10.42|5555|1-1|27c0:0859|TouchScreen\n"),
            ("192.168.10.42", 5555),
        )
        self.assertIsNone(
            ub.parse_beacon("ESP32-USBTX|v1|usbip|192.168.10.42|3240|1-1|27c0:0859|TouchScreen\n")
        )
        self.assertEqual(
            ua.parse_usbip_beacon("ESP32-USBTX|v1|usbip|192.168.10.42|3240|1-1|27c0:0859|TouchScreen\n"),
            ("192.168.10.42", 3240, "1-1", "27c0:0859"),
        )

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
