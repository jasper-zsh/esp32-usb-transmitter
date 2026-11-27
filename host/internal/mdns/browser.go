package mdns

import (
	"context"
	"errors"
	"fmt"
	"log"
	"net"
	"strings"
	"time"
)

// DetectLocalIPv4Addrs returns active, multicast-capable, non-loopback, non-APIPA local IPv4 addresses.
// Uses Go's stdlib net.Interfaces() (backed by iphlpapi GetAdaptersAddresses on Windows and netlink on Linux).
func DetectLocalIPv4Addrs() []net.IP {
	ifaces, err := net.Interfaces()
	if err != nil {
		return nil
	}
	return FilterLocalIPv4Addrs(ifaces)
}

// FilterLocalIPv4Addrs extracts usable LAN IPv4 addresses from a list of network interfaces.
func FilterLocalIPv4Addrs(ifaces []net.Interface) []net.IP {
	seen := make(map[string]struct{})
	var out []net.IP
	for _, iface := range ifaces {
		if iface.Flags&net.FlagUp == 0 {
			continue
		}
		if iface.Flags&net.FlagLoopback != 0 {
			continue
		}
		if iface.Flags&net.FlagMulticast == 0 {
			continue
		}
		addrs, err := iface.Addrs()
		if err != nil {
			continue
		}
		for _, a := range addrs {
			var ip net.IP
			switch v := a.(type) {
			case *net.IPNet:
				ip = v.IP
			case *net.IPAddr:
				ip = v.IP
			}
			ip4 := ip.To4()
			if ip4 == nil || ip4.IsLoopback() || ip4.IsLinkLocalUnicast() || ip4.IsUnspecified() {
				continue
			}
			key := ip4.String()
			if _, dup := seen[key]; !dup {
				seen[key] = struct{}{}
				out = append(out, ip4)
			}
		}
	}
	return out
}

// BrowserOptions configures an MdnsBrowser.
type BrowserOptions struct {
	Iface        string // Optional local IPv4 address for multicast
	Group        string // Defaults to 224.0.0.251
	Port         int    // Defaults to 5353
	BindHost     string // Optional bind host (used in loopback test mode)
	UseMulticast bool   // True for LAN multicast, false for unicast loopback testing
	Logger       *log.Logger
}

// Browser is a lightweight cross-platform mDNS / DNS-SD browser supporting both one-shot
// discovery and continuous listening for unsolicited announcements & goodbye packets.
type Browser struct {
	opts            BrowserOptions
	Cache           *Cache
	conn            *net.UDPConn
	unicastFallback bool
	txIfaces        []net.IP
	destAddr        *net.UDPAddr
}

func NewBrowser(opts BrowserOptions) *Browser {
	if opts.Group == "" {
		opts.Group = MulticastAddr
	}
	if opts.Port <= 0 {
		opts.Port = MulticastPort
	}
	return &Browser{
		opts:  opts,
		Cache: NewCache(),
	}
}

func (b *Browser) logf(format string, args ...any) {
	if b.opts.Logger != nil {
		b.opts.Logger.Printf(format, args...)
	}
}

// Open binds the UDP socket and joins the mDNS multicast group.
func (b *Browser) Open() error {
	if b.conn != nil {
		return nil
	}

	groupIP := net.ParseIP(b.opts.Group).To4()
	if groupIP == nil {
		return fmt.Errorf("invalid mDNS target IPv4 address %q", b.opts.Group)
	}
	b.destAddr = &net.UDPAddr{IP: groupIP, Port: b.opts.Port}

	lc := net.ListenConfig{Control: controlReusePort}

	if b.opts.UseMulticast {
		bindAddr := fmt.Sprintf("%s:%d", b.opts.BindHost, b.opts.Port)
		pc, err := lc.ListenPacket(context.Background(), "udp4", bindAddr)
		if err != nil {
			b.logf("mDNS: could not bind UDP %s (%v); falling back to ephemeral QU socket", bindAddr, err)
			fallbackAddr := fmt.Sprintf("%s:0", b.opts.BindHost)
			pc, err = lc.ListenPacket(context.Background(), "udp4", fallbackAddr)
			if err != nil {
				return fmt.Errorf("mDNS fallback bind failed: %w", err)
			}
			b.unicastFallback = true
		} else {
			b.unicastFallback = false
		}
		udpConn := pc.(*net.UDPConn)

		var ifaceIPs []net.IP
		if s := strings.TrimSpace(b.opts.Iface); s != "" {
			if parsed := net.ParseIP(s).To4(); parsed != nil {
				ifaceIPs = []net.IP{parsed}
			}
		} else {
			ifaceIPs = DetectLocalIPv4Addrs()
		}

		joined, joinErr := configureMulticast(udpConn, groupIP, ifaceIPs)
		if joinErr != nil {
			b.logf("mDNS: IP_ADD_MEMBERSHIP warning: %v", joinErr)
		}
		b.txIfaces = joined
		b.conn = udpConn
		return nil
	}

	// Unicast loopback mode (used by deterministic host tests)
	bindHost := b.opts.BindHost
	if bindHost == "" {
		bindHost = "127.0.0.1"
	}
	pc, err := lc.ListenPacket(context.Background(), "udp4", fmt.Sprintf("%s:0", bindHost))
	if err != nil {
		return err
	}
	b.conn = pc.(*net.UDPConn)
	b.unicastFallback = true
	return nil
}

// Close closes the underlying UDP socket.
func (b *Browser) Close() error {
	if b.conn != nil {
		err := b.conn.Close()
		b.conn = nil
		return err
	}
	return nil
}

func (b *Browser) sendRaw(payload []byte) {
	if b.conn == nil || b.destAddr == nil {
		return
	}
	if b.opts.UseMulticast && len(b.txIfaces) > 0 {
		for _, ip := range b.txIfaces {
			if err := setMulticastOutInterface(b.conn, ip); err != nil {
				continue
			}
			_, _ = b.conn.WriteToUDP(payload, b.destAddr)
		}
		return
	}
	_, _ = b.conn.WriteToUDP(payload, b.destAddr)
}

// SendQuery sends a PTR query for serviceType.
func (b *Browser) SendQuery(serviceType string) error {
	svc := NormalizeServiceType(serviceType)
	pkt, err := BuildQuery([]Question{{Name: svc, QType: TypePTR}}, b.unicastFallback)
	if err != nil {
		return err
	}
	b.sendRaw(pkt)
	return nil
}

// Poll waits up to timeout for an mDNS packet, ingests it into the cache,
// and sends follow-up SRV/TXT/A queries for any incomplete records.
func (b *Browser) Poll(timeout time.Duration) bool {
	if b.conn == nil {
		if err := b.Open(); err != nil {
			return false
		}
	}
	if timeout < 10*time.Millisecond {
		timeout = 10 * time.Millisecond
	}
	_ = b.conn.SetReadDeadline(time.Now().Add(timeout))
	buf := make([]byte, 4096)
	n, _, err := b.conn.ReadFromUDP(buf)
	if err != nil {
		var ne net.Error
		if errors.As(err, &ne) && ne.Timeout() {
			b.Cache.Prune(time.Now())
		}
		return false
	}

	records := ParsePacket(buf[:n])
	if len(records) == 0 {
		return false
	}

	needInsts, needHosts := b.Cache.Ingest(records, time.Now())
	if len(needInsts) > 0 || len(needHosts) > 0 {
		var follow []Question
		for _, inst := range needInsts {
			follow = append(follow, Question{Name: inst, QType: TypeSRV})
			follow = append(follow, Question{Name: inst, QType: TypeTXT})
		}
		for _, host := range needHosts {
			follow = append(follow, Question{Name: host, QType: TypeA})
		}
		if pkt, err := BuildQuery(follow, b.unicastFallback); err == nil {
			b.sendRaw(pkt)
		}
	}
	return true
}

// Services returns currently resolved services of serviceType (optionally filtered by deviceID).
func (b *Browser) Services(serviceType string, deviceID string) []DiscoveredService {
	return b.Cache.ResolveServices(serviceType, deviceID, time.Now())
}

// DiscoverServices queries the LAN for one or more service types until timeout or stopEarly.
func DiscoverServices(
	ctx context.Context,
	serviceTypes []string,
	timeout time.Duration,
	deviceID string,
	stopEarly bool,
	opts BrowserOptions,
) ([]DiscoveredService, error) {
	browser := NewBrowser(opts)
	if err := browser.Open(); err != nil {
		return nil, err
	}
	defer browser.Close()

	normTypes := make([]string, 0, len(serviceTypes))
	for _, st := range serviceTypes {
		if n := NormalizeServiceType(st); n != "" {
			normTypes = append(normTypes, n)
		}
	}

	deadline := time.Now().Add(timeout)
	var nextQuery time.Time
	for {
		if ctx.Err() != nil {
			break
		}
		now := time.Now()
		rem := deadline.Sub(now)
		if rem <= 0 {
			break
		}
		if now.After(nextQuery) {
			for _, svc := range normTypes {
				_ = browser.SendQuery(svc)
			}
			nextQuery = now.Add(time.Second)
		}
		pollWait := rem
		if pollWait > 250*time.Millisecond {
			pollWait = 250 * time.Millisecond
		}
		browser.Poll(pollWait)
		if stopEarly {
			var found []DiscoveredService
			for _, svc := range normTypes {
				found = append(found, browser.Services(svc, deviceID)...)
			}
			if len(found) > 0 {
				return found, nil
			}
		}
	}

	var out []DiscoveredService
	for _, svc := range normTypes {
		out = append(out, browser.Services(svc, deviceID)...)
	}
	return out, nil
}
