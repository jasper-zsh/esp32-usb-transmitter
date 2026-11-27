package uhid

import (
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"strings"
	"sync"
	"time"

	"github.com/jasper-zsh/esp32-usb-transmitter/host/internal/mdns"
)

// OutputHandler forwards kernel UHID_OUTPUT / UHID_SET_REPORT events back to ESP32.
type OutputHandler func(iface uint8, rtype uint8, rnum uint8, data []byte)

// GetReportHandler forwards kernel UHID_GET_REPORT requests back to ESP32.
type GetReportHandler func(iface uint8, reqID uint32, rnum uint8, rtype uint8)

// VirtualDevice abstracts one /dev/uhid virtual HID interface (mockable in tests).
type VirtualDevice interface {
	SendInput(report []byte)
	ReplyGetReport(reqID uint32, errCode uint16, data []byte)
	Destroy()
}

// DeviceFactory creates a VirtualDevice from MSG_DEV_ATTACH metadata.
type DeviceFactory func(info DevAttachInfo, onOutput OutputHandler, onGetReport GetReportHandler) (VirtualDevice, error)

// BridgeClient manages TCP sessions to an ESP32 WIFI_HID bridge.
type BridgeClient struct {
	Factory      DeviceFactory
	PingInterval time.Duration
	Logger       *log.Logger

	txMu    sync.Mutex
	conn    net.Conn
	pingSeq uint32

	devMu   sync.Mutex
	devices map[uint8]VirtualDevice
}

func NewBridgeClient(factory DeviceFactory, logger *log.Logger) *BridgeClient {
	if factory == nil {
		factory = func(info DevAttachInfo, onOut OutputHandler, onGet GetReportHandler) (VirtualDevice, error) {
			return NewKernelDevice(info, onOut, onGet, logger)
		}
	}
	if logger == nil {
		logger = log.Default()
	}
	return &BridgeClient{
		Factory:      factory,
		PingInterval: 5 * time.Second,
		Logger:       logger,
		devices:      make(map[uint8]VirtualDevice),
	}
}

func (c *BridgeClient) sendFrame(msgType byte, payload []byte) {
	frame, err := PackWireFrame(msgType, payload)
	if err != nil {
		return
	}
	c.txMu.Lock()
	conn := c.conn
	if conn != nil {
		_ = conn.SetWriteDeadline(time.Now().Add(5 * time.Second))
		if _, werr := conn.Write(frame); werr != nil {
			_ = conn.Close()
		}
	}
	c.txMu.Unlock()
}

func (c *BridgeClient) onKernelOutput(iface, rtype, rnum uint8, data []byte) {
	payload := make([]byte, 3+len(data))
	payload[0] = iface
	payload[1] = rtype
	payload[2] = rnum
	copy(payload[3:], data)
	c.sendFrame(MsgOutputReport, payload)
}

func (c *BridgeClient) onKernelGetReport(iface uint8, reqID uint32, rnum, rtype uint8) {
	var payload [7]byte
	payload[0] = iface
	binary.LittleEndian.PutUint32(payload[1:5], reqID)
	payload[5] = rnum
	payload[6] = rtype
	c.sendFrame(MsgGetReportReq, payload[:])
}

func (c *BridgeClient) destroyAllDevices() {
	c.devMu.Lock()
	devs := make([]VirtualDevice, 0, len(c.devices))
	for k, d := range c.devices {
		devs = append(devs, d)
		delete(c.devices, k)
	}
	c.devMu.Unlock()
	for _, d := range devs {
		d.Destroy()
	}
}

// RunSession connects to host:port and relays HID messages until disconnect or ctx cancellation.
func (c *BridgeClient) RunSession(ctx context.Context, host string, port int) error {
	addr := net.JoinHostPort(host, fmt.Sprintf("%d", port))
	c.Logger.Printf("Connecting to ESP32 WIFI_HID at %s...", addr)

	dialer := net.Dialer{Timeout: 5 * time.Second, KeepAlive: 10 * time.Second}
	conn, err := dialer.DialContext(ctx, "tcp", addr)
	if err != nil {
		return err
	}
	if tc, ok := conn.(*net.TCPConn); ok {
		_ = tc.SetNoDelay(true)
	}

	c.txMu.Lock()
	c.conn = conn
	c.txMu.Unlock()
	c.Logger.Printf("Connected to ESP32 WIFI_HID %s", addr)

	// Close conn if ctx is canceled
	sessDone := make(chan struct{})
	go func() {
		select {
		case <-ctx.Done():
			_ = conn.Close()
		case <-sessDone:
		}
	}()

	defer func() {
		close(sessDone)
		c.txMu.Lock()
		c.conn = nil
		c.txMu.Unlock()
		_ = conn.Close()
		c.destroyAllDevices()
		c.Logger.Printf("Disconnected from ESP32 WIFI_HID %s (all virtual HID devices destroyed)", addr)
	}()

	pingInterval := c.PingInterval
	if pingInterval <= 0 {
		pingInterval = 5 * time.Second
	}
	lastPing := time.Now()

	for {
		if ctx.Err() != nil {
			return nil
		}
		_ = conn.SetReadDeadline(time.Now().Add(2 * time.Second))
		msgType, payload, err := ReadFrame(conn)
		if err != nil {
			var ne net.Error
			if errors.As(err, &ne) && ne.Timeout() {
				if time.Since(lastPing) >= pingInterval {
					c.pingSeq++
					var seqBuf [4]byte
					binary.LittleEndian.PutUint32(seqBuf[:], c.pingSeq)
					c.sendFrame(MsgPing, seqBuf[:])
					lastPing = time.Now()
				}
				continue
			}
			if errors.Is(err, io.EOF) || ctx.Err() != nil {
				return nil
			}
			return err
		}
		c.dispatch(msgType, payload)
	}
}

func (c *BridgeClient) dispatch(msgType byte, payload []byte) {
	switch msgType {
	case MsgDevAttach:
		info, err := ParseDevAttachPayload(payload)
		if err != nil {
			c.Logger.Printf("UHID invalid DEV_ATTACH: %v", err)
			return
		}
		c.devMu.Lock()
		if old, exists := c.devices[info.Iface]; exists {
			delete(c.devices, info.Iface)
			old.Destroy()
		}
		c.devMu.Unlock()

		dev, err := c.Factory(info, c.onKernelOutput, c.onKernelGetReport)
		if err != nil {
			c.Logger.Printf("UHID create device iface=%d failed: %v", info.Iface, err)
			return
		}
		c.devMu.Lock()
		c.devices[info.Iface] = dev
		c.devMu.Unlock()

	case MsgDevDetach:
		if len(payload) < 1 {
			return
		}
		iface := payload[0]
		c.devMu.Lock()
		dev, ok := c.devices[iface]
		delete(c.devices, iface)
		c.devMu.Unlock()
		if ok {
			dev.Destroy()
		}

	case MsgInputReport:
		if len(payload) < 2 {
			return
		}
		iface := payload[0]
		c.devMu.Lock()
		dev := c.devices[iface]
		c.devMu.Unlock()
		if dev != nil {
			dev.SendInput(payload[1:])
		}

	case MsgGetReportRsp:
		if len(payload) < 7 {
			return
		}
		iface := payload[0]
		reqID := binary.LittleEndian.Uint32(payload[1:5])
		errCode := binary.LittleEndian.Uint16(payload[5:7])
		c.devMu.Lock()
		dev := c.devices[iface]
		c.devMu.Unlock()
		if dev != nil {
			dev.ReplyGetReport(reqID, errCode, payload[7:])
		}

	case MsgPing:
		if len(payload) >= 4 {
			c.sendFrame(MsgPong, payload[:4])
		}
	case MsgPong:
		// keepalive ack
	}
}

// RunOptions configures the WIFI_HID bridge daemon.
type RunOptions struct {
	Host        string
	Port        int
	ServiceType string
	DeviceID    string
	Iface       string
	Logger      *log.Logger
}

// Run discovers ESP32 WIFI_HID via mDNS (or connects to fixed --host) and maintains /dev/uhid devices.
func Run(ctx context.Context, opts RunOptions) error {
	if !Supported() {
		return ErrUnsupported
	}
	if opts.Port <= 0 {
		opts.Port = DefaultTCPPort
	}
	if opts.ServiceType == "" {
		opts.ServiceType = mdns.ServiceUHID
	}
	if opts.Logger == nil {
		opts.Logger = log.Default()
	}

	client := NewBridgeClient(nil, opts.Logger)
	loggedSearching := false

	for {
		if ctx.Err() != nil {
			return nil
		}
		targetHost := strings.TrimSpace(opts.Host)
		targetPort := opts.Port
		if targetHost == "" {
			if !loggedSearching {
				opts.Logger.Printf("Searching for ESP32 WIFI_HID via mDNS (%s)...", opts.ServiceType)
				loggedSearching = true
			}
			found, err := mdns.DiscoverServices(
				ctx,
				[]string{opts.ServiceType},
				4*time.Second,
				opts.DeviceID,
				true,
				mdns.BrowserOptions{Iface: opts.Iface, UseMulticast: true, Logger: opts.Logger},
			)
			if err != nil || len(found) == 0 {
				continue
			}
			loggedSearching = false
			svc := found[0]
			targetHost = svc.IP
			targetPort = int(svc.Port)
			opts.Logger.Printf("Discovered %s (%s) at %s:%d (usb=%v %s:%s '%s')",
				svc.Name, svc.Hostname, targetHost, targetPort, svc.USBAttached(), svc.VID(), svc.PID(), svc.Product())
		}

		if err := client.RunSession(ctx, targetHost, targetPort); err != nil && ctx.Err() == nil {
			opts.Logger.Printf("WIFI_HID session error (%s:%d): %v", targetHost, targetPort, err)
		}

		select {
		case <-ctx.Done():
			return nil
		case <-time.After(2 * time.Second):
		}
	}
}
