//go:build windows

package mdns

import (
	"net"
	"syscall"

	"golang.org/x/sys/windows"
)

func controlReusePort(_ string, _ string, c syscall.RawConn) error {
	return c.Control(func(fd uintptr) {
		_ = windows.SetsockoptInt(windows.Handle(fd), windows.SOL_SOCKET, windows.SO_REUSEADDR, 1)
	})
}

func configureMulticast(conn *net.UDPConn, groupIP net.IP, ifaceIPs []net.IP) ([]net.IP, error) {
	rawConn, err := conn.SyscallConn()
	if err != nil {
		return nil, err
	}
	g4 := groupIP.To4()
	var joined []net.IP
	var ctrlErr error
	err = rawConn.Control(func(fd uintptr) {
		h := windows.Handle(fd)
		_ = windows.SetsockoptInt(h, windows.IPPROTO_IP, windows.IP_MULTICAST_TTL, 255)
		_ = windows.SetsockoptInt(h, windows.IPPROTO_IP, windows.IP_MULTICAST_LOOP, 1)

		for _, ip := range ifaceIPs {
			ip4 := ip.To4()
			if ip4 == nil {
				continue
			}
			mreq := &windows.IPMreq{}
			copy(mreq.Multiaddr[:], g4)
			copy(mreq.Interface[:], ip4)
			if e := windows.SetsockoptIPMreq(h, windows.IPPROTO_IP, windows.IP_ADD_MEMBERSHIP, mreq); e == nil {
				joined = append(joined, ip4)
			}
		}
		if len(joined) == 0 {
			mreq := &windows.IPMreq{}
			copy(mreq.Multiaddr[:], g4)
			if e := windows.SetsockoptIPMreq(h, windows.IPPROTO_IP, windows.IP_ADD_MEMBERSHIP, mreq); e != nil {
				ctrlErr = e
			}
		}
	})
	if err != nil {
		return nil, err
	}
	return joined, ctrlErr
}

func setMulticastOutInterface(conn *net.UDPConn, ifaceIP net.IP) error {
	ip4 := ifaceIP.To4()
	if ip4 == nil {
		return nil
	}
	rawConn, err := conn.SyscallConn()
	if err != nil {
		return err
	}
	var sockErr error
	if err := rawConn.Control(func(fd uintptr) {
		var addr [4]byte
		copy(addr[:], ip4)
		sockErr = windows.SetsockoptInet4Addr(windows.Handle(fd), windows.IPPROTO_IP, windows.IP_MULTICAST_IF, addr)
	}); err != nil {
		return err
	}
	return sockErr
}
