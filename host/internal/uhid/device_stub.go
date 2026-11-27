//go:build !linux

package uhid

import (
	"errors"
	"log"
)

var ErrUnsupported = errors.New("WIFI_HID /dev/uhid bridge is only supported on Linux; on Windows use WIFI USB/IP mode")

func Supported() bool { return false }

func NewKernelDevice(_ DevAttachInfo, _ OutputHandler, _ GetReportHandler, _ *log.Logger) (VirtualDevice, error) {
	return nil, ErrUnsupported
}
