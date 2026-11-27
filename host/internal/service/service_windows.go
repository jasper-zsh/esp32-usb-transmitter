//go:build windows

package service

import (
	"context"
	"fmt"
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"

	"golang.org/x/sys/windows/svc"
	"golang.org/x/sys/windows/svc/mgr"

	"github.com/jasper-zsh/esp32-usb-transmitter/host/internal/driver"
)

const (
	WindowsServiceName = "ESP32USBTXHost"
	WindowsDisplayName = "ESP32 USB Transmitter Host"
	WindowsDescription = "Auto-discovers ESP32-S3 USB Transmitters via LAN mDNS and attaches USB/IP devices through usbip-win2."
	FirewallRuleName   = "ESP32-USBTX-mDNS"
)

func DefaultInstallExePath() string {
	pf := os.Getenv("ProgramFiles")
	if pf == "" {
		pf = `C:\Program Files`
	}
	return filepath.Join(pf, "ESP32-USBTX", "esp32-usbtx-host.exe")
}

func DefaultLogPath() string {
	pd := os.Getenv("ProgramData")
	if pd == "" {
		pd = `C:\ProgramData`
	}
	return filepath.Join(pd, "ESP32-USBTX", "host.log")
}

// IsWindowsService returns true if the process was launched by the Windows SCM.
func IsWindowsService() bool {
	ok, err := svc.IsWindowsService()
	return err == nil && ok
}

type scmHandler struct {
	runFn  func(ctx context.Context, logger *log.Logger) error
	logger *log.Logger
}

func (h *scmHandler) Execute(_ []string, r <-chan svc.ChangeRequest, changes chan<- svc.Status) (bool, uint32) {
	const accepted = svc.AcceptStop | svc.AcceptShutdown
	changes <- svc.Status{State: svc.StartPending}

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	errCh := make(chan error, 1)
	go func() {
		errCh <- h.runFn(ctx, h.logger)
	}()

	changes <- svc.Status{State: svc.Running, Accepts: accepted}
	h.logger.Printf("Windows service %s started", WindowsServiceName)

	for {
		select {
		case err := <-errCh:
			if err != nil {
				h.logger.Printf("Service worker exited with error: %v", err)
				changes <- svc.Status{State: svc.Stopped}
				return false, 1
			}
			changes <- svc.Status{State: svc.Stopped}
			return false, 0
		case c := <-r:
			switch c.Cmd {
			case svc.Interrogate:
				changes <- c.CurrentStatus
			case svc.Stop, svc.Shutdown:
				h.logger.Printf("Windows service %s stopping...", WindowsServiceName)
				changes <- svc.Status{State: svc.StopPending}
				cancel()
				select {
				case <-errCh:
				case <-time.After(10 * time.Second):
				}
				changes <- svc.Status{State: svc.Stopped}
				return false, 0
			}
		}
	}
}

// RunAsService enters the Windows SCM service loop with a rotating log file.
func RunAsService(runFn func(ctx context.Context, logger *log.Logger) error) error {
	logWriter, err := NewRotatingFileWriter(DefaultLogPath(), 5*1024*1024)
	if err != nil {
		return err
	}
	defer logWriter.Close()
	logger := log.New(logWriter, "", log.LstdFlags)
	return svc.Run(WindowsServiceName, &scmHandler{runFn: runFn, logger: logger})
}

func buildServiceArgs(opts InstallOptions) []string {
	args := []string{"usbip"}
	if opts.Host != "" {
		args = append(args, "--host", opts.Host)
	}
	if opts.Port > 0 && opts.Port != 3240 {
		args = append(args, "--port", strconv.Itoa(opts.Port))
	}
	if opts.BusID != "" && opts.BusID != "1-1" {
		args = append(args, "--busid", opts.BusID)
	}
	if opts.DeviceID != "" {
		args = append(args, "--device-id", opts.DeviceID)
	}
	if opts.Iface != "" {
		args = append(args, "--iface", opts.Iface)
	}
	if opts.ReceiveMode != "" {
		args = append(args, "--receive-mode", opts.ReceiveMode)
	}
	return args
}

func configureFirewallRule(exePath string, logger *log.Logger) {
	// Remove any stale rule with the same name first (idempotent)
	delCmd := exec.Command("netsh", "advfirewall", "firewall", "delete", "rule", "name="+FirewallRuleName)
	delCmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	_ = delCmd.Run()

	addCmd := exec.Command(
		"netsh", "advfirewall", "firewall", "add", "rule",
		"name="+FirewallRuleName,
		"dir=in",
		"action=allow",
		"protocol=UDP",
		"localport=5353",
		"program="+exePath,
		"profile=private,domain",
	)
	addCmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	if out, err := addCmd.CombinedOutput(); err != nil {
		if logger != nil {
			logger.Printf("Warning: could not add Windows Firewall rule for mDNS UDP 5353: %v (%s)", err, strings.TrimSpace(string(out)))
		}
	} else if logger != nil {
		logger.Printf("Configured Windows Firewall inbound mDNS rule (%s) for %s", FirewallRuleName, exePath)
	}
}

func removeFirewallRule() {
	delCmd := exec.Command("netsh", "advfirewall", "firewall", "delete", "rule", "name="+FirewallRuleName)
	delCmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	_ = delCmd.Run()
}

func stopAndWait(s *mgr.Service, timeout time.Duration) error {
	st, err := s.Query()
	if err != nil {
		return err
	}
	if st.State == svc.Stopped {
		return nil
	}
	if _, err := s.Control(svc.Stop); err != nil {
		return err
	}
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		st, err := s.Query()
		if err != nil {
			return err
		}
		if st.State == svc.Stopped {
			return nil
		}
		time.Sleep(300 * time.Millisecond)
	}
	return fmt.Errorf("timed out waiting for service %s to stop", WindowsServiceName)
}

// Install installs the embedded usbip-win2 driver (unless skipped), copies the binary to
// Program Files, configures the mDNS firewall rule, registers the native Windows Service, and starts it.
func Install(ctx context.Context, opts InstallOptions, logger *log.Logger) error {
	if logger == nil {
		logger = log.Default()
	}

	if !opts.SkipDriver {
		st, err := driver.Install(ctx, driver.InstallOptions{
			Force:         opts.ForceDriver,
			InstallerPath: opts.Installer,
		}, logger)
		if err != nil {
			return fmt.Errorf("driver installation failed: %w", err)
		}
		if !st.DriverReady {
			logger.Printf("Notice: usbip-win2 installed (%s). If devices do not attach immediately, reboot Windows once.", st.Detail)
		}
	}

	selfExe, err := os.Executable()
	if err != nil {
		return fmt.Errorf("resolve executable path: %w", err)
	}
	targetExe := DefaultInstallExePath()

	m, err := mgr.Connect()
	if err != nil {
		return fmt.Errorf("connect Windows Service Control Manager (run as Administrator): %w", err)
	}
	defer m.Disconnect()

	// Stop existing service before replacing binary
	if existing, err := m.OpenService(WindowsServiceName); err == nil {
		logger.Printf("Stopping existing %s service for upgrade...", WindowsServiceName)
		_ = stopAndWait(existing, 15*time.Second)
		_ = existing.Delete()
		_ = existing.Close()
		// Wait briefly for SCM deletion mark to clear
		for i := 0; i < 20; i++ {
			s, oerr := m.OpenService(WindowsServiceName)
			if oerr != nil {
				break
			}
			_ = s.Close()
			time.Sleep(250 * time.Millisecond)
		}
	}

	if err := CopyExecutable(selfExe, targetExe); err != nil {
		return fmt.Errorf("install binary to %s: %w", targetExe, err)
	}
	logger.Printf("Installed binary to %s", targetExe)

	configureFirewallRule(targetExe, logger)

	svcArgs := buildServiceArgs(opts)
	s, err := m.CreateService(WindowsServiceName, targetExe, mgr.Config{
		DisplayName:      WindowsDisplayName,
		Description:      WindowsDescription,
		StartType:        mgr.StartAutomatic,
		DelayedAutoStart: true,
	}, svcArgs...)
	if err != nil {
		return fmt.Errorf("create Windows service %s: %w", WindowsServiceName, err)
	}
	defer s.Close()

	// Configure automatic recovery on failure
	_ = s.SetRecoveryActions([]mgr.RecoveryAction{
		{Type: mgr.ServiceRestart, Delay: 5 * time.Second},
		{Type: mgr.ServiceRestart, Delay: 15 * time.Second},
		{Type: mgr.ServiceRestart, Delay: 30 * time.Second},
	}, 86400)

	if err := s.Start(); err != nil {
		return fmt.Errorf("start Windows service %s: %w", WindowsServiceName, err)
	}
	logger.Printf("Windows service %s installed and started (log: %s)", WindowsServiceName, DefaultLogPath())
	return nil
}

// Uninstall stops and deletes the Windows Service, removes the firewall rule, and optionally removes usbip-win2 driver.
func Uninstall(ctx context.Context, purgeDriver bool, logger *log.Logger) error {
	if logger == nil {
		logger = log.Default()
	}

	m, err := mgr.Connect()
	if err != nil {
		return fmt.Errorf("connect Windows SCM (run as Administrator): %w", err)
	}
	defer m.Disconnect()

	if s, err := m.OpenService(WindowsServiceName); err == nil {
		logger.Printf("Stopping and removing service %s...", WindowsServiceName)
		_ = stopAndWait(s, 15*time.Second)
		if derr := s.Delete(); derr != nil {
			_ = s.Close()
			return fmt.Errorf("delete service %s: %w", WindowsServiceName, derr)
		}
		_ = s.Close()
	} else {
		logger.Printf("Service %s is not installed", WindowsServiceName)
	}

	removeFirewallRule()

	// Remove installed binary if we are not currently executing from that exact path
	targetExe := DefaultInstallExePath()
	selfExe, _ := os.Executable()
	if !strings.EqualFold(filepath.Clean(selfExe), filepath.Clean(targetExe)) {
		_ = os.Remove(targetExe)
	}

	if purgeDriver {
		if err := driver.Uninstall(ctx, logger); err != nil {
			return fmt.Errorf("uninstall usbip-win2 driver: %w", err)
		}
	}
	logger.Printf("Uninstall complete")
	return nil
}

// ServiceStatus returns a human-readable status string of the Windows Service.
func ServiceStatus() string {
	m, err := mgr.Connect()
	if err != nil {
		return fmt.Sprintf("unknown (%v)", err)
	}
	defer m.Disconnect()
	s, err := m.OpenService(WindowsServiceName)
	if err != nil {
		return "not installed"
	}
	defer s.Close()
	st, err := s.Query()
	if err != nil {
		return fmt.Sprintf("error (%v)", err)
	}
	switch st.State {
	case svc.Running:
		return "running"
	case svc.Stopped:
		return "stopped"
	case svc.StartPending:
		return "start_pending"
	case svc.StopPending:
		return "stop_pending"
	default:
		return fmt.Sprintf("state=%d", st.State)
	}
}
