package usbip

import (
	"context"
	"encoding/binary"
	"errors"
	"io"
	"net"
	"reflect"
	"testing"
	"time"

	"github.com/jasper-zsh/esp32-usb-transmitter/host/internal/mdns"
)

func TestParsePortOutputLinuxAndWindows(t *testing.T) {
	linuxOut := `Imported USB devices
====================
Port 00: <Port in Use> at Full Speed(12Mbps)
       Logitech, Inc. : G29 Driving Force Racing Wheel (046d:c260)
       1-1 -> usbip://172.16.0.152:3240/1-1
           -> remote bus/dev 001/002
`
	if p, ok := ParsePortOutput(linuxOut, "172.16.0.152", "1-1", false); !ok || p != "00" {
		t.Fatalf("linux parse failed: p=%q ok=%v", p, ok)
	}
	if _, ok := ParsePortOutput(linuxOut, "172.16.0.152", "1-10", false); ok {
		t.Fatalf("must not match busid prefix 1-1 against 1-10")
	}

	winOut := `Imported USB devices
====================
Port 01: device in use at Full Speed(12Mbps)
         Logitech, Inc. : G29 Driving Force Racing Wheel (046d:c260)
           -> usbip://172.16.0.152:3240/1-1
           -> remote bus/dev: 001/002
           -> serial: 
           -> mode: zero-copy
Port 12: device in use at Full Speed(12Mbps)
         TouchScreen (27c0:0859)
           -> usbip://172.16.0.240:3240/1-1
`
	if p, ok := ParsePortOutput(winOut, "172.16.0.152", "1-1", true); !ok || p != "1" {
		t.Fatalf("windows port 01 parse failed: p=%q ok=%v", p, ok)
	}
	if p, ok := ParsePortOutput(winOut, "172.16.0.240", "1-1", true); !ok || p != "12" {
		t.Fatalf("windows port 12 parse failed: p=%q ok=%v", p, ok)
	}
	if _, ok := ParsePortOutput(winOut, "172.16.0.99", "1-1", true); ok {
		t.Fatalf("unexpected match for missing host")
	}
}

func TestBuildAttachArgs(t *testing.T) {
	gotWin := BuildWindowsAttachArgs(3240, "172.16.0.152", "1-1", "low-latency", true)
	wantWin := []string{"--tcp-port", "3240", "attach", "-r", "172.16.0.152", "-b", "1-1", "--once", "--receive-mode", "low-latency"}
	if !reflect.DeepEqual(gotWin, wantWin) {
		t.Fatalf("got %v want %v", gotWin, wantWin)
	}

	gotWinFallback := BuildWindowsAttachArgs(3240, "172.16.0.152", "1-1", "", false)
	wantWinFallback := []string{"--tcp-port", "3240", "attach", "-r", "172.16.0.152", "-b", "1-1"}
	if !reflect.DeepEqual(gotWinFallback, wantWinFallback) {
		t.Fatalf("got %v want %v", gotWinFallback, wantWinFallback)
	}
}

type fakeBackend struct {
	attached map[string]string // "host/busid" -> port
	events   []string
}

func (f *fakeBackend) Name() string                  { return "fake" }
func (f *fakeBackend) Prepare(context.Context) error { return nil }
func (f *fakeBackend) FindAttachedPort(_ context.Context, host, busid string) (string, bool, error) {
	p, ok := f.attached[host+"/"+busid]
	return p, ok, nil
}
func (f *fakeBackend) Attach(_ context.Context, host string, _ int, busid string) error {
	f.attached[host+"/"+busid] = "1"
	f.events = append(f.events, "attach:"+host+"/"+busid)
	return nil
}
func (f *fakeBackend) Detach(_ context.Context, portNum string) error {
	for k, v := range f.attached {
		if v == portNum {
			delete(f.attached, k)
		}
	}
	f.events = append(f.events, "detach:"+portNum)
	return nil
}

func TestReconcileStateMachine(t *testing.T) {
	fb := &fakeBackend{attached: make(map[string]string)}
	tracked := make(map[string]TrackedAttachment)
	ctx := context.Background()
	t0 := time.Unix(100, 0)

	svc := mdns.DiscoveredService{
		ServiceType: mdns.ServiceUSBIP,
		Instance:    "ESP32 USB Transmitter 46AC._usbip._tcp.local",
		Name:        "ESP32 USB Transmitter 46AC",
		Hostname:    "esp32-usbtx-46ac.local",
		IP:          "172.16.0.152",
		Port:        3240,
		TXT:         map[string]string{"v": "1", "mode": "usbip", "id": "46ac", "usb": "1", "busid": "1-1"},
	}

	// 1. Initial attach
	Reconcile(ctx, []mdns.DiscoveredService{svc}, tracked, fb, t0, 5*time.Second, nil)
	if len(fb.events) != 1 || fb.events[0] != "attach:172.16.0.152/1-1" {
		t.Fatalf("step 1 events=%v", fb.events)
	}

	// 2. Within grace period, even if port hasn't shown up yet, must not duplicate attach
	delete(fb.attached, "172.16.0.152/1-1")
	Reconcile(ctx, []mdns.DiscoveredService{svc}, tracked, fb, t0.Add(1*time.Second), 5*time.Second, nil)
	if len(fb.events) != 1 {
		t.Fatalf("step 2 duplicate attach within grace period: events=%v", fb.events)
	}

	// 3. After grace period, retries if not attached
	Reconcile(ctx, []mdns.DiscoveredService{svc}, tracked, fb, t0.Add(6*time.Second), 5*time.Second, nil)
	if len(fb.events) != 2 || fb.events[1] != "attach:172.16.0.152/1-1" {
		t.Fatalf("step 3 retry failed: events=%v", fb.events)
	}

	// 4. USB unplugged (usb=0) -> auto-detach
	svcUnplugged := svc
	svcUnplugged.TXT = map[string]string{"v": "1", "mode": "usbip", "id": "46ac", "usb": "0", "busid": "none"}
	Reconcile(ctx, []mdns.DiscoveredService{svcUnplugged}, tracked, fb, t0.Add(7*time.Second), 5*time.Second, nil)
	if len(fb.events) != 3 || fb.events[2] != "detach:1" {
		t.Fatalf("step 4 unplug detach failed: events=%v", fb.events)
	}

	// 5. Re-attach then mDNS Goodbye (empty list) -> auto-detach
	Reconcile(ctx, []mdns.DiscoveredService{svc}, tracked, fb, t0.Add(8*time.Second), 5*time.Second, nil)
	Reconcile(ctx, nil, tracked, fb, t0.Add(9*time.Second), 5*time.Second, nil)
	if len(fb.events) != 5 || fb.events[4] != "detach:1" {
		t.Fatalf("step 5 goodbye detach failed: events=%v", fb.events)
	}
}

func TestProbeDeviceReady(t *testing.T) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()

	go func() {
		for {
			c, err := ln.Accept()
			if err != nil {
				return
			}
			go func(conn net.Conn) {
				defer conn.Close()
				var req [8]byte
				if _, err := io.ReadFull(conn, req[:]); err != nil {
					return
				}
				if binary.BigEndian.Uint16(req[0:2]) != usbipProtoVersion ||
					binary.BigEndian.Uint16(req[2:4]) != usbipOpReqDevlist {
					return
				}
				rep := make([]byte, usbipOpCommonSize+4+usbipUSBDeviceSize+2*usbipUSBIfaceSize)
				binary.BigEndian.PutUint16(rep[0:2], usbipProtoVersion)
				binary.BigEndian.PutUint16(rep[2:4], usbipOpRepDevlist)
				binary.BigEndian.PutUint32(rep[4:8], 0)
				binary.BigEndian.PutUint32(rep[8:12], 1) // ndevs=1
				copy(rep[12+usbipPathSize:], []byte("1-1"))
				rep[12+usbipUSBDeviceSize-1] = 2 // 2 interfaces
				_, _ = conn.Write(rep)
			}(c)
		}
	}()

	port := ln.Addr().(*net.TCPAddr).Port
	ctx := context.Background()
	if err := ProbeDeviceReady(ctx, "127.0.0.1", port, "1-1", time.Second); err != nil {
		t.Fatalf("expected ProbeDeviceReady(1-1) to succeed, got: %v", err)
	}
	if err := ProbeDeviceReady(ctx, "127.0.0.1", port, "2-1", time.Second); err == nil {
		t.Fatalf("expected ProbeDeviceReady(2-1) to fail for missing busid")
	}

	// Simulate busy ESP32 (accepts TCP into backlog, does not respond)
	busyLn, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer busyLn.Close()
	busyPort := busyLn.Addr().(*net.TCPAddr).Port
	err = ProbeDeviceReady(ctx, "127.0.0.1", busyPort, "1-1", 150*time.Millisecond)
	if !errors.Is(err, ErrServerBusy) {
		t.Fatalf("expected ErrServerBusy from silent/busy server, got: %v", err)
	}
}
