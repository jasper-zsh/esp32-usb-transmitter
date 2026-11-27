//go:build !linux && !windows

package usbip

import (
	"fmt"
	"log"
	"runtime"
)

func NewPlatformBackend(_ string, _ string, _ *log.Logger) (Backend, error) {
	return nil, fmt.Errorf("USB/IP auto-attach is supported on Linux (vhci-hcd) and Windows (usbip-win2), not %s", runtime.GOOS)
}
