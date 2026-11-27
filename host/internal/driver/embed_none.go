//go:build !(windows && (amd64 || arm64) && embed_driver)

package driver

var embeddedInstaller []byte

const (
	embeddedFileName = ""
	embeddedSHA256   = ""
)
