//go:build windows && arm64 && embed_driver

package driver

import _ "embed"

//go:embed assets/USBip-0.9.8.1-arm64.exe
var embeddedInstaller []byte

const (
	embeddedFileName = ARM64FileName
	embeddedSHA256   = ARM64SHA256
)
