//go:build linux

package usbip

import (
	"bytes"
	"context"
	"fmt"
	"log"
	"os/exec"
	"strings"
)

type linuxBackend struct {
	bin    string
	logger *log.Logger
}

func NewPlatformBackend(explicitBin string, _ string, logger *log.Logger) (Backend, error) {
	bin := strings.TrimSpace(explicitBin)
	if bin == "" {
		found, err := exec.LookPath("usbip")
		if err != nil {
			return nil, fmt.Errorf("usbip CLI not found in PATH: %w", err)
		}
		bin = found
	}
	return &linuxBackend{bin: bin, logger: logger}, nil
}

func (b *linuxBackend) Name() string { return "linux-vhci" }

func (b *linuxBackend) Prepare(ctx context.Context) error {
	cctx, cancel := context.WithTimeout(ctx, DefaultCmdTimeout)
	defer cancel()
	_ = exec.CommandContext(cctx, "modprobe", "vhci-hcd").Run()
	return nil
}

func (b *linuxBackend) FindAttachedPort(ctx context.Context, host, busid string) (string, bool, error) {
	cctx, cancel := context.WithTimeout(ctx, DefaultCmdTimeout)
	defer cancel()
	var stdout, stderr bytes.Buffer
	cmd := exec.CommandContext(cctx, b.bin, "port")
	cmd.Stdout = &stdout
	cmd.Stderr = &stderr
	if err := cmd.Run(); err != nil {
		return "", false, fmt.Errorf("usbip port: %w (%s)", err, strings.TrimSpace(stderr.String()))
	}
	port, found := ParsePortOutput(stdout.String(), host, busid, false)
	return port, found, nil
}

func (b *linuxBackend) Attach(ctx context.Context, host string, port int, busid string) error {
	cctx, cancel := context.WithTimeout(ctx, DefaultCmdTimeout)
	defer cancel()
	args := BuildLinuxAttachArgs(port, host, busid)
	var stderr bytes.Buffer
	cmd := exec.CommandContext(cctx, b.bin, args...)
	cmd.Stderr = &stderr
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("%w: %s", err, strings.TrimSpace(stderr.String()))
	}
	return nil
}

func (b *linuxBackend) Detach(ctx context.Context, portNum string) error {
	cctx, cancel := context.WithTimeout(ctx, DefaultCmdTimeout)
	defer cancel()
	var stderr bytes.Buffer
	cmd := exec.CommandContext(cctx, b.bin, "detach", "-p", portNum)
	cmd.Stderr = &stderr
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("%w: %s", err, strings.TrimSpace(stderr.String()))
	}
	return nil
}
