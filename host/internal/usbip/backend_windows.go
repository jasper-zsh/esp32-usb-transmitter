//go:build windows

package usbip

import (
	"bytes"
	"context"
	"fmt"
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"time"
)

// FindWindowsUSBIPBin locates usbip.exe from explicit path, PATH, or default usbip-win2 install folders.
func FindWindowsUSBIPBin(explicit string) (string, error) {
	if s := strings.TrimSpace(explicit); s != "" {
		if _, err := os.Stat(s); err == nil {
			return s, nil
		}
		return "", fmt.Errorf("specified usbip.exe not found: %s", s)
	}
	for _, name := range []string{"usbip.exe", "usbip"} {
		if p, err := exec.LookPath(name); err == nil {
			return p, nil
		}
	}
	candidates := []string{
		filepath.Join(os.Getenv("ProgramFiles"), "USBip", "usbip.exe"),
		filepath.Join(os.Getenv("ProgramW6432"), "USBip", "usbip.exe"),
		`C:\Program Files\USBip\usbip.exe`,
		filepath.Join(os.Getenv("ProgramFiles(x86)"), "USBip", "usbip.exe"),
	}
	for _, c := range candidates {
		if c == "" {
			continue
		}
		if st, err := os.Stat(c); err == nil && !st.IsDir() {
			return c, nil
		}
	}
	return "", fmt.Errorf("usbip.exe not found in PATH or C:\\Program Files\\USBip\\usbip.exe (run `esp32-usbtx-host.exe driver install` first)")
}

type windowsBackend struct {
	bin         string
	receiveMode string
	logger      *log.Logger

	mu      sync.Mutex
	useOnce bool
}

func NewPlatformBackend(explicitBin string, receiveMode string, logger *log.Logger) (Backend, error) {
	bin, err := FindWindowsUSBIPBin(explicitBin)
	if err != nil {
		return nil, err
	}
	mode := strings.TrimSpace(receiveMode)
	if mode != "" && mode != "zero-copy" && mode != "low-latency" {
		return nil, fmt.Errorf("invalid --receive-mode %q (expected zero-copy or low-latency)", mode)
	}
	return &windowsBackend{
		bin:         bin,
		receiveMode: mode,
		logger:      logger,
		useOnce:     true,
	}, nil
}

func (b *windowsBackend) Name() string { return "windows-usbip-win2" }

func (b *windowsBackend) execHidden(ctx context.Context, args ...string) (string, string, error) {
	cctx, cancel := context.WithTimeout(ctx, DefaultCmdTimeout)
	defer cancel()
	cmd := exec.CommandContext(cctx, b.bin, args...)
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	var stdout, stderr bytes.Buffer
	cmd.Stdout = &stdout
	cmd.Stderr = &stderr
	err := cmd.Run()
	return stdout.String(), stderr.String(), err
}

func (b *windowsBackend) Prepare(ctx context.Context) error {
	_, stderr, err := b.execHidden(ctx, "port")
	if err != nil {
		return fmt.Errorf("usbip2_ude driver not ready (%w: %s)", err, strings.TrimSpace(stderr))
	}
	return nil
}

func (b *windowsBackend) FindAttachedPort(ctx context.Context, host, busid string) (string, bool, error) {
	stdout, stderr, err := b.execHidden(ctx, "port")
	if err != nil {
		return "", false, fmt.Errorf("usbip.exe port: %w (%s)", err, strings.TrimSpace(stderr))
	}
	port, found := ParsePortOutput(stdout, host, busid, true)
	return port, found, nil
}

func (b *windowsBackend) Attach(ctx context.Context, host string, port int, busid string) error {
	// Preflight in userspace so a busy ESP32 (currently attached to another host) fails fast
	// instead of trapping usbip.exe inside a synchronous usbip2_ude.sys kernel IRP.
	if err := ProbeDeviceReady(ctx, host, port, busid, 2500*time.Millisecond); err != nil {
		return err
	}

	b.mu.Lock()
	tryOnce := b.useOnce
	b.mu.Unlock()

	args := BuildWindowsAttachArgs(port, host, busid, b.receiveMode, tryOnce)
	stdout, stderr, err := b.execHidden(ctx, args...)
	if err != nil && tryOnce {
		combined := strings.ToLower(stdout + " " + stderr)
		if strings.Contains(combined, "--once") &&
			(strings.Contains(combined, "not expected") || strings.Contains(combined, "unknown") || strings.Contains(combined, "invalid")) {
			// Older usbip-win2 release without --once flag: degrade gracefully
			b.mu.Lock()
			b.useOnce = false
			b.mu.Unlock()
			args = BuildWindowsAttachArgs(port, host, busid, b.receiveMode, false)
			stdout, stderr, err = b.execHidden(ctx, args...)
		}
	}
	if err != nil {
		msg := strings.TrimSpace(stderr)
		if msg == "" {
			msg = strings.TrimSpace(stdout)
		}
		return fmt.Errorf("%w: %s", err, msg)
	}
	return nil
}

func (b *windowsBackend) Detach(ctx context.Context, portNum string) error {
	stdout, stderr, err := b.execHidden(ctx, "detach", "-p", portNum)
	if err != nil {
		msg := strings.TrimSpace(stderr)
		if msg == "" {
			msg = strings.TrimSpace(stdout)
		}
		return fmt.Errorf("%w: %s", err, msg)
	}
	return nil
}
