//go:build windows && amd64 && embed_driver

package driver

import _ "embed"

//go:embed assets/USBip-0.9.8.1-x64.exe
var embeddedInstaller []byte

const (
	embeddedFileName = X64FileName
	embeddedSHA256   = X64SHA256
)
