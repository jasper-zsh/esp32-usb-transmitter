#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "app_types.h"
#include "dns_portal.h"
#include "mdns_service.h"
#include "touch_hid_codec.h"
#include "usbip_proto.h"
#include "wifi_priority.h"

/* Exact 704-byte HID Report Descriptor captured from real wch.cn TouchScreen (27c0:0859) */
#define WCH_FINGER_63B \
    0x09,0x22,0xa1,0x02,0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0x81,0x02, \
    0x95,0x03,0x81,0x01,0x09,0x51,0x75,0x04,0x25,0x0f,0x95,0x01,0x81,0x02,0x05,0x01, \
    0x26,0xff,0x3f,0x75,0x10,0x55,0x0e,0x65,0x11,0x09,0x30,0x35,0x00,0x46,0x79,0x08, \
    0x81,0x02,0x26,0x7f,0x25,0x46,0x8a,0x03,0x09,0x31,0x81,0x02,0x05,0x0d,0xc0

static const uint8_t s_real_wch_touch_rdesc[] = {
    0x05,0x0d,0x09,0x04,0xa1,0x01,0x85,0x0d,0x05,0x0d,
    WCH_FINGER_63B, WCH_FINGER_63B, WCH_FINGER_63B, WCH_FINGER_63B, WCH_FINGER_63B,
    WCH_FINGER_63B, WCH_FINGER_63B, WCH_FINGER_63B, WCH_FINGER_63B, WCH_FINGER_63B,
    0x27,0xff,0xff,0x00,0x00,0x75,0x10,0x95,0x01,0x09,0x56,0x81,0x02,0x09,0x54,0x15,
    0x00,0x25,0x7f,0x95,0x01,0x75,0x08,0x81,0x02,0x85,0x0a,0x09,0x55,0x95,0x01,0x25,
    0x0f,0xb1,0x02,0xc0,0x05,0x0d,0x09,0x0e,0xa1,0x01,0x85,0x21,0x09,0x22,0xa1,0x00,
    0x09,0x52,0x09,0x53,0x15,0x00,0x25,0x0a,0x75,0x08,0x95,0x02,0xb1,0x02,0xc0,0xc0
};

/* Exact 80-byte Interface #2 (Abs Mouse) & 38-byte Interface #1 (Vendor) from 27c0:0859 */
static const uint8_t s_real_wch_mouse_rdesc[] = {
    0x05,0x01,0x09,0x02,0xa1,0x01,0x85,0x07,0x09,0x01,0xa1,0x00,0x05,0x09,0x19,0x01,
    0x29,0x03,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x03,0x81,0x02,0x75,0x01,0x95,0x05,
    0x81,0x03,0x05,0x01,0x09,0x30,0x75,0x10,0x95,0x01,0x55,0x0e,0x65,0x11,0x35,0x00,
    0x46,0x79,0x08,0x26,0xff,0x3f,0x81,0x02,0x09,0x31,0x46,0x8a,0x03,0x26,0x7f,0x25,
    0x81,0x02,0x09,0x38,0x15,0x81,0x25,0x7f,0x75,0x08,0x95,0x01,0x81,0x06,0xc0,0xc0
};

static const uint8_t s_real_wch_vendor_rdesc[] = {
    0x06,0x0a,0xff,0x09,0xff,0xa1,0x01,0x85,0x50,0x09,0xff,0x15,0x00,0x26,0x00,0xff,
    0x75,0x08,0x95,0x3f,0x81,0x06,0x85,0x51,0x09,0xff,0x15,0x00,0x26,0x00,0xff,0x75,
    0x08,0x95,0x3f,0x91,0x06,0xc0
};

static void test_ble_report_map_structure(void)
{
    printf("[TEST] BLE HOGP Report Map bit-level validation (len=%zu bytes)...\n",
           g_ble_hid_report_map_len);
    assert(g_ble_hid_report_map_len <= 512);

    /* Independent HID descriptor item walker verifying collection balance and exact report bit sizes */
    uint32_t in_bits[256] = {0};
    uint32_t out_bits[256] = {0};
    uint32_t feat_bits[256] = {0};

    uint32_t rsize = 0, rcnt = 0;
    uint8_t rid = 0;
    int depth = 0;

    size_t i = 0;
    while (i < g_ble_hid_report_map_len) {
        uint8_t b = g_ble_hid_report_map[i++];
        assert(b != 0xFE);
        uint8_t sz = b & 0x03U;
        if (sz == 3) sz = 4;
        uint8_t btype = (b >> 2) & 0x03U;
        uint8_t btag = (b >> 4) & 0x0FU;
        assert(i + sz <= g_ble_hid_report_map_len);

        uint32_t v = 0;
        for (uint8_t k = 0; k < sz; k++) {
            v |= ((uint32_t)g_ble_hid_report_map[i + k]) << (8U * k);
        }
        i += sz;

        if (btype == 1) {
            if (btag == 7) rsize = v;
            else if (btag == 9) rcnt = v;
            else if (btag == 8) rid = (uint8_t)v;
        } else if (btype == 0) {
            if (btag == 0xA) depth++;
            else if (btag == 0xC) { depth--; assert(depth >= 0); }
            else if (btag == 0x8) in_bits[rid] += rsize * rcnt;
            else if (btag == 0x9) out_bits[rid] += rsize * rcnt;
            else if (btag == 0xB) feat_bits[rid] += rsize * rcnt;
        }
    }
    assert(depth == 0);
    assert(in_bits[BLE_HID_RPT_ID_TOUCH_INPUT] == BLE_HID_TOUCH_FRAME_LEN * 8U);
    assert(feat_bits[BLE_HID_RPT_ID_TOUCH_MAX_FEAT] == 8U);
    assert(feat_bits[BLE_HID_RPT_ID_TOUCH_MODE_FEAT] == 16U);
    assert(in_bits[BLE_HID_RPT_ID_ABS_MOUSE] == BLE_HID_ABS_MOUSE_FRAME_LEN * 8U);
    assert(in_bits[BLE_HID_RPT_ID_MOUSE] == BLE_HID_MOUSE_FRAME_LEN * 8U);
    assert(in_bits[BLE_HID_RPT_ID_KEYBOARD] == BLE_HID_KBD_FRAME_LEN * 8U);
    assert(out_bits[BLE_HID_RPT_ID_KEYBOARD] == 8U);
    printf("  PASS (exact payload sizes: Touch=%uB, MaxFeat=1B, ModeFeat=2B, AbsMouse=%uB, Mouse=%uB, Kbd=%uB)\n",
           BLE_HID_TOUCH_FRAME_LEN, BLE_HID_ABS_MOUSE_FRAME_LEN,
           BLE_HID_MOUSE_FRAME_LEN, BLE_HID_KBD_FRAME_LEN);
}

static void test_wch_descriptor_and_touch_codec(void)
{
    printf("[TEST] Real wch.cn 27c0:0859 descriptor inspection & 10-finger Hybrid BLE transcode...\n");
    assert(sizeof(s_real_wch_touch_rdesc) == 704);

    hid_iface_meta_t meta;
    hid_desc_inspect(s_real_wch_touch_rdesc, sizeof(s_real_wch_touch_rdesc), &meta);
    assert(meta.kind == HID_IFACE_KIND_TOUCHSCREEN);
    assert(meta.has_report_id);
    assert(meta.input_report_id == 0x0D);
    assert(meta.touch_slots == 10);
    assert(meta.logical_max_x == 16383);
    assert(meta.logical_max_y == 9599);
    assert(meta.feat_max_contacts_id == 0x0A);
    assert(meta.feat_dev_mode_id == 0x21);

    hid_iface_meta_t mouse_meta;
    hid_desc_inspect(s_real_wch_mouse_rdesc, sizeof(s_real_wch_mouse_rdesc), &mouse_meta);
    assert(mouse_meta.kind == HID_IFACE_KIND_MOUSE);
    assert(mouse_meta.mouse_is_absolute == true);

    hid_iface_meta_t vendor_meta;
    hid_desc_inspect(s_real_wch_vendor_rdesc, sizeof(s_real_wch_vendor_rdesc), &vendor_meta);
    assert(vendor_meta.kind == HID_IFACE_KIND_OTHER);

    /* Craft a 54-byte Report ID 0x0D with 7 simultaneous fingers */
    uint8_t rpt[54];
    memset(rpt, 0, sizeof(rpt));
    rpt[0] = 0x0D;
    for (int f = 0; f < 7; f++) {
        uint8_t *p = &rpt[1 + f * 5];
        p[0] = (uint8_t)(0x01U | ((f + 1) << 4)); /* tip=1, cid=1..7 */
        uint16_t x = (uint16_t)(1000 + f * 500);
        uint16_t y = (uint16_t)(2000 + f * 300);
        p[1] = (uint8_t)(x & 0xFF);
        p[2] = (uint8_t)(x >> 8);
        p[3] = (uint8_t)(y & 0xFF);
        p[4] = (uint8_t)(y >> 8);
    }
    rpt[51] = 0x34;
    rpt[52] = 0x12; /* scan_time = 0x1234 */
    rpt[53] = 7;

    touch_frame_t tf;
    assert(touch_hid_decode_report(&meta, rpt, sizeof(rpt), &tf));
    assert(tf.count == 7);
    assert(tf.scan_time == 0x1234);
    assert(tf.contacts[0].tip_switch && tf.contacts[0].contact_id == 1 && tf.contacts[0].x == 1000);
    assert(tf.contacts[6].tip_switch && tf.contacts[6].contact_id == 7 && tf.contacts[6].y == 3800);

    /* Encode 7 fingers -> 2 Hybrid BLE frames */
    touch_ble_tracker_t tracker;
    memset(&tracker, 0, sizeof(tracker));
    uint8_t ble[2][BLE_HID_TOUCH_FRAME_LEN];
    size_t nframes = touch_hid_encode_ble_frames(&tracker, &tf, ble);
    assert(nframes == 2);
    assert(ble[0][27] == 7);     /* First frame carries total contact count */
    assert(ble[1][27] == 0);     /* Second frame carries 0 (Hybrid continuation) */
    assert(ble[0][25] == 0x34 && ble[0][26] == 0x12);
    assert(ble[1][25] == 0x34 && ble[1][26] == 0x12);
    assert((ble[0][0] & 0x01) == 1 && (ble[0][0] >> 4) == 1);
    assert((ble[1][5] & 0x01) == 1 && (ble[1][5] >> 4) == 7);

    /* Now lift finger #2 implicitly (omit from next report) and keep only finger #1 */
    memset(rpt, 0, sizeof(rpt));
    rpt[0] = 0x0D;
    rpt[1] = (uint8_t)(0x01U | (1 << 4));
    rpt[2] = (uint8_t)(1050 & 0xFF);
    rpt[3] = (uint8_t)(1050 >> 8);
    rpt[4] = (uint8_t)(2050 & 0xFF);
    rpt[5] = (uint8_t)(2050 >> 8);
    rpt[51] = 0x40;
    rpt[52] = 0x12;
    rpt[53] = 1;
    assert(touch_hid_decode_report(&meta, rpt, sizeof(rpt), &tf));
    nframes = touch_hid_encode_ble_frames(&tracker, &tf, ble);
    assert(nframes == 2);        /* 1 active + 6 synthesized lifts = 7 contacts */
    assert(ble[0][27] == 7);
    assert((ble[0][0] & 0x01) == 1); /* cid 1 still pressed */
    assert((ble[0][5] & 0x01) == 0); /* cid 2 synthesized tip=0 lift */

    /* Simulate USB detach -> release remaining finger #1 */
    uint8_t rel[BLE_HID_TOUCH_FRAME_LEN];
    assert(touch_hid_encode_ble_release_all(&tracker, rel) == 1);
    assert(rel[27] == 1);
    assert((rel[0] & 0x01) == 0 && (rel[0] >> 4) == 1);
    assert(touch_hid_encode_ble_release_all(&tracker, rel) == 0);

    /* Test IF2 Absolute Mouse (Report ID 0x07, 7 bytes) decoding -> BLE AbsMouse + Touch UI frame */
    uint8_t abs_rpt[7] = { 0x07, 0x01, 0x00, 0x20, 0xC0, 0x12, 0x00 }; /* btn=1, X=8192, Y=4800 */
    uint8_t ble_abs[BLE_HID_ABS_MOUSE_FRAME_LEN];
    touch_frame_t abs_tf;
    assert(hid_abs_mouse_decode_report(&mouse_meta, abs_rpt, sizeof(abs_rpt), ble_abs, &abs_tf));
    assert(ble_abs[0] == 0x01);
    assert(((uint16_t)ble_abs[1] | ((uint16_t)ble_abs[2] << 8)) == 8192);
    assert(((uint16_t)ble_abs[3] | ((uint16_t)ble_abs[4] << 8)) == 4800);
    assert(abs_tf.count == 1 && abs_tf.contacts[0].tip_switch && abs_tf.contacts[0].x == 8192 && abs_tf.contacts[0].y == 4800);

    /* Release on IF2 */
    abs_rpt[1] = 0x00;
    assert(hid_abs_mouse_decode_report(&mouse_meta, abs_rpt, sizeof(abs_rpt), ble_abs, &abs_tf));
    assert(ble_abs[0] == 0x00 && abs_tf.reported_contact_cnt == 0 && !abs_tf.contacts[0].tip_switch);

    /* Test TouchScreen primary finger projection -> BLE AbsMouse */
    uint16_t lx = 0, ly = 0;
    assert(touch_hid_decode_report(&meta, rpt, sizeof(rpt), &tf));
    touch_primary_to_ble_abs_mouse(&tf, &lx, &ly, ble_abs);
    assert(ble_abs[0] == 0x01 && lx == 1050 && ly == 2050);
    printf("  PASS\n");
}

static void test_usbip_wire_protocol(void)
{
    printf("[TEST] Linux USB/IP v1.1.1 wire serialization/deserialization...\n");

    usbip_device_info_t dev;
    memset(&dev, 0, sizeof(dev));
    strcpy(dev.path, "/sys/devices/platform/esp32s3-otg/usb1/1-1");
    strcpy(dev.busid, "1-1");
    dev.busnum = 1;
    dev.devnum = 2;
    dev.speed = USBIP_SPEED_FULL;
    dev.idVendor = 0x27C0;
    dev.idProduct = 0x0859;
    dev.bcdDevice = 0x0150;
    dev.bConfigurationValue = 1;
    dev.bNumConfigurations = 1;
    dev.bNumInterfaces = 3;

    usbip_iface_info_t ifaces[3] = {
        { 3, 0, 0, 0 }, { 3, 0, 0, 0 }, { 3, 0, 0, 0 }
    };
    uint8_t buf[512];
    size_t len = usbip_pack_rep_devlist(buf, sizeof(buf), &dev, ifaces, 3);
    assert(len == 12 + 312 + 12);
    assert(buf[0] == 0x01 && buf[1] == 0x11); /* version 0x0111 */
    assert(buf[2] == 0x00 && buf[3] == 0x05); /* OP_REP_DEVLIST */
    assert(buf[11] == 1);                     /* ndev = 1 */
    /* idVendor at 12 + 300 = 312 */
    assert(buf[312] == 0x27 && buf[313] == 0xC0);
    assert(buf[314] == 0x08 && buf[315] == 0x59);

    size_t imp_len = usbip_pack_rep_import(buf, sizeof(buf), 0, &dev);
    assert(imp_len == 8 + 312);
    assert(buf[2] == 0x00 && buf[3] == 0x03); /* OP_REP_IMPORT */

    /* Test USBIP_CMD_SUBMIT unpack with big-endian fields + raw LE setup packet */
    uint8_t submit[USBIP_URB_HEADER_SIZE] = {
        0x00,0x00,0x00,0x01, /* CMD_SUBMIT */
        0x00,0x00,0x00,0x2A, /* seqnum = 42 */
        0x00,0x01,0x00,0x02, /* devid */
        0x00,0x00,0x00,0x01, /* DIR_IN */
        0x00,0x00,0x00,0x00, /* ep = 0 */
        0x00,0x00,0x00,0x00, /* flags */
        0x00,0x00,0x02,0xC0, /* transfer_buffer_length = 704 */
        0,0,0,0, 0,0,0,0, 0,0,0,0,
        0x81,0x06,0x00,0x22,0x00,0x00,0xC0,0x02 /* GET_DESCRIPTOR HID Report 704B */
    };
    usbip_urb_header_t hdr;
    assert(usbip_unpack_urb_header(submit, &hdr));
    assert(hdr.command == USBIP_CMD_SUBMIT);
    assert(hdr.seqnum == 42);
    assert(hdr.direction == USBIP_DIR_IN);
    assert(hdr.ep == 0);
    assert(hdr.u.cmd_submit.transfer_buffer_length == 704);
    assert(hdr.u.cmd_submit.setup[0] == 0x81 && hdr.u.cmd_submit.setup[3] == 0x22);

    uint8_t ret_hdr[USBIP_URB_HEADER_SIZE];
    usbip_pack_ret_submit(ret_hdr, 42, 0x00010002, USBIP_DIR_IN, 0, 0, 704);
    assert(ret_hdr[3] == 0x03 && ret_hdr[7] == 42 && ret_hdr[26] == 0x02 && ret_hdr[27] == 0xC0);

    usbip_pack_ret_unlink(ret_hdr, 43, 0x00010002, USBIP_DIR_IN, 1, USBIP_ERR_ECONNRESET);
    assert(ret_hdr[3] == 0x04 && ret_hdr[7] == 43);
    /* -104 in two's complement BE = 0xFFFFFF98 */
    assert(ret_hdr[20] == 0xFF && ret_hdr[21] == 0xFF && ret_hdr[22] == 0xFF && ret_hdr[23] == 0x98);
    printf("  PASS\n");
}

static void test_wifi_priority_roaming(void)
{
    printf("[TEST] Multi-SSID priority roaming, backoff & hysteresis failback...\n");
    wifi_profile_t profiles[3] = {
        { .priority = 1, .enabled = true, .ssid = "CAR-AP",   .password = "pw1" },
        { .priority = 2, .enabled = true, .ssid = "PHONE-AP", .password = "pw2" },
        { .priority = 2, .enabled = true, .ssid = "HOME-AP",  .password = "pw3" },
    };
    wifi_roam_state_t st;
    wifi_roam_state_init(&st);

    /* P1 visible with weaker RSSI still beats P2 with stronger RSSI */
    wifi_scanned_ap_t aps1[3] = {
        { .ssid = "HOME-AP",  .rssi = -45, .channel = 1 },
        { .ssid = "PHONE-AP", .rssi = -55, .channel = 6 },
        { .ssid = "CAR-AP",   .rssi = -70, .channel = 11 },
    };
    int8_t rssi = 0;
    assert(wifi_roam_select_best(profiles, 3, aps1, 3, &st, 1000, false, &rssi) == 0);
    assert(rssi == -70);

    /* If P1 is in failure backoff, tie between P2 PHONE-AP (-55) and HOME-AP (-45) picks HOME-AP */
    wifi_roam_mark_failure(&st, 0, 1000, 30000);
    assert(wifi_roam_select_best(profiles, 3, aps1, 3, &st, 5000, false, &rssi) == 2);
    assert(rssi == -45);

    /* After backoff expires (now=35000): preemption tests while connected to P2 */
    /* 1. Busy link -> MUST NOT preempt */
    assert(wifi_roam_check_preempt(&st, profiles, 3, 2, aps1, 3, 35000, true, false) == -1);
    /* 2. Weak P1 RSSI (-82 dBm < -75 dBm) -> MUST NOT preempt */
    wifi_scanned_ap_t weak_aps[2] = {
        { .ssid = "HOME-AP", .rssi = -50, .channel = 1 },
        { .ssid = "CAR-AP",  .rssi = -82, .channel = 11 },
    };
    assert(wifi_roam_check_preempt(&st, profiles, 3, 2, weak_aps, 2, 35000, false, false) == -1);
    /* 3. Strong P1 (-68 dBm) requires 2 consecutive hits */
    assert(wifi_roam_check_preempt(&st, profiles, 3, 2, aps1, 3, 36000, false, false) == -1);
    assert(wifi_roam_check_preempt(&st, profiles, 3, 2, aps1, 3, 37000, false, false) == 0);
    /* 4. Forced immediate rescan preempts on 1st hit even if busy */
    assert(wifi_roam_check_preempt(&st, profiles, 3, 2, aps1, 3, 38000, true, true) == 0);
    printf("  PASS\n");
}

static void test_dns_captive_portal_builder(void)
{
    printf("[TEST] Captive Portal DNS reply builder (A, AAAA, HTTPS, malformed packets)...\n");
    const uint8_t ap_ip[4] = {192, 168, 4, 1};
    uint8_t rsp[256];

    /* Standard A query for "captive.apple.com" (ID=0x1234, RD=1, QDCOUNT=1, QTYPE=A, QCLASS=IN) */
    const uint8_t q_a[] = {
        0x12, 0x34, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        7, 'c','a','p','t','i','v','e',
        5, 'a','p','p','l','e',
        3, 'c','o','m', 0,
        0x00, 0x01, /* TYPE A */
        0x00, 0x01  /* CLASS IN */
    };
    int rlen = dns_portal_build_reply(q_a, sizeof(q_a), ap_ip, rsp, sizeof(rsp));
    assert(rlen == (int)sizeof(q_a) + 16);
    assert(rsp[0] == 0x12 && rsp[1] == 0x34);
    assert(rsp[2] == 0x85 && rsp[3] == 0x00); /* QR=1, AA=1, RD=1, RCODE=0 */
    assert(rsp[6] == 0x00 && rsp[7] == 0x01); /* ANCOUNT=1 */
    /* Answer record: pointer 0xC00C, TYPE A, CLASS IN, TTL 60, RDLEN 4, 192.168.4.1 */
    const uint8_t *ans = rsp + sizeof(q_a);
    assert(ans[0] == 0xC0 && ans[1] == 0x0C);
    assert(ans[2] == 0x00 && ans[3] == 0x01);
    assert(ans[4] == 0x00 && ans[5] == 0x01);
    assert(ans[9] == 60 && ans[10] == 0x00 && ans[11] == 0x04);
    assert(ans[12] == 192 && ans[13] == 168 && ans[14] == 4 && ans[15] == 1);

    /* AAAA query (type 28) -> clean NOERROR with ANCOUNT=0 so phone falls back to IPv4 immediately */
    uint8_t q_aaaa[sizeof(q_a)];
    memcpy(q_aaaa, q_a, sizeof(q_a));
    q_aaaa[sizeof(q_aaaa) - 3] = 28; /* TYPE AAAA */
    rlen = dns_portal_build_reply(q_aaaa, sizeof(q_aaaa), ap_ip, rsp, sizeof(rsp));
    assert(rlen == (int)sizeof(q_aaaa));
    assert(rsp[2] == 0x85 && rsp[3] == 0x00);
    assert(rsp[6] == 0x00 && rsp[7] == 0x00); /* ANCOUNT=0 */

    /* HTTPS/SVCB query (type 65) -> clean NOERROR with ANCOUNT=0 */
    uint8_t q_https[sizeof(q_a)];
    memcpy(q_https, q_a, sizeof(q_a));
    q_https[sizeof(q_https) - 3] = 65; /* TYPE HTTPS */
    rlen = dns_portal_build_reply(q_https, sizeof(q_https), ap_ip, rsp, sizeof(rsp));
    assert(rlen == (int)sizeof(q_https));
    assert(rsp[7] == 0x00);

    /* Ignore DNS response packets (QR=1), truncated packets, and invalid label lengths */
    uint8_t q_resp[sizeof(q_a)];
    memcpy(q_resp, q_a, sizeof(q_a));
    q_resp[2] = 0x81;
    assert(dns_portal_build_reply(q_resp, sizeof(q_resp), ap_ip, rsp, sizeof(rsp)) == -1);
    assert(dns_portal_build_reply(q_a, 10, ap_ip, rsp, sizeof(rsp)) == -1);
    assert(dns_portal_build_reply(q_a, sizeof(q_a), ap_ip, rsp, sizeof(q_a) + 8) == -1);

    uint8_t q_bad_label[16] = {0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0,0,0,0,0,0, 40, 'a','b','c'};
    assert(dns_portal_build_reply(q_bad_label, sizeof(q_bad_label), ap_ip, rsp, sizeof(rsp)) == -1);
    printf("  PASS\n");
}

static const char *find_txt_val(const mdns_service_txt_set_t *set, const char *key)
{
    for (size_t i = 0; i < set->count; i++) {
        if (strcmp(set->items[i].key, key) == 0) {
            return set->items[i].value;
        }
    }
    return NULL;
}

static void test_mdns_service_helpers(void)
{
    printf("[TEST] mDNS / DNS-SD identity & TXT record builders (USB/IP, UHID, HTTP)...\n");

    const uint8_t mac[6] = {0x34, 0x85, 0x18, 0x99, 0xA1, 0xB2};
    char host[MDNS_SERVICE_HOSTNAME_MAX];
    char inst[MDNS_SERVICE_INSTANCE_MAX];
    char id_hex[MDNS_SERVICE_ID_MAX];
    mdns_service_format_identity(mac, host, sizeof(host), inst, sizeof(inst), id_hex, sizeof(id_hex));
    assert(strcmp(host, "esp32-usbtx-a1b2") == 0);
    assert(strcmp(inst, "ESP32 USB Transmitter A1B2") == 0);
    assert(strcmp(id_hex, "a1b2") == 0);

    assert(strcmp(mdns_service_type_for_mode(APP_MODE_WIFI_USBIP), "_usbip") == 0);
    assert(strcmp(mdns_service_type_for_mode(APP_MODE_WIFI_HID), "_uhid") == 0);
    assert(mdns_service_type_for_mode(APP_MODE_BLE_HID) == NULL);
    assert(mdns_service_port_for_mode(APP_MODE_WIFI_USBIP) == APP_USBIP_TCP_PORT);
    assert(mdns_service_port_for_mode(APP_MODE_WIFI_HID) == APP_WIFI_HID_TCP_PORT);
    assert(mdns_service_port_for_mode(APP_MODE_BLE_HID) == 0);

    /* Sanitizer trims surrounding whitespace, collapses spaces, drops non-ASCII/control bytes */
    char clean[32];
    mdns_service_sanitize_txt_value("  wch.cn\x01  Touch\tScreen\xC3\xA9  ", clean, sizeof(clean));
    assert(strcmp(clean, "wch.cn TouchScreen") == 0);

    /* WIFI_USBIP attached */
    app_status_t st;
    memset(&st, 0, sizeof(st));
    st.mode = APP_MODE_WIFI_USBIP;
    st.usb_attached = true;
    st.usb_vid = 0x27C0;
    st.usb_pid = 0x0859;
    snprintf(st.usb_product, sizeof(st.usb_product), "  TouchScreen  ");

    mdns_service_txt_set_t txt;
    size_t n = mdns_service_build_bridge_txt(&st, id_hex, &txt);
    assert(n == 8);
    assert(strcmp(find_txt_val(&txt, "v"), "1") == 0);
    assert(strcmp(find_txt_val(&txt, "mode"), "usbip") == 0);
    assert(strcmp(find_txt_val(&txt, "id"), "a1b2") == 0);
    assert(strcmp(find_txt_val(&txt, "usb"), "1") == 0);
    assert(strcmp(find_txt_val(&txt, "busid"), "1-1") == 0);
    assert(strcmp(find_txt_val(&txt, "vid"), "27c0") == 0);
    assert(strcmp(find_txt_val(&txt, "pid"), "0859") == 0);
    assert(strcmp(find_txt_val(&txt, "product"), "TouchScreen") == 0);

    /* WIFI_USBIP detached -> busid=none, usb=0, product omitted */
    st.usb_attached = false;
    n = mdns_service_build_bridge_txt(&st, id_hex, &txt);
    assert(n == 7);
    assert(strcmp(find_txt_val(&txt, "usb"), "0") == 0);
    assert(strcmp(find_txt_val(&txt, "busid"), "none") == 0);
    assert(strcmp(find_txt_val(&txt, "vid"), "0000") == 0);
    assert(find_txt_val(&txt, "product") == NULL);

    /* WIFI_HID attached */
    st.mode = APP_MODE_WIFI_HID;
    st.usb_attached = true;
    st.usb_hid_ifaces = 3;
    n = mdns_service_build_bridge_txt(&st, id_hex, &txt);
    assert(n == 9);
    assert(strcmp(find_txt_val(&txt, "mode"), "hid") == 0);
    assert(strcmp(find_txt_val(&txt, "proto"), "uhid-v1") == 0);
    assert(strcmp(find_txt_val(&txt, "ifaces"), "3") == 0);
    assert(strcmp(find_txt_val(&txt, "product"), "TouchScreen") == 0);

    /* BLE mode -> 0 TXT items */
    st.mode = APP_MODE_BLE_HID;
    assert(mdns_service_build_bridge_txt(&st, id_hex, &txt) == 0);

    /* HTTP TXT */
    assert(mdns_service_build_http_txt(APP_MODE_WIFI_HID, id_hex, &txt) == 3);
    assert(strcmp(find_txt_val(&txt, "path"), "/") == 0);
    assert(strcmp(find_txt_val(&txt, "mode"), "hid") == 0);
    assert(strcmp(find_txt_val(&txt, "id"), "a1b2") == 0);

    printf("  PASS\n");
}

int main(void)
{
    test_ble_report_map_structure();
    test_wch_descriptor_and_touch_codec();
    test_usbip_wire_protocol();
    test_wifi_priority_roaming();
    test_dns_captive_portal_builder();
    test_mdns_service_helpers();
    printf("\nALL C HOST UNIT TESTS PASSED!\n");
    return 0;
}
