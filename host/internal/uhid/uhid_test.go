package uhid

import (
	"bytes"
	"context"
	"encoding/binary"
	"net"
	"sync"
	"testing"
	"time"
)

func TestLinuxUhidUAPIStructSizes(t *testing.T) {
	c2, err := PackCreate2("TouchScreen", "esp32/if0", "27c0:0859:0", 0x27C0, 0x0859, 0x0150, []byte{0x05, 0x0d}, BusUSB, 0)
	if err != nil {
		t.Fatalf("PackCreate2: %v", err)
	}
	if len(c2) != 4376 {
		t.Fatalf("UHID_CREATE2 size=%d want 4376", len(c2))
	}
	if binary.LittleEndian.Uint32(c2[0:4]) != UhidCreate2 {
		t.Fatalf("bad UHID_CREATE2 type")
	}
	if binary.LittleEndian.Uint16(c2[260:262]) != 2 || binary.LittleEndian.Uint16(c2[262:264]) != BusUSB {
		t.Fatalf("bad rdesc len / bus")
	}

	in2, err := PackInput2(make([]byte, 54))
	if err != nil || len(in2) != 4102 {
		t.Fatalf("UHID_INPUT2 size=%d err=%v want 4102", len(in2), err)
	}
	if len(PackDestroy()) != 4 {
		t.Fatalf("UHID_DESTROY size != 4")
	}
	gr, err := PackGetReportReply(7, 0, []byte{0x0a, 0x0f})
	if err != nil || len(gr) != 4108 {
		t.Fatalf("UHID_GET_REPORT_REPLY size=%d err=%v want 4108", len(gr), err)
	}
	if len(PackSetReportReply(8, 0)) != 10 {
		t.Fatalf("UHID_SET_REPORT_REPLY size != 10")
	}
}

type fakeDevice struct {
	info        DevAttachInfo
	onOutput    OutputHandler
	onGetReport GetReportHandler

	mu          sync.Mutex
	inputs      [][]byte
	getReplies  [][]byte
	destroyed   bool
	gotInputCh  chan struct{}
	gotReplyCh  chan struct{}
}

func (f *fakeDevice) SendInput(report []byte) {
	f.mu.Lock()
	cp := append([]byte(nil), report...)
	f.inputs = append(f.inputs, cp)
	f.mu.Unlock()
	select {
	case f.gotInputCh <- struct{}{}:
	default:
	}
}

func (f *fakeDevice) ReplyGetReport(reqID uint32, errCode uint16, data []byte) {
	f.mu.Lock()
	buf := make([]byte, 6+len(data))
	binary.LittleEndian.PutUint32(buf[0:4], reqID)
	binary.LittleEndian.PutUint16(buf[4:6], errCode)
	copy(buf[6:], data)
	f.getReplies = append(f.getReplies, buf)
	f.mu.Unlock()
	select {
	case f.gotReplyCh <- struct{}{}:
	default:
	}
}

func (f *fakeDevice) Destroy() {
	f.mu.Lock()
	f.destroyed = true
	f.mu.Unlock()
}

func TestBridgeTCPLoopbackRoundtrip(t *testing.T) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	defer ln.Close()
	port := ln.Addr().(*net.TCPAddr).Port

	rdesc := bytes.Repeat([]byte{0x05, 0x0D, 0x09, 0x04}, 176) // 704B
	sampleInput := make([]byte, 54)
	sampleInput[0] = 0x0D
	for i := 1; i < len(sampleInput); i++ {
		sampleInput[i] = byte(i)
	}

	var gotReqID uint32
	srvDone := make(chan struct{})
	go func() {
		defer close(srvDone)
		conn, err := ln.Accept()
		if err != nil {
			return
		}
		defer conn.Close()

		name := []byte("TouchScreen")
		attach := make([]byte, 0, 10+len(name)+len(rdesc))
		attach = append(attach, 0) // iface
		var hdr [6]byte
		binary.LittleEndian.PutUint16(hdr[0:2], 0x27C0)
		binary.LittleEndian.PutUint16(hdr[2:4], 0x0859)
		binary.LittleEndian.PutUint16(hdr[4:6], 0x0150)
		attach = append(attach, hdr[:]...)
		attach = append(attach, byte(len(name)))
		attach = append(attach, name...)
		var rlen [2]byte
		binary.LittleEndian.PutUint16(rlen[:], uint16(len(rdesc)))
		attach = append(attach, rlen[:]...)
		attach = append(attach, rdesc...)

		f1, _ := PackWireFrame(MsgDevAttach, attach)
		_, _ = conn.Write(f1)
		f2, _ := PackWireFrame(MsgInputReport, append([]byte{0}, sampleInput...))
		_, _ = conn.Write(f2)

		_ = conn.SetReadDeadline(time.Now().Add(3 * time.Second))
		for {
			mtype, pl, err := ReadFrame(conn)
			if err != nil {
				return
			}
			if mtype == MsgGetReportReq && len(pl) >= 7 {
				gotReqID = binary.LittleEndian.Uint32(pl[1:5])
				rsp := make([]byte, 7+2)
				rsp[0] = pl[0]
				binary.LittleEndian.PutUint32(rsp[1:5], gotReqID)
				binary.LittleEndian.PutUint16(rsp[5:7], 0)
				rsp[7], rsp[8] = 0x0A, 0x0F
				f3, _ := PackWireFrame(MsgGetReportRsp, rsp)
				_, _ = conn.Write(f3)
				time.Sleep(100 * time.Millisecond)
				return
			}
		}
	}()

	devCh := make(chan *fakeDevice, 1)
	client := NewBridgeClient(func(info DevAttachInfo, onOut OutputHandler, onGet GetReportHandler) (VirtualDevice, error) {
		d := &fakeDevice{
			info:        info,
			onOutput:    onOut,
			onGetReport: onGet,
			gotInputCh:  make(chan struct{}, 1),
			gotReplyCh:  make(chan struct{}, 1),
		}
		devCh <- d
		return d, nil
	}, nil)
	client.PingInterval = 10 * time.Second

	sessDone := make(chan error, 1)
	go func() {
		sessDone <- client.RunSession(context.Background(), "127.0.0.1", port)
	}()

	var dev *fakeDevice
	select {
	case dev = <-devCh:
	case <-time.After(3 * time.Second):
		t.Fatalf("timed out waiting for virtual device attach")
	}

	select {
	case <-dev.gotInputCh:
	case <-time.After(2 * time.Second):
		t.Fatalf("timed out waiting for input report")
	}
	if dev.info.VID != 0x27C0 || dev.info.PID != 0x0859 || len(dev.info.RDesc) != 704 {
		t.Fatalf("unexpected attach info: %+v", dev.info)
	}
	if !bytes.Equal(dev.inputs[0], sampleInput) {
		t.Fatalf("input report mismatch")
	}

	dev.onGetReport(0, 99, 0x0A, RTypeFeature)
	select {
	case <-dev.gotReplyCh:
	case <-time.After(2 * time.Second):
		t.Fatalf("timed out waiting for get_report reply")
	}
	if gotReqID != 99 {
		t.Fatalf("server got reqID=%d want 99", gotReqID)
	}

	<-srvDone
	select {
	case err := <-sessDone:
		if err != nil {
			t.Fatalf("RunSession returned error: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatalf("RunSession did not exit after server disconnect")
	}

	dev.mu.Lock()
	destroyed := dev.destroyed
	dev.mu.Unlock()
	if !destroyed {
		t.Fatalf("virtual device must be destroyed on disconnect")
	}
}
