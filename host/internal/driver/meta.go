// Package driver manages the embedded Microsoft WHLK-signed usbip-win2 driver on Windows.
package driver

import (
	"crypto/sha256"
	"encoding/hex"
	"strings"
)

const (
	USBIPWin2Version = "0.9.8.1"
	USBIPWin2AppGUID = "{199505b0-b93d-4521-a8c7-897818e0205a}_is1"

	X64FileName = "USBip-0.9.8.1-x64.exe"
	X64URL      = "https://github.com/vadimgrn/usbip-win2/releases/download/v.0.9.8.1/USBip-0.9.8.1-x64.exe"
	X64SHA256   = "38cad6d4432b52d5bb9409d9ad03b72fdffc4ada4cd3a48fbeca1a2752a8518a"

	ARM64FileName = "USBip-0.9.8.1-arm64.exe"
	ARM64URL      = "https://github.com/vadimgrn/usbip-win2/releases/download/v.0.9.8.1/USBip-0.9.8.1-arm64.exe"
	ARM64SHA256   = "cab7ff97f79275eeb5c5b8bb2eb3111ff6b6c4eead07d9bec9be5bd1e3a35800"
)

// Status describes the current usbip-win2 driver installation and runtime readiness.
type Status struct {
	Supported      bool
	Embedded       bool
	EmbeddedName   string
	EmbeddedSize   int
	USBIPBin       string
	USBIPVersion   string
	UdeInstalled   bool
	FilterInstalled bool
	DriverReady    bool
	Detail         string
}

// InstallOptions controls driver installation behavior.
type InstallOptions struct {
	Force         bool
	InstallerPath string // Optional override to use an external installer exe
}

// EmbeddedInfo returns metadata about the embedded usbip-win2 installer (empty if built without -tags embed_driver).
func EmbeddedInfo() (name string, expectedSHA256 string, payload []byte) {
	return embeddedFileName, embeddedSHA256, embeddedInstaller
}

// VerifySHA256 checks that data matches expectedHex (case-insensitive).
func VerifySHA256(data []byte, expectedHex string) (actual string, ok bool) {
	sum := sha256.Sum256(data)
	actual = hex.EncodeToString(sum[:])
	return actual, strings.EqualFold(actual, strings.TrimSpace(expectedHex))
}

// ParseUninstallExecutable extracts the executable path from a Windows registry UninstallString.
func ParseUninstallExecutable(raw string) string {
	s := strings.TrimSpace(raw)
	if s == "" {
		return ""
	}
	if strings.HasPrefix(s, `"`) {
		rest := s[1:]
		if end := strings.IndexByte(rest, '"'); end >= 0 {
			return strings.TrimSpace(rest[:end])
		}
		return strings.TrimSpace(rest)
	}
	lower := strings.ToLower(s)
	if idx := strings.LastIndex(lower, ".exe"); idx >= 0 {
		return strings.TrimSpace(s[:idx+4])
	}
	if sp := strings.IndexByte(s, ' '); sp >= 0 {
		return strings.TrimSpace(s[:sp])
	}
	return s
}

// BuildSilentInstallArgs returns Inno Setup arguments for non-interactive minimal WHLK driver installation.
func BuildSilentInstallArgs(logPath string) []string {
	args := []string{
		"/VERYSILENT",
		"/SUPPRESSMSGBOXES",
		"/NORESTART",
		`/COMPONENTS=main,client`,
		`/TASKS=vcredist`,
	}
	if strings.TrimSpace(logPath) != "" {
		args = append(args, "/LOG="+logPath)
	}
	return args
}
