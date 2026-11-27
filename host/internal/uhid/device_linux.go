//go:build linux

package uhid

import (
	"encoding/binary"
	"errors"
	"fmt"
	"log"
	"sync"

	"golang.org/x/sys/unix"
)

var ErrUnsupported = errors.New("/dev/uhid is only supported on Linux")

func Supported() bool { return true }

type kernelUhidDevice struct {
	iface       uint8
	fd          int
	onOutput    OutputHandler
	onGetReport GetReportHandler
	logger      *log.Logger

	mu     sync.Mutex
	closed bool
	doneCh chan struct{}
}

func NewKernelDevice(info DevAttachInfo, onOutput OutputHandler, onGetReport GetReportHandler, logger *log.Logger) (VirtualDevice, error) {
	fd, err := unix.Open("/dev/uhid", unix.O_RDWR|unix.O_NONBLOCK|unix.O_CLOEXEC, 0)
	if err != nil {
		return nil, fmt.Errorf("open /dev/uhid: %w", err)
	}

	baseName := info.Name
	if baseName == "" {
		baseName = "ESP32-USB-HID"
	}
	devName := fmt.Sprintf("%s (if%d)", baseName, info.Iface)
	phys := fmt.Sprintf("esp32-wifi-hid/if%d", info.Iface)
	uniq := fmt.Sprintf("%04x:%04x:%d", info.VID, info.PID, info.Iface)

	ev, err := PackCreate2(devName, phys, uniq, uint32(info.VID), uint32(info.PID), uint32(info.BCD), info.RDesc, BusUSB, 0)
	if err != nil {
		_ = unix.Close(fd)
		return nil, err
	}
	if _, err := unix.Write(fd, ev); err != nil {
		_ = unix.Close(fd)
		return nil, fmt.Errorf("UHID_CREATE2 write: %w", err)
	}
	if logger != nil {
		logger.Printf("Created /dev/uhid device iface=%d %04x:%04x '%s' (rdesc=%dB)",
			info.Iface, info.VID, info.PID, devName, len(info.RDesc))
	}

	d := &kernelUhidDevice{
		iface:       info.Iface,
		fd:          fd,
		onOutput:    onOutput,
		onGetReport: onGetReport,
		logger:      logger,
		doneCh:      make(chan struct{}),
	}
	go d.readLoop()
	return d, nil
}

func (d *kernelUhidDevice) SendInput(report []byte) {
	ev, err := PackInput2(report)
	if err != nil {
		return
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.closed {
		return
	}
	if _, err := unix.Write(d.fd, ev); err != nil && d.logger != nil {
		d.logger.Printf("UHID_INPUT2 write error (iface=%d): %v", d.iface, err)
	}
}

func (d *kernelUhidDevice) ReplyGetReport(reqID uint32, errCode uint16, data []byte) {
	ev, err := PackGetReportReply(reqID, errCode, data)
	if err != nil {
		return
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.closed {
		return
	}
	if _, err := unix.Write(d.fd, ev); err != nil && d.logger != nil {
		d.logger.Printf("UHID_GET_REPORT_REPLY error (iface=%d): %v", d.iface, err)
	}
}

func (d *kernelUhidDevice) readLoop() {
	defer close(d.doneCh)
	buf := make([]byte, UhidEventSize)
	for {
		d.mu.Lock()
		closed := d.closed
		fd := d.fd
		d.mu.Unlock()
		if closed {
			return
		}

		pfds := []unix.PollFd{{Fd: int32(fd), Events: unix.POLLIN}}
		n, err := unix.Poll(pfds, 250)
		if err != nil {
			if errors.Is(err, unix.EINTR) {
				continue
			}
			return
		}
		if n == 0 {
			continue
		}

		nr, err := unix.Read(fd, buf)
		if err != nil {
			if errors.Is(err, unix.EAGAIN) || errors.Is(err, unix.EINTR) {
				continue
			}
			return
		}
		if nr < 4 {
			continue
		}

		evType := binary.LittleEndian.Uint32(buf[0:4])
		switch evType {
		case UhidOutput:
			if nr >= 4+UhidDataMax+3 && d.onOutput != nil {
				size := int(binary.LittleEndian.Uint16(buf[4+UhidDataMax : 4+UhidDataMax+2]))
				if size > UhidDataMax {
					size = UhidDataMax
				}
				rtype := buf[4+UhidDataMax+2]
				payload := make([]byte, size)
				copy(payload, buf[4:4+size])
				var rnum uint8
				if len(payload) > 0 {
					rnum = payload[0]
				}
				d.onOutput(d.iface, rtype, rnum, payload)
			}
		case UhidSetReport:
			if nr >= 12 {
				reqID := binary.LittleEndian.Uint32(buf[4:8])
				rnum := buf[8]
				rtype := buf[9]
				size := int(binary.LittleEndian.Uint16(buf[10:12]))
				if 12+size > nr {
					size = nr - 12
				}
				if d.onOutput != nil && size >= 0 {
					payload := make([]byte, size)
					copy(payload, buf[12:12+size])
					d.onOutput(d.iface, rtype, rnum, payload)
				}
				d.mu.Lock()
				if !d.closed {
					_, _ = unix.Write(d.fd, PackSetReportReply(reqID, 0))
				}
				d.mu.Unlock()
			}
		case UhidGetReport:
			if nr >= 10 && d.onGetReport != nil {
				reqID := binary.LittleEndian.Uint32(buf[4:8])
				rnum := buf[8]
				rtype := buf[9]
				d.onGetReport(d.iface, reqID, rnum, rtype)
			}
		}
	}
}

func (d *kernelUhidDevice) Destroy() {
	d.mu.Lock()
	if d.closed {
		d.mu.Unlock()
		return
	}
	d.closed = true
	_, _ = unix.Write(d.fd, PackDestroy())
	_ = unix.Close(d.fd)
	d.mu.Unlock()
	<-d.doneCh
}
