package usbip

import (
	"regexp"
	"strconv"
	"strings"
)

var portHeaderRe = regexp.MustCompile(`^Port\s+(\d+):`)

// ParsePortOutput parses `usbip port` stdout (both Linux vhci-hcd and Windows usbip-win2)
// and returns the attached port number for (host, busid).
// When stripLeadingZeros is true (Windows usbip-win2), "01" is normalized to "1".
func ParsePortOutput(stdout, host, busid string, stripLeadingZeros bool) (string, bool) {
	if host == "" || busid == "" {
		return "", false
	}
	wantPrefix := "usbip://" + strings.ToLower(host) + ":"
	wantSuffix := "/" + strings.ToLower(busid)

	var currentPort string
	for _, rawLine := range strings.Split(stdout, "\n") {
		line := strings.TrimSpace(rawLine)
		if m := portHeaderRe.FindStringSubmatch(line); len(m) == 2 {
			currentPort = m[1]
			continue
		}
		if currentPort == "" {
			continue
		}
		lower := strings.ToLower(line)
		idx := strings.Index(lower, wantPrefix)
		if idx < 0 {
			continue
		}
		// Extract the usbip:// URI token up to whitespace
		uri := lower[idx:]
		if sp := strings.IndexAny(uri, " \t\r\n"); sp >= 0 {
			uri = uri[:sp]
		}
		if strings.HasSuffix(uri, wantSuffix) {
			if stripLeadingZeros {
				if n, err := strconv.Atoi(currentPort); err == nil {
					return strconv.Itoa(n), true
				}
			}
			return currentPort, true
		}
	}
	return "", false
}

// BuildWindowsAttachArgs constructs the CLI argument list for `usbip-win2` `usbip.exe attach`.
func BuildWindowsAttachArgs(tcpPort int, host, busid, receiveMode string, useOnce bool) []string {
	args := []string{
		"--tcp-port", strconv.Itoa(tcpPort),
		"attach",
		"-r", host,
		"-b", busid,
	}
	if useOnce {
		args = append(args, "--once")
	}
	if mode := strings.TrimSpace(receiveMode); mode != "" {
		args = append(args, "--receive-mode", mode)
	}
	return args
}

// BuildLinuxAttachArgs constructs the CLI argument list for Linux `usbip attach`.
func BuildLinuxAttachArgs(tcpPort int, host, busid string) []string {
	return []string{
		"--tcp-port", strconv.Itoa(tcpPort),
		"attach",
		"-r", host,
		"-b", busid,
	}
}
