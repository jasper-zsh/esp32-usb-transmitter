package mdns

import (
	"context"
	"encoding/binary"
	"net"
	"testing"
	"time"
)

func TestWireCodecAndCompression(t *testing.T) {
	q, err := BuildQuery([]Question{{Name: ServiceUHID, QType: TypePTR}}, true)
	if err != nil {
		t.Fatalf("BuildQuery failed: %v", err)
	}
	if got := binary.BigEndian.Uint16(q[4:6]); got != 1 {
		t.Fatalf("qdcount=%d want 1", got)
	}
	qname, off, err := DecodeDNSName(q, 12)
	if err != nil {
		t.Fatalf("DecodeDNSName failed: %v", err)
	}
	if qname != ServiceUHID {
		t.Fatalf("qname=%q want %q", qname, ServiceUHID)
	}
	qtype := binary.BigEndian.Uint16(q[off : off+2])
	qclass := binary.BigEndian.Uint16(q[off+2 : off+4])
	if qtype != TypePTR || qclass != ClassQU {
		t.Fatalf("qtype=%d qclass=0x%x", qtype, qclass)
	}

	// Compression pointer loop protection
	bad := append(make([]byte, 12), 0xC0, 0x0C)
	if _, _, err := DecodeDNSName(bad, 12); err == nil {
		t.Fatalf("expected error on DNS pointer loop")
	}

	// Synthetic compressed PTR response: "_uhid._tcp.local" at offset 12,
	// PTR rdata "ESP32-A1B2" + pointer 0xC00C.
	svcWire, _ := EncodeDNSName(ServiceUHID)
	ptrRdata := append([]byte{10}, []byte("ESP32-A1B2")...)
	ptrRdata = append(ptrRdata, 0xC0, 0x0C)

	pkt := make([]byte, 12)
	binary.BigEndian.PutUint16(pkt[2:4], 0x8400)
	binary.BigEndian.PutUint16(pkt[6:8], 1)
	pkt = append(pkt, svcWire...)
	var rr [10]byte
	binary.BigEndian.PutUint16(rr[0:2], TypePTR)
	binary.BigEndian.PutUint16(rr[2:4], ClassIN)
	binary.BigEndian.PutUint32(rr[4:8], 120)
	binary.BigEndian.PutUint16(rr[8:10], uint16(len(ptrRdata)))
	pkt = append(pkt, rr[:]...)
	pkt = append(pkt, ptrRdata...)

	recs := ParsePacket(pkt)
	if len(recs) != 1 {
		t.Fatalf("len(recs)=%d want 1", len(recs))
	}
	if recs[0].Name != ServiceUHID || recs[0].PTR != "ESP32-A1B2._uhid._tcp.local" {
		t.Fatalf("unexpected record: %+v", recs[0])
	}
}

func TestCacheResolveUpdateAndGoodbye(t *testing.T) {
	cache := NewCache()
	now := time.Unix(1000, 0)

	pkt, err := BuildResponse(
		ServiceUSBIP,
		"ESP32 USB Transmitter 46AC",
		"esp32-usbtx-46ac.local",
		"172.16.0.152",
		3240,
		map[string]string{
			"v":       "1",
			"mode":    "usbip",
			"id":      "46ac",
			"usb":     "1",
			"busid":   "1-1",
			"vid":     "046d",
			"pid":     "c260",
			"product": "G29 Driving Force Racing Wheel",
		},
		120,
	)
	if err != nil {
		t.Fatalf("BuildResponse failed: %v", err)
	}
	needInst, needHost := cache.Ingest(ParsePacket(pkt), now)
	if len(needInst) != 0 || len(needHost) != 0 {
		t.Fatalf("unexpected unresolved: inst=%v host=%v", needInst, needHost)
	}

	svcs := cache.ResolveServices(ServiceUSBIP, "", now)
	if len(svcs) != 1 {
		t.Fatalf("len(svcs)=%d want 1", len(svcs))
	}
	if svcs[0].IP != "172.16.0.152" || svcs[0].Port != 3240 || svcs[0].BusID() != "1-1" || !svcs[0].USBAttached() {
		t.Fatalf("unexpected resolved service: %+v", svcs[0])
	}
	if len(cache.ResolveServices(ServiceUSBIP, "9999", now)) != 0 {
		t.Fatalf("device_id filter did not reject non-matching ID")
	}

	// Goodbye packet (TTL=0) must evict immediately
	bye, _ := BuildResponse(ServiceUSBIP, "ESP32 USB Transmitter 46AC", "esp32-usbtx-46ac.local", "172.16.0.152", 3240, nil, 0)
	cache.Ingest(ParsePacket(bye), now.Add(time.Second))
	if got := cache.ResolveServices(ServiceUSBIP, "", now.Add(time.Second)); len(got) != 0 {
		t.Fatalf("expected goodbye eviction, still got %+v", got)
	}
}

func TestBrowserLoopbackDiscovery(t *testing.T) {
	responder, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 0})
	if err != nil {
		t.Fatalf("listen responder: %v", err)
	}
	defer responder.Close()
	rport := responder.LocalAddr().(*net.UDPAddr).Port

	done := make(chan struct{})
	go func() {
		defer close(done)
		_ = responder.SetReadDeadline(time.Now().Add(3 * time.Second))
		buf := make([]byte, 2048)
		n, peer, err := responder.ReadFromUDP(buf)
		if err != nil || n < 12 {
			return
		}
		rsp, _ := BuildResponse(
			ServiceUSBIP,
			"ESP32 USB Transmitter 46AC",
			"esp32-usbtx-46ac.local",
			"172.16.0.152",
			3240,
			map[string]string{"v": "1", "mode": "usbip", "id": "46ac", "usb": "1", "busid": "1-1"},
			120,
		)
		_, _ = responder.WriteToUDP(rsp, peer)
	}()

	found, err := DiscoverServices(
		context.Background(),
		[]string{ServiceUSBIP},
		2*time.Second,
		"46ac",
		true,
		BrowserOptions{
			Group:        "127.0.0.1",
			Port:         rport,
			BindHost:     "127.0.0.1",
			UseMulticast: false,
		},
	)
	<-done
	if err != nil {
		t.Fatalf("DiscoverServices failed: %v", err)
	}
	if len(found) != 1 || found[0].IP != "172.16.0.152" || found[0].BusID() != "1-1" {
		t.Fatalf("unexpected loopback discovery result: %+v", found)
	}
}
