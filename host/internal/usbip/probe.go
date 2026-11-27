package usbip

import (
	"bytes"
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"net"
	"strconv"
	"time"
)

const (
	usbipProtoVersion = 0x0111
	usbipOpReqDevlist = 0x8005
	usbipOpRepDevlist = 0x0005

	usbipOpCommonSize  = 8
	usbipUSBDeviceSize = 312
	usbipUSBIfaceSize  = 4
	usbipPathSize      = 256
	usbipBusIDSize     = 32
)

// ErrServerBusy indicates the ESP32 USB/IP server accepted TCP into its listen backlog
// (or could not answer OP_REQ_DEVLIST within timeout) because another host is currently attached.
var ErrServerBusy = errors.New("USB/IP server busy (another host may be attached) or timed out")

// ProbeDeviceReady performs a fast userspace USB/IP v1.1.1 OP_REQ_DEVLIST query before
// handing off to kernel-mode attach (especially critical on Windows usbip-win2 where
// `usbip.exe attach` blocks inside a synchronous usbip2_ude.sys IRP if the remote server
// is currently busy serving another client).
func ProbeDeviceReady(ctx context.Context, host string, port int, wantBusID string, timeout time.Duration) error {
	if timeout <= 0 {
		timeout = 2500 * time.Millisecond
	}
	if port <= 0 {
		port = DefaultPort
	}
	addr := net.JoinHostPort(host, strconv.Itoa(port))

	dialer := net.Dialer{Timeout: timeout}
	conn, err := dialer.DialContext(ctx, "tcp", addr)
	if err != nil {
		return fmt.Errorf("probe connect %s: %w", addr, err)
	}
	defer conn.Close()

	deadline := time.Now().Add(timeout)
	if dl, ok := ctx.Deadline(); ok && dl.Before(deadline) {
		deadline = dl
	}
	_ = conn.SetDeadline(deadline)

	var req [usbipOpCommonSize]byte
	binary.BigEndian.PutUint16(req[0:2], usbipProtoVersion)
	binary.BigEndian.PutUint16(req[2:4], usbipOpReqDevlist)
	binary.BigEndian.PutUint32(req[4:8], 0)
	if _, err := conn.Write(req[:]); err != nil {
		return fmt.Errorf("probe write OP_REQ_DEVLIST: %w", err)
	}

	var hdr [usbipOpCommonSize + 4]byte
	if _, err := io.ReadFull(conn, hdr[:]); err != nil {
		var netErr net.Error
		if errors.As(err, &netErr) && netErr.Timeout() {
			return fmt.Errorf("%w (%s)", ErrServerBusy, addr)
		}
		return fmt.Errorf("probe read OP_REP_DEVLIST header from %s: %w", addr, err)
	}

	ver := binary.BigEndian.Uint16(hdr[0:2])
	code := binary.BigEndian.Uint16(hdr[2:4])
	status := binary.BigEndian.Uint32(hdr[4:8])
	ndevs := binary.BigEndian.Uint32(hdr[8:12])
	if ver != usbipProtoVersion || code != usbipOpRepDevlist {
		return fmt.Errorf("unexpected USB/IP reply from %s: version=0x%04x code=0x%04x", addr, ver, code)
	}
	if status != 0 {
		return fmt.Errorf("USB/IP OP_REP_DEVLIST returned status=%d", status)
	}
	if ndevs == 0 {
		return fmt.Errorf("USB/IP server %s currently exports 0 devices", addr)
	}
	if ndevs > 32 {
		return fmt.Errorf("USB/IP server %s reported implausible device count %d", addr, ndevs)
	}

	var devBuf [usbipUSBDeviceSize]byte
	found := false
	for i := uint32(0); i < ndevs; i++ {
		if _, err := io.ReadFull(conn, devBuf[:]); err != nil {
			return fmt.Errorf("probe read device[%d]: %w", i, err)
		}
		rawBusID := devBuf[usbipPathSize : usbipPathSize+usbipBusIDSize]
		if nul := bytes.IndexByte(rawBusID, 0); nul >= 0 {
			rawBusID = rawBusID[:nul]
		}
		if wantBusID == "" || string(rawBusID) == wantBusID {
			found = true
		}
		numIfaces := int(devBuf[usbipUSBDeviceSize-1])
		if numIfaces > 0 {
			if _, err := io.CopyN(io.Discard, conn, int64(numIfaces*usbipUSBIfaceSize)); err != nil {
				return fmt.Errorf("probe skip %d interfaces: %w", numIfaces, err)
			}
		}
	}
	if !found {
		return fmt.Errorf("busid %q not exported by %s", wantBusID, addr)
	}
	return nil
}
