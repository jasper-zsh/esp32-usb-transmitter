//go:build !windows

package driver

import (
	"context"
	"errors"
	"log"
)

func GetStatus(_ context.Context) Status {
	return Status{
		Supported: false,
		Detail:    "embedded usbip-win2 driver management applies only on Windows (on Linux use vhci-hcd + usbip)",
	}
}

func Install(_ context.Context, _ InstallOptions, _ *log.Logger) (Status, error) {
	return GetStatus(context.Background()), errors.New("driver install is only supported on Windows")
}

func Uninstall(_ context.Context, _ *log.Logger) error {
	return errors.New("driver uninstall is only supported on Windows")
}
