//go:build linux

package service

import (
	"context"
	"fmt"
	"log"
	"os"
	"os/exec"
	"strconv"
	"strings"
)

const (
	LinuxBinaryPath = "/usr/local/bin/esp32-usbtx-host"
	LinuxUnitName   = "esp32-usbtx-host.service"
	LinuxUnitPath   = "/etc/systemd/system/esp32-usbtx-host.service"
)

func IsWindowsService() bool { return false }

func RunAsService(_ func(ctx context.Context, logger *log.Logger) error) error {
	return fmt.Errorf("Windows SCM is not applicable on Linux")
}

func Install(_ context.Context, opts InstallOptions, logger *log.Logger) error {
	if logger == nil {
		logger = log.Default()
	}
	selfExe, err := os.Executable()
	if err != nil {
		return err
	}
	if err := CopyExecutable(selfExe, LinuxBinaryPath); err != nil {
		return fmt.Errorf("install binary to %s (run with sudo): %w", LinuxBinaryPath, err)
	}
	if err := os.Chmod(LinuxBinaryPath, 0o755); err != nil {
		return err
	}

	mode := strings.TrimSpace(opts.Mode)
	if mode == "" {
		mode = "all"
	}
	args := []string{LinuxBinaryPath, mode}
	if opts.Host != "" {
		args = append(args, "--host", opts.Host)
	}
	if opts.Port > 0 && opts.Port != 3240 && mode == "usbip" {
		args = append(args, "--port", strconv.Itoa(opts.Port))
	}
	if opts.DeviceID != "" {
		args = append(args, "--device-id", opts.DeviceID)
	}
	if opts.Iface != "" {
		args = append(args, "--iface", opts.Iface)
	}

	unit := fmt.Sprintf(`[Unit]
Description=ESP32-S3 USB Transmitter All-in-One Host Daemon (%s)
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
ExecStartPre=-/sbin/modprobe uhid
ExecStartPre=-/sbin/modprobe vhci-hcd
ExecStart=%s
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
`, mode, strings.Join(args, " "))

	if err := os.WriteFile(LinuxUnitPath, []byte(unit), 0o644); err != nil {
		return fmt.Errorf("write %s (run with sudo): %w", LinuxUnitPath, err)
	}
	for _, cmdArgs := range [][]string{
		{"daemon-reload"},
		{"enable", "--now", LinuxUnitName},
	} {
		if out, err := exec.Command("systemctl", cmdArgs...).CombinedOutput(); err != nil {
			return fmt.Errorf("systemctl %v failed: %w (%s)", cmdArgs, err, strings.TrimSpace(string(out)))
		}
	}
	logger.Printf("Installed %s and enabled systemd unit %s", LinuxBinaryPath, LinuxUnitName)
	return nil
}

func Uninstall(_ context.Context, _ bool, logger *log.Logger) error {
	if logger == nil {
		logger = log.Default()
	}
	_ = exec.Command("systemctl", "disable", "--now", LinuxUnitName).Run()
	_ = os.Remove(LinuxUnitPath)
	_ = exec.Command("systemctl", "daemon-reload").Run()
	_ = os.Remove(LinuxBinaryPath)
	logger.Printf("Removed %s and %s", LinuxUnitName, LinuxBinaryPath)
	return nil
}

func ServiceStatus() string {
	out, err := exec.Command("systemctl", "is-active", LinuxUnitName).Output()
	if err != nil {
		s := strings.TrimSpace(string(out))
		if s != "" {
			return s
		}
		return "not installed"
	}
	return strings.TrimSpace(string(out))
}
