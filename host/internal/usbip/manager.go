package usbip

import (
	"context"
	"log"
	"strings"
	"time"

	"github.com/jasper-zsh/esp32-usb-transmitter/host/internal/mdns"
)

const (
	DefaultPort       = 3240
	DefaultAttachGrace = 5 * time.Second
	DefaultCmdTimeout  = 8 * time.Second
)

// Backend abstracts platform-specific USB/IP client commands (Linux vhci-hcd vs Windows usbip-win2).
type Backend interface {
	Name() string
	Prepare(ctx context.Context) error
	FindAttachedPort(ctx context.Context, host, busid string) (string, bool, error)
	Attach(ctx context.Context, host string, port int, busid string) error
	Detach(ctx context.Context, portNum string) error
}

// TrackedAttachment records an active or recently-attempted attachment for an mDNS instance.
type TrackedAttachment struct {
	IP           string
	BusID        string
	LastAttachAt time.Time
}

// Reconcile synchronizes live mDNS `_usbip._tcp.local` records against local virtual USB/IP ports.
func Reconcile(
	ctx context.Context,
	services []mdns.DiscoveredService,
	tracked map[string]TrackedAttachment,
	backend Backend,
	now time.Time,
	attachGrace time.Duration,
	logger *log.Logger,
) {
	logf := func(format string, args ...any) {
		if logger != nil {
			logger.Printf(format, args...)
		}
	}

	activeKeys := make(map[string]struct{}, len(services))

	for _, svc := range services {
		key := strings.ToLower(svc.Instance)
		activeKeys[key] = struct{}{}

		busid := svc.BusID()
		if !svc.USBAttached() || busid == "" || strings.EqualFold(busid, "none") {
			if prev, ok := tracked[key]; ok {
				delete(tracked, key)
				if p, attached, err := backend.FindAttachedPort(ctx, prev.IP, prev.BusID); err == nil && attached {
					logf("USB detached on %s; detaching port %s (%s/%s)", svc.Name, p, prev.IP, prev.BusID)
					if derr := backend.Detach(ctx, p); derr != nil {
						logf("detach port %s failed: %v", p, derr)
					}
				}
			}
			continue
		}

		prev, hasPrev := tracked[key]
		if hasPrev && (prev.IP != svc.IP || prev.BusID != busid) {
			if p, attached, err := backend.FindAttachedPort(ctx, prev.IP, prev.BusID); err == nil && attached {
				logf("endpoint changed for %s; detaching stale port %s (%s/%s)", svc.Name, p, prev.IP, prev.BusID)
				if derr := backend.Detach(ctx, p); derr != nil {
					logf("detach stale port %s failed: %v", p, derr)
				}
			}
			delete(tracked, key)
			hasPrev = false
		}

		// Respect kernel VHCI/UDE enumeration grace period after an attach attempt so rapid
		// mDNS announcements cannot trigger duplicate attaches while port is initializing.
		if hasPrev && !prev.LastAttachAt.IsZero() && now.Sub(prev.LastAttachAt) < attachGrace {
			continue
		}

		_, attached, err := backend.FindAttachedPort(ctx, svc.IP, busid)
		if err != nil {
			logf("querying attached ports failed: %v", err)
			continue
		}
		if !attached {
			logf("discovered %s (%s) USB/IP device %s (%s:%s '%s') at %s:%d",
				svc.Name, svc.Hostname, busid, svc.VID(), svc.PID(), svc.Product(), svc.IP, svc.Port)
			if aerr := backend.Attach(ctx, svc.IP, int(svc.Port), busid); aerr != nil {
				logf("attach %s:%d/%s failed: %v", svc.IP, svc.Port, busid, aerr)
			} else {
				logf("successfully attached %s:%d/%s", svc.IP, svc.Port, busid)
			}
			// Record timestamp even on transient failure to rate-limit retries
			tracked[key] = TrackedAttachment{IP: svc.IP, BusID: busid, LastAttachAt: now}
		} else {
			last := time.Time{}
			if hasPrev {
				last = prev.LastAttachAt
			}
			tracked[key] = TrackedAttachment{IP: svc.IP, BusID: busid, LastAttachAt: last}
		}
	}

	// Detach any tracked service that disappeared (mDNS goodbye TTL=0 or expired TTL)
	for goneKey, prev := range tracked {
		if _, alive := activeKeys[goneKey]; alive {
			continue
		}
		delete(tracked, goneKey)
		if p, attached, err := backend.FindAttachedPort(ctx, prev.IP, prev.BusID); err == nil && attached {
			logf("mDNS service %s disappeared; detaching port %s (%s/%s)", goneKey, p, prev.IP, prev.BusID)
			if derr := backend.Detach(ctx, p); derr != nil {
				logf("detach port %s failed: %v", p, derr)
			}
		}
	}
}

// RunOptions configures the USB/IP auto-attach loop.
type RunOptions struct {
	Host          string        // Fixed ESP32 IP/hostname (empty = mDNS auto-discover)
	Port          int           // Default 3240
	BusID         string        // Expected busid in fixed --host mode (default "1-1")
	ServiceType   string        // Default _usbip._tcp.local
	DeviceID      string        // Optional 4-hex ESP32 device ID filter
	Iface         string        // Optional local IPv4 address for mDNS multicast
	QueryInterval time.Duration // Active mDNS refresh interval (default 5s)
	AttachGrace   time.Duration // Grace window between attach retries (default 5s)
	USBIPBin      string        // Optional explicit usbip/usbip.exe binary path
	ReceiveMode   string        // Windows usbip-win2 receive mode (zero-copy|low-latency)
	Logger        *log.Logger
}

// Run executes the USB/IP auto-attach daemon until ctx is canceled.
func Run(ctx context.Context, opts RunOptions) error {
	if opts.Port <= 0 {
		opts.Port = DefaultPort
	}
	if opts.BusID == "" {
		opts.BusID = "1-1"
	}
	if opts.ServiceType == "" {
		opts.ServiceType = mdns.ServiceUSBIP
	}
	if opts.QueryInterval < time.Second {
		opts.QueryInterval = 5 * time.Second
	}
	if opts.AttachGrace <= 0 {
		opts.AttachGrace = DefaultAttachGrace
	}
	if opts.Logger == nil {
		opts.Logger = log.Default()
	}

	backend, err := NewPlatformBackend(opts.USBIPBin, opts.ReceiveMode, opts.Logger)
	if err != nil {
		return err
	}
	if err := backend.Prepare(ctx); err != nil {
		opts.Logger.Printf("USB/IP prepare warning (%s): %v", backend.Name(), err)
	}

	if host := strings.TrimSpace(opts.Host); host != "" {
		opts.Logger.Printf("USB/IP fixed-host mode (%s): watching %s:%d/%s",
			backend.Name(), host, opts.Port, opts.BusID)
		ticker := time.NewTicker(3 * time.Second)
		defer ticker.Stop()
		for {
			_, attached, err := backend.FindAttachedPort(ctx, host, opts.BusID)
			if err != nil {
				opts.Logger.Printf("usbip port check failed: %v", err)
			} else if !attached {
				opts.Logger.Printf("attaching %s:%d/%s...", host, opts.Port, opts.BusID)
				if aerr := backend.Attach(ctx, host, opts.Port, opts.BusID); aerr != nil {
					opts.Logger.Printf("attach failed: %v", aerr)
				} else {
					opts.Logger.Printf("successfully attached %s:%d/%s", host, opts.Port, opts.BusID)
				}
			}
			select {
			case <-ctx.Done():
				return nil
			case <-ticker.C:
			}
		}
	}

	tracked := make(map[string]TrackedAttachment)
	browser := mdns.NewBrowser(mdns.BrowserOptions{
		Iface:        opts.Iface,
		UseMulticast: true,
		Logger:       opts.Logger,
	})
	if err := browser.Open(); err != nil {
		return err
	}
	defer browser.Close()

	opts.Logger.Printf("Browsing mDNS %s for ESP32 USB/IP devices (backend=%s)...",
		opts.ServiceType, backend.Name())

	var nextQuery time.Time
	for {
		if ctx.Err() != nil {
			return nil
		}
		now := time.Now()
		if now.After(nextQuery) {
			_ = browser.SendQuery(opts.ServiceType)
			nextQuery = now.Add(opts.QueryInterval)
		}
		browser.Poll(500 * time.Millisecond)
		if ctx.Err() != nil {
			return nil
		}
		svcs := browser.Services(opts.ServiceType, opts.DeviceID)
		Reconcile(ctx, svcs, tracked, backend, time.Now(), opts.AttachGrace, opts.Logger)
	}
}
