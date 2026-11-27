//go:build !windows && !linux

package service

import (
	"context"
	"fmt"
	"log"
	"runtime"
)

func IsWindowsService() bool { return false }

func RunAsService(_ func(ctx context.Context, logger *log.Logger) error) error {
	return fmt.Errorf("service mode not supported on %s", runtime.GOOS)
}

func Install(_ context.Context, _ InstallOptions, _ *log.Logger) error {
	return fmt.Errorf("service install is supported on Windows and Linux, not %s", runtime.GOOS)
}

func Uninstall(_ context.Context, _ bool, _ *log.Logger) error {
	return fmt.Errorf("service uninstall is supported on Windows and Linux, not %s", runtime.GOOS)
}

func ServiceStatus() string { return "unsupported" }
