// Package mdns implements a zero-third-party RFC 6762 / RFC 6763 mDNS & DNS-SD
// discovery client for ESP32-S3 USB Transmitter services (_usbip._tcp, _uhid._tcp, _http._tcp).
package mdns

import (
	"encoding/binary"
	"errors"
	"fmt"
	"net"
	"sort"
	"strings"
	"time"
)

const (
	MulticastAddr = "224.0.0.251"
	MulticastPort = 5353

	ServiceUSBIP = "_usbip._tcp.local"
	ServiceUHID  = "_uhid._tcp.local"
	ServiceHTTP  = "_http._tcp.local"

	TypeA   uint16 = 1
	TypePTR uint16 = 12
	TypeTXT uint16 = 16
	TypeSRV uint16 = 33
	TypeANY uint16 = 255

	ClassIN    uint16 = 1
	ClassQU    uint16 = 0x8001 // RFC 6762 §5.4 unicast-response bit
	ClassFlush uint16 = 0x8000
)

// NormalizeServiceType normalizes a DNS-SD service type to lowercase without trailing dot, ending in .local.
func NormalizeServiceType(serviceType string) string {
	s := strings.TrimRight(strings.TrimSpace(serviceType), ".")
	if s == "" {
		return ""
	}
	if !strings.HasSuffix(strings.ToLower(s), ".local") {
		s += ".local"
	}
	return strings.ToLower(s)
}

// EncodeDNSName encodes a domain name into RFC 1035 uncompressed wire format.
func EncodeDNSName(name string) ([]byte, error) {
	cleaned := strings.TrimRight(strings.TrimSpace(name), ".")
	if cleaned == "" {
		return []byte{0}, nil
	}
	var out []byte
	for _, label := range strings.Split(cleaned, ".") {
		if len(label) == 0 || len(label) > 63 {
			return nil, fmt.Errorf("invalid DNS label %q", label)
		}
		out = append(out, byte(len(label)))
		out = append(out, label...)
	}
	out = append(out, 0)
	return out, nil
}

// DecodeDNSName decodes an RFC 1035 DNS name (supporting compression pointers with loop protection).
func DecodeDNSName(pkt []byte, offset int) (string, int, error) {
	var labels []string
	pos := offset
	nextOffset := -1
	jumps := 0
	pktLen := len(pkt)

	for {
		if pos >= pktLen {
			return "", 0, errors.New("truncated DNS name")
		}
		length := int(pkt[pos])
		if length == 0 {
			pos++
			if nextOffset < 0 {
				nextOffset = pos
			}
			break
		}
		if (length & 0xC0) == 0xC0 {
			if pos+2 > pktLen {
				return "", 0, errors.New("truncated DNS compression pointer")
			}
			ptr := ((length & 0x3F) << 8) | int(pkt[pos+1])
			if ptr >= pktLen {
				return "", 0, fmt.Errorf("out-of-range DNS compression pointer: %d", ptr)
			}
			if nextOffset < 0 {
				nextOffset = pos + 2
			}
			pos = ptr
			jumps++
			if jumps > 32 {
				return "", 0, errors.New("DNS compression pointer loop")
			}
			continue
		}
		if (length & 0xC0) != 0 {
			return "", 0, fmt.Errorf("invalid DNS label header: 0x%02x", length)
		}
		pos++
		if pos+length > pktLen {
			return "", 0, errors.New("truncated DNS label")
		}
		labels = append(labels, string(pkt[pos:pos+length]))
		pos += length
	}

	if nextOffset < 0 {
		nextOffset = pos
	}
	return strings.Join(labels, "."), nextOffset, nil
}

// ParseTXTRDATA parses RFC 6763 DNS-SD TXT RDATA into a lowercase-key map.
func ParseTXTRDATA(rdata []byte) map[string]string {
	res := make(map[string]string)
	pos := 0
	end := len(rdata)
	for pos < end {
		slen := int(rdata[pos])
		pos++
		if pos+slen > end {
			break
		}
		raw := rdata[pos : pos+slen]
		pos += slen
		if len(raw) == 0 {
			continue
		}
		text := string(raw)
		if idx := strings.IndexByte(text, '='); idx >= 0 {
			key := strings.ToLower(strings.TrimSpace(text[:idx]))
			if key != "" {
				if _, exists := res[key]; !exists {
					res[key] = text[idx+1:]
				}
			}
		} else {
			key := strings.ToLower(strings.TrimSpace(text))
			if key != "" {
				if _, exists := res[key]; !exists {
					res[key] = ""
				}
			}
		}
	}
	return res
}

// EncodeTXTRDATA encodes key-value TXT records into RFC 6763 RDATA wire format.
func EncodeTXTRDATA(txt map[string]string) []byte {
	if len(txt) == 0 {
		return []byte{0}
	}
	keys := make([]string, 0, len(txt))
	for k := range txt {
		keys = append(keys, k)
	}
	sort.Strings(keys)

	var out []byte
	for _, k := range keys {
		entry := k + "=" + txt[k]
		if len(entry) > 255 {
			entry = entry[:255]
		}
		out = append(out, byte(len(entry)))
		out = append(out, entry...)
	}
	return out
}

// Question represents one DNS question entry.
type Question struct {
	Name  string
	QType uint16
}

// BuildQuery builds an RFC 6762 mDNS query packet.
func BuildQuery(questions []Question, unicastResponse bool) ([]byte, error) {
	if len(questions) == 0 {
		return nil, errors.New("empty mDNS question list")
	}
	qclass := ClassIN
	if unicastResponse {
		qclass = ClassQU
	}
	pkt := make([]byte, 12)
	binary.BigEndian.PutUint16(pkt[4:6], uint16(len(questions)))
	for _, q := range questions {
		encoded, err := EncodeDNSName(q.Name)
		if err != nil {
			return nil, err
		}
		pkt = append(pkt, encoded...)
		var tail [4]byte
		binary.BigEndian.PutUint16(tail[0:2], q.QType)
		binary.BigEndian.PutUint16(tail[2:4], qclass)
		pkt = append(pkt, tail[:]...)
	}
	return pkt, nil
}

// BuildResponse builds an RFC 6762/6763 mDNS response packet containing PTR, SRV, TXT, and A records.
// Set ttl=0 to construct a goodbye packet.
func BuildResponse(
	serviceType string,
	instanceLabel string,
	hostname string,
	ipv4 string,
	port uint16,
	txt map[string]string,
	ttl uint32,
) ([]byte, error) {
	svc := NormalizeServiceType(serviceType)
	instance := fmt.Sprintf("%s.%s", strings.TrimRight(instanceLabel, "."), svc)
	host := strings.TrimRight(hostname, ".")

	ip := net.ParseIP(ipv4).To4()
	if ip == nil {
		return nil, fmt.Errorf("invalid IPv4 address: %q", ipv4)
	}

	appendRR := func(dst []byte, name string, rtype, rclass uint16, rrTTL uint32, rdata []byte) ([]byte, error) {
		wireName, err := EncodeDNSName(name)
		if err != nil {
			return nil, err
		}
		dst = append(dst, wireName...)
		var hdr [10]byte
		binary.BigEndian.PutUint16(hdr[0:2], rtype)
		binary.BigEndian.PutUint16(hdr[2:4], rclass)
		binary.BigEndian.PutUint32(hdr[4:8], rrTTL)
		binary.BigEndian.PutUint16(hdr[8:10], uint16(len(rdata)))
		dst = append(dst, hdr[:]...)
		dst = append(dst, rdata...)
		return dst, nil
	}

	pkt := make([]byte, 12)
	binary.BigEndian.PutUint16(pkt[2:4], 0x8400) // QR=1, AA=1
	binary.BigEndian.PutUint16(pkt[6:8], 4)      // 4 answers: PTR, SRV, TXT, A

	ptrData, err := EncodeDNSName(instance)
	if err != nil {
		return nil, err
	}
	if pkt, err = appendRR(pkt, svc, TypePTR, ClassIN, ttl, ptrData); err != nil {
		return nil, err
	}

	hostWire, err := EncodeDNSName(host)
	if err != nil {
		return nil, err
	}
	srvData := make([]byte, 6, 6+len(hostWire))
	binary.BigEndian.PutUint16(srvData[0:2], 0)
	binary.BigEndian.PutUint16(srvData[2:4], 0)
	binary.BigEndian.PutUint16(srvData[4:6], port)
	srvData = append(srvData, hostWire...)
	if pkt, err = appendRR(pkt, instance, TypeSRV, ClassIN|ClassFlush, ttl, srvData); err != nil {
		return nil, err
	}

	txtData := EncodeTXTRDATA(txt)
	if pkt, err = appendRR(pkt, instance, TypeTXT, ClassIN|ClassFlush, ttl, txtData); err != nil {
		return nil, err
	}

	if pkt, err = appendRR(pkt, host, TypeA, ClassIN|ClassFlush, ttl, ip); err != nil {
		return nil, err
	}
	return pkt, nil
}

// SRVRecord holds decoded SRV RDATA.
type SRVRecord struct {
	Priority uint16
	Weight   uint16
	Port     uint16
	Target   string
}

// Record represents a decoded DNS resource record from an mDNS response.
type Record struct {
	Name  string
	RType uint16
	TTL   uint32
	PTR   string
	SRV   *SRVRecord
	TXT   map[string]string
	IPv4  string
}

// ParsePacket decodes answer/authority/additional resource records from an mDNS response packet.
// Non-response packets (QR=0) or malformed packets return nil cleanly.
func ParsePacket(pkt []byte) []Record {
	if len(pkt) < 12 {
		return nil
	}
	flags := binary.BigEndian.Uint16(pkt[2:4])
	if (flags & 0x8000) == 0 {
		// Query packet, ignore
		return nil
	}
	qdcount := int(binary.BigEndian.Uint16(pkt[4:6]))
	ancount := int(binary.BigEndian.Uint16(pkt[6:8]))
	nscount := int(binary.BigEndian.Uint16(pkt[8:10]))
	arcount := int(binary.BigEndian.Uint16(pkt[10:12]))

	pos := 12
	for i := 0; i < qdcount; i++ {
		_, nextPos, err := DecodeDNSName(pkt, pos)
		if err != nil || nextPos+4 > len(pkt) {
			return nil
		}
		pos = nextPos + 4
	}

	totalRR := ancount + nscount + arcount
	var records []Record
	for i := 0; i < totalRR; i++ {
		name, nextPos, err := DecodeDNSName(pkt, pos)
		if err != nil || nextPos+10 > len(pkt) {
			break
		}
		pos = nextPos
		rtype := binary.BigEndian.Uint16(pkt[pos : pos+2])
		// rclass at pos+2..pos+4
		ttl := binary.BigEndian.Uint32(pkt[pos+4 : pos+8])
		rdlen := int(binary.BigEndian.Uint16(pkt[pos+8 : pos+10]))
		pos += 10
		if pos+rdlen > len(pkt) {
			break
		}
		rdataStart := pos
		rdata := pkt[pos : pos+rdlen]
		pos += rdlen

		rec := Record{
			Name:  strings.TrimRight(name, "."),
			RType: rtype,
			TTL:   ttl,
		}
		switch rtype {
		case TypePTR:
			target, _, err := DecodeDNSName(pkt, rdataStart)
			if err != nil {
				continue
			}
			rec.PTR = strings.TrimRight(target, ".")
		case TypeSRV:
			if rdlen < 6 {
				continue
			}
			target, _, err := DecodeDNSName(pkt, rdataStart+6)
			if err != nil {
				continue
			}
			rec.SRV = &SRVRecord{
				Priority: binary.BigEndian.Uint16(rdata[0:2]),
				Weight:   binary.BigEndian.Uint16(rdata[2:4]),
				Port:     binary.BigEndian.Uint16(rdata[4:6]),
				Target:   strings.TrimRight(target, "."),
			}
		case TypeTXT:
			rec.TXT = ParseTXTRDATA(rdata)
		case TypeA:
			if rdlen != 4 {
				continue
			}
			rec.IPv4 = net.IPv4(rdata[0], rdata[1], rdata[2], rdata[3]).String()
		default:
			continue
		}
		records = append(records, rec)
	}
	return records
}

// DiscoveredService represents a resolved DNS-SD service instance.
type DiscoveredService struct {
	ServiceType string
	Instance    string
	Name        string
	Hostname    string
	IP          string
	Port        uint16
	TXT         map[string]string
	ExpiresAt   time.Time
}

func (s DiscoveredService) DeviceID() string {
	return strings.ToLower(strings.TrimSpace(s.TXT["id"]))
}

func (s DiscoveredService) Mode() string {
	return strings.ToLower(strings.TrimSpace(s.TXT["mode"]))
}

func (s DiscoveredService) USBAttached() bool {
	return strings.TrimSpace(s.TXT["usb"]) == "1"
}

func (s DiscoveredService) BusID() string {
	return strings.TrimSpace(s.TXT["busid"])
}

func (s DiscoveredService) VID() string {
	return strings.TrimSpace(s.TXT["vid"])
}

func (s DiscoveredService) PID() string {
	return strings.TrimSpace(s.TXT["pid"])
}

func (s DiscoveredService) Product() string {
	return strings.TrimSpace(s.TXT["product"])
}

type ptrEntry struct {
	disp      string
	expiresAt time.Time
}

type srvEntry struct {
	host      string
	port      uint16
	expiresAt time.Time
}

type txtEntry struct {
	txt       map[string]string
	expiresAt time.Time
}

type addrEntry struct {
	ip        string
	expiresAt time.Time
}

// Cache maintains TTL-expiring PTR/SRV/TXT/A records with RFC 6762 goodbye handling.
type Cache struct {
	ptrs  map[string]map[string]ptrEntry
	srvs  map[string]srvEntry
	txts  map[string]txtEntry
	addrs map[string]addrEntry
}

func NewCache() *Cache {
	return &Cache{
		ptrs:  make(map[string]map[string]ptrEntry),
		srvs:  make(map[string]srvEntry),
		txts:  make(map[string]txtEntry),
		addrs: make(map[string]addrEntry),
	}
}

// Ingest applies decoded mDNS records to the cache and returns unresolved
// instance names (needing SRV/TXT) and hostnames (needing A).
func (c *Cache) Ingest(records []Record, now time.Time) (needInstances []string, needHosts []string) {
	seenInstances := make(map[string]string) // lower -> display
	seenHosts := make(map[string]string)     // lower -> display

	for _, rec := range records {
		nameL := strings.ToLower(strings.TrimRight(rec.Name, "."))
		switch rec.RType {
		case TypePTR:
			if rec.PTR == "" {
				continue
			}
			instDisp := strings.TrimRight(rec.PTR, ".")
			instL := strings.ToLower(instDisp)
			bucket, ok := c.ptrs[nameL]
			if !ok {
				bucket = make(map[string]ptrEntry)
				c.ptrs[nameL] = bucket
			}
			if rec.TTL == 0 {
				delete(bucket, instL)
				delete(c.srvs, instL)
				delete(c.txts, instL)
			} else {
				bucket[instL] = ptrEntry{
					disp:      instDisp,
					expiresAt: now.Add(time.Duration(rec.TTL) * time.Second),
				}
				seenInstances[instL] = instDisp
			}
		case TypeSRV:
			if rec.SRV == nil {
				continue
			}
			hostDisp := strings.TrimRight(rec.SRV.Target, ".")
			if rec.TTL == 0 {
				delete(c.srvs, nameL)
				delete(c.txts, nameL)
				for _, bucket := range c.ptrs {
					delete(bucket, nameL)
				}
			} else {
				c.srvs[nameL] = srvEntry{
					host:      hostDisp,
					port:      rec.SRV.Port,
					expiresAt: now.Add(time.Duration(rec.TTL) * time.Second),
				}
				seenHosts[strings.ToLower(hostDisp)] = hostDisp
			}
		case TypeTXT:
			if rec.TTL == 0 {
				delete(c.txts, nameL)
			} else {
				copied := make(map[string]string, len(rec.TXT))
				for k, v := range rec.TXT {
					copied[k] = v
				}
				c.txts[nameL] = txtEntry{
					txt:       copied,
					expiresAt: now.Add(time.Duration(rec.TTL) * time.Second),
				}
			}
		case TypeA:
			if rec.IPv4 == "" {
				continue
			}
			if rec.TTL == 0 {
				delete(c.addrs, nameL)
			} else {
				c.addrs[nameL] = addrEntry{
					ip:        rec.IPv4,
					expiresAt: now.Add(time.Duration(rec.TTL) * time.Second),
				}
			}
		}
	}

	c.Prune(now)

	for instL, instDisp := range seenInstances {
		_, hasSRV := c.srvs[instL]
		_, hasTXT := c.txts[instL]
		if !hasSRV || !hasTXT {
			needInstances = append(needInstances, instDisp)
		}
	}
	for hostL, hostDisp := range seenHosts {
		if _, hasAddr := c.addrs[hostL]; !hasAddr {
			needHosts = append(needHosts, hostDisp)
		}
	}
	sort.Strings(needInstances)
	sort.Strings(needHosts)
	return needInstances, needHosts
}

// Prune removes expired records from the cache.
func (c *Cache) Prune(now time.Time) {
	for svcL, bucket := range c.ptrs {
		for instL, entry := range bucket {
			if !entry.expiresAt.After(now) {
				delete(bucket, instL)
			}
		}
		if len(bucket) == 0 {
			delete(c.ptrs, svcL)
		}
	}
	for k, v := range c.srvs {
		if !v.expiresAt.After(now) {
			delete(c.srvs, k)
		}
	}
	for k, v := range c.txts {
		if !v.expiresAt.After(now) {
			delete(c.txts, k)
		}
	}
	for k, v := range c.addrs {
		if !v.expiresAt.After(now) {
			delete(c.addrs, k)
		}
	}
}

// ResolveServices resolves live complete service instances for serviceType (optionally filtered by deviceID).
func (c *Cache) ResolveServices(serviceType string, deviceID string, now time.Time) []DiscoveredService {
	c.Prune(now)
	svcL := NormalizeServiceType(serviceType)
	wantID := strings.ToLower(strings.TrimSpace(deviceID))

	candidates := make(map[string]ptrEntry)
	for instL, entry := range c.ptrs[svcL] {
		candidates[instL] = entry
	}
	suffix := "." + svcL
	for instL, srv := range c.srvs {
		if strings.HasSuffix(instL, suffix) {
			if _, exists := candidates[instL]; !exists {
				candidates[instL] = ptrEntry{disp: instL, expiresAt: srv.expiresAt}
			}
		}
	}

	var out []DiscoveredService
	for instL, cand := range candidates {
		srv, ok := c.srvs[instL]
		if !ok {
			continue
		}
		addr, ok := c.addrs[strings.ToLower(srv.host)]
		if !ok {
			continue
		}
		txt := make(map[string]string)
		if te, ok := c.txts[instL]; ok {
			for k, v := range te.txt {
				txt[k] = v
			}
		}

		shortName := cand.disp
		if strings.HasSuffix(strings.ToLower(shortName), suffix) {
			shortName = shortName[:len(shortName)-len(suffix)]
		}

		exp := cand.expiresAt
		if srv.expiresAt.Before(exp) {
			exp = srv.expiresAt
		}
		if addr.expiresAt.Before(exp) {
			exp = addr.expiresAt
		}

		item := DiscoveredService{
			ServiceType: svcL,
			Instance:    cand.disp,
			Name:        shortName,
			Hostname:    srv.host,
			IP:          addr.ip,
			Port:        srv.port,
			TXT:         txt,
			ExpiresAt:   exp,
		}
		if wantID != "" && item.DeviceID() != wantID {
			continue
		}
		out = append(out, item)
	}

	sort.Slice(out, func(i, j int) bool {
		hi, hj := strings.ToLower(out[i].Hostname), strings.ToLower(out[j].Hostname)
		if hi != hj {
			return hi < hj
		}
		if out[i].IP != out[j].IP {
			return out[i].IP < out[j].IP
		}
		return out[i].Port < out[j].Port
	})
	return out
}
