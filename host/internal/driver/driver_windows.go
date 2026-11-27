//go:build windows

package driver

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"time"

	"golang.org/x/sys/windows/registry"

	"github.com/jasper-zsh/esp32-usb-transmitter/host/internal/usbip"
)

func serviceKeyExists(name string) bool {
	k, err := registry.OpenKey(registry.LOCAL_MACHINE, `SYSTEM\CurrentControlSet\Services\`+name, registry.QUERY_VALUE)
	if err != nil {
		return false
	}
	_ = k.Close()
	return true
}

// GetStatus inspects usbip-win2 driver and CLI readiness on Windows.
func GetStatus(ctx context.Context) Status {
	st := Status{
		Supported:       true,
		Embedded:        len(embeddedInstaller) > 0,
		EmbeddedName:    embeddedFileName,
		EmbeddedSize:    len(embeddedInstaller),
		UdeInstalled:    serviceKeyExists("usbip2_ude"),
		FilterInstalled: serviceKeyExists("usbip2_filter"),
	}

	bin, err := usbip.FindWindowsUSBIPBin("")
	if err != nil {
		st.Detail = "usbip.exe not installed"
		return st
	}
	st.USBIPBin = bin

	// Query version
	vctx, vcancel := context.WithTimeout(ctx, 5*time.Second)
	vcmd := exec.CommandContext(vctx, bin, "--version")
	vcmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	if out, verr := vcmd.CombinedOutput(); verr == nil {
		st.USBIPVersion = strings.TrimSpace(string(out))
	}
	vcancel()

	// Verify VHCI device interface opens via `usbip.exe port`
	pctx, pcancel := context.WithTimeout(ctx, 8*time.Second)
	defer pcancel()
	pcmd := exec.CommandContext(pctx, bin, "port")
	pcmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	var stderr bytes.Buffer
	pcmd.Stderr = &stderr
	if perr := pcmd.Run(); perr == nil {
		st.DriverReady = true
		st.Detail = "usbip2_ude VHCI driver active and ready"
	} else {
		st.Detail = fmt.Sprintf("usbip.exe found, but driver check failed (%s); reboot may be required", strings.TrimSpace(stderr.String()))
	}
	return st
}

// Install extracts the embedded WHLK-signed usbip-win2 installer and runs it silently.
func Install(ctx context.Context, opts InstallOptions, logger *log.Logger) (Status, error) {
	logf := func(format string, args ...any) {
		if logger != nil {
			logger.Printf(format, args...)
		}
	}

	cur := GetStatus(ctx)
	if cur.DriverReady && !opts.Force {
		logf("usbip-win2 driver already installed and active (%s, %s); skipping", cur.USBIPBin, cur.USBIPVersion)
		return cur, nil
	}

	// If an older or broken usbip-win2 installation is already present (e.g. duplicate VHCI
	// instances causing "Multiple instances of VHCI device interface found"), uninstall it
	// cleanly first so the fresh 0.9.8.1 install creates a single clean UDE VHCI node.
	if (cur.USBIPBin != "" || cur.UdeInstalled) && findUninstallString() != "" {
		logf("Existing usbip-win2 installation detected (%s; ready=%v); uninstalling cleanly before reinstall...",
			cur.USBIPVersion, cur.DriverReady)
		if uerr := Uninstall(ctx, logger); uerr != nil {
			logf("Warning: clean uninstall of previous usbip-win2 failed (%v); continuing with install", uerr)
		} else {
			time.Sleep(2 * time.Second)
		}
	}

	tmpDir, err := os.MkdirTemp("", "esp32-usbtx-driver-*")
	if err != nil {
		return cur, fmt.Errorf("create temp dir: %w", err)
	}
	defer os.RemoveAll(tmpDir)

	installerExe := strings.TrimSpace(opts.InstallerPath)
	if installerExe == "" {
		if len(embeddedInstaller) == 0 {
			return cur, errors.New("this binary was built without an embedded usbip-win2 driver; pass --installer <path> or rebuild with -tags embed_driver")
		}
		if actual, ok := VerifySHA256(embeddedInstaller, embeddedSHA256); !ok {
			return cur, fmt.Errorf("embedded driver SHA-256 mismatch: got %s want %s", actual, embeddedSHA256)
		}
		installerExe = filepath.Join(tmpDir, embeddedFileName)
		if err := os.WriteFile(installerExe, embeddedInstaller, 0o700); err != nil {
			return cur, fmt.Errorf("extract embedded driver installer: %w", err)
		}
		logf("Extracted embedded WHLK-signed driver installer %s (%d bytes, SHA-256 verified)", embeddedFileName, len(embeddedInstaller))
	} else {
		if _, err := os.Stat(installerExe); err != nil {
			return cur, fmt.Errorf("installer not found: %w", err)
		}
	}

	logPath := filepath.Join(tmpDir, "usbip-install.log")
	args := BuildSilentInstallArgs(logPath)
	logf("Running silent usbip-win2 installation (may briefly reset USB hubs)...")

	ictx, cancel := context.WithTimeout(ctx, 5*time.Minute)
	defer cancel()
	cmd := exec.CommandContext(ictx, installerExe, args...)
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	var outBuf bytes.Buffer
	cmd.Stdout = &outBuf
	cmd.Stderr = &outBuf

	if err := cmd.Run(); err != nil {
		tail := readLogTail(logPath, 40)
		return GetStatus(ctx), fmt.Errorf("usbip-win2 installer failed: %w\noutput: %s\ninstaller log tail:\n%s",
			err, strings.TrimSpace(outBuf.String()), tail)
	}

	// Give PnP a brief moment to settle the newly created ROOT\USBIP_WIN2\UDE device node
	var after Status
	for i := 0; i < 6; i++ {
		after = GetStatus(ctx)
		if after.DriverReady {
			break
		}
		select {
		case <-ctx.Done():
			return after, ctx.Err()
		case <-time.After(1 * time.Second):
		}
	}

	if after.DriverReady {
		logf("usbip-win2 driver installed and immediately active (%s)", after.USBIPBin)
	} else {
		logf("usbip-win2 installer completed; %s", after.Detail)
	}
	return after, nil
}

// Uninstall invokes usbip-win2's registered silent uninstaller.
func Uninstall(ctx context.Context, logger *log.Logger) error {
	uninstRaw := findUninstallString()
	if uninstRaw == "" {
		return errors.New("usbip-win2 uninstaller not found in Windows registry")
	}
	exe := ParseUninstallExecutable(uninstRaw)
	if exe == "" {
		return fmt.Errorf("could not parse uninstall executable from %q", uninstRaw)
	}
	if logger != nil {
		logger.Printf("Running silent usbip-win2 uninstaller: %s", exe)
	}
	uctx, cancel := context.WithTimeout(ctx, 3*time.Minute)
	defer cancel()
	cmd := exec.CommandContext(uctx, exe, "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART")
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	if out, err := cmd.CombinedOutput(); err != nil {
		return fmt.Errorf("usbip-win2 uninstaller failed: %w (%s)", err, strings.TrimSpace(string(out)))
	}
	return nil
}

func findUninstallString() string {
	subKey := `SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\` + USBIPWin2AppGUID
	for _, access := range []uint32{registry.QUERY_VALUE | registry.WOW64_64KEY, registry.QUERY_VALUE | registry.WOW64_32KEY} {
		k, err := registry.OpenKey(registry.LOCAL_MACHINE, subKey, access)
		if err != nil {
			continue
		}
		val, _, verr := k.GetStringValue("UninstallString")
		_ = k.Close()
		if verr == nil && strings.TrimSpace(val) != "" {
			return val
		}
	}
	return ""
}

func readLogTail(path string, maxLines int) string {
	b, err := os.ReadFile(path)
	if err != nil {
		return "(no installer log)"
	}
	lines := strings.Split(strings.ReplaceAll(string(b), "\r\n", "\n"), "\n")
	if len(lines) > maxLines {
		lines = lines[len(lines)-maxLines:]
	}
	return strings.TrimSpace(strings.Join(lines, "\n"))
}
