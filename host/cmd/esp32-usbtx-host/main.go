// esp32-usbtx-host is the single-binary cross-platform host daemon for esp32-usb-transmitter.
//
// Supported platforms:
//   - Windows (amd64/arm64): mDNS discovery, WIFI USB/IP auto-attach (usbip-win2),
//     embedded WHLK-signed driver installer, and native Windows SCM Service.
//   - Linux (amd64/arm64): mDNS discovery, WIFI USB/IP auto-attach (vhci-hcd),
//     WIFI HID (/dev/uhid) bridge, and systemd service management.
//   - macOS: mDNS LAN discovery (`discover`) and status diagnostics.
package main

import (
	"context"
	"flag"
	"fmt"
	"log"
	"os"
	"os/exec"
	"os/signal"
	"runtime"
	"sort"
	"strings"
	"sync"
	"syscall"
	"time"

	"github.com/jasper-zsh/esp32-usb-transmitter/host/internal/driver"
	"github.com/jasper-zsh/esp32-usb-transmitter/host/internal/mdns"
	"github.com/jasper-zsh/esp32-usb-transmitter/host/internal/service"
	"github.com/jasper-zsh/esp32-usb-transmitter/host/internal/uhid"
	"github.com/jasper-zsh/esp32-usb-transmitter/host/internal/usbip"
)

var (
	version   = "dev"
	commitSHA = "unknown"
)

func main() {
	log.SetFlags(log.LstdFlags)

	// If launched by Windows Service Control Manager, run in service mode directly.
	if service.IsWindowsService() {
		args := os.Args[1:]
		if len(args) == 0 {
			args = []string{"usbip"}
		}
		err := service.RunAsService(func(ctx context.Context, logger *log.Logger) error {
			return dispatchDaemonForService(ctx, args, logger)
		})
		if err != nil {
			os.Exit(1)
		}
		return
	}

	if len(os.Args) < 2 {
		printUsage()
		os.Exit(2)
	}

	sub := strings.ToLower(os.Args[1])
	rest := os.Args[2:]

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	var err error
	switch sub {
	case "discover":
		err = cmdDiscover(ctx, rest)
	case "usbip":
		err = cmdUSBIP(ctx, rest, log.Default())
	case "uhid":
		err = cmdUHID(ctx, rest, log.Default())
	case "all":
		err = cmdAll(ctx, rest, log.Default())
	case "driver":
		err = cmdDriver(ctx, rest)
	case "check":
		err = cmdCheck(ctx, rest)
	case "install":
		err = cmdInstall(ctx, rest)
	case "uninstall":
		err = cmdUninstall(ctx, rest)
	case "version", "-v", "--version":
		printVersion()
		return
	case "help", "-h", "--help":
		printUsage()
		return
	default:
		fmt.Fprintf(os.Stderr, "Unknown command: %s\n\n", sub)
		printUsage()
		os.Exit(2)
	}

	if err != nil {
		fmt.Fprintf(os.Stderr, "Error: %v\n", err)
		os.Exit(1)
	}
}

func dispatchDaemonForService(ctx context.Context, args []string, logger *log.Logger) error {
	if len(args) == 0 {
		return cmdUSBIP(ctx, nil, logger)
	}
	switch strings.ToLower(args[0]) {
	case "usbip":
		return cmdUSBIP(ctx, args[1:], logger)
	case "uhid":
		return cmdUHID(ctx, args[1:], logger)
	case "all":
		return cmdAll(ctx, args[1:], logger)
	default:
		return cmdUSBIP(ctx, args, logger)
	}
}

func printVersion() {
	name, _, payload := driver.EmbeddedInfo()
	drv := "none"
	if len(payload) > 0 {
		drv = fmt.Sprintf("%s (%.1f MiB)", name, float64(len(payload))/(1024*1024))
	}
	fmt.Printf("esp32-usbtx-host %s (%s) %s/%s | embedded-driver: %s\n",
		version, commitSHA, runtime.GOOS, runtime.GOARCH, drv)
}

func printUsage() {
	fmt.Printf(`esp32-usbtx-host — All-in-One host daemon for esp32-usb-transmitter (%s/%s)

Usage:
  esp32-usbtx-host <command> [flags]

Commands:
  discover    Browse LAN mDNS / DNS-SD services (_usbip._tcp, _uhid._tcp, _http._tcp)
  usbip       Run WIFI USB/IP auto-attach daemon (Windows usbip-win2 / Linux vhci-hcd)
  uhid        Run WIFI HID (/dev/uhid) bridge daemon (Linux only)
  all         Run both USB/IP and UHID daemons concurrently (Linux)
  driver      Manage embedded WHLK usbip-win2 driver on Windows (status|install|uninstall)
  check       Verify OS prerequisites, driver readiness, interfaces, and mDNS
  install     One-click setup: install embedded driver (Windows) + register & start OS service
  uninstall   Stop & remove OS service (Windows: pass --purge-driver to also remove driver)
  version     Print binary version and embedded driver payload info
`, runtime.GOOS, runtime.GOARCH)
}

func cmdDiscover(ctx context.Context, args []string) error {
	fs := flag.NewFlagSet("discover", flag.ContinueOnError)
	svcArg := fs.String("service", "all", "Service type (_usbip._tcp.local, _uhid._tcp.local, _http._tcp.local, or 'all')")
	deviceID := fs.String("device-id", "", "Filter by 4-hex ESP32 device id (TXT id=)")
	iface := fs.String("iface", "", "Local IPv4 interface address for multicast")
	timeoutSec := fs.Float64("timeout", 3.0, "Discovery window in seconds")
	if err := fs.Parse(args); err != nil {
		return err
	}

	var targets []string
	if strings.EqualFold(*svcArg, "all") {
		targets = []string{mdns.ServiceUSBIP, mdns.ServiceUHID, mdns.ServiceHTTP}
	} else {
		targets = []string{mdns.NormalizeServiceType(*svcArg)}
	}

	items, err := mdns.DiscoverServices(
		ctx,
		targets,
		time.Duration(*timeoutSec*float64(time.Second)),
		*deviceID,
		false,
		mdns.BrowserOptions{
			Iface:        *iface,
			UseMulticast: true,
			Logger:       log.Default(),
		},
	)
	if err != nil {
		return err
	}
	if len(items) == 0 {
		fmt.Println("No matching mDNS services found.")
		return nil
	}
	for _, item := range items {
		keys := make([]string, 0, len(item.TXT))
		for k := range item.TXT {
			keys = append(keys, k)
		}
		sort.Strings(keys)
		parts := make([]string, 0, len(keys))
		for _, k := range keys {
			parts = append(parts, fmt.Sprintf("%s=%s", k, item.TXT[k]))
		}
		fmt.Printf("%-18s %-28s %s (%s:%d)  %s\n",
			item.ServiceType, item.Name, item.Hostname, item.IP, item.Port, strings.Join(parts, " "))
	}
	return nil
}

func cmdUSBIP(ctx context.Context, args []string, logger *log.Logger) error {
	fs := flag.NewFlagSet("usbip", flag.ContinueOnError)
	host := fs.String("host", "", "Fixed ESP32 IP or .local hostname (empty = mDNS auto-discover)")
	port := fs.Int("port", usbip.DefaultPort, "USB/IP TCP port (3240)")
	busid := fs.String("busid", "1-1", "Expected busid when --host is fixed")
	svcType := fs.String("service", mdns.ServiceUSBIP, "DNS-SD service type")
	deviceID := fs.String("device-id", "", "Optional 4-hex ESP32 device ID filter")
	iface := fs.String("iface", "", "Optional local IPv4 address for mDNS multicast")
	queryInterval := fs.Float64("query-interval", 5.0, "Active mDNS refresh interval in seconds")
	usbipBin := fs.String("usbip-bin", "", "Optional explicit path to usbip / usbip.exe")
	receiveMode := fs.String("receive-mode", "", "Windows usbip-win2 receive mode (zero-copy or low-latency)")
	if err := fs.Parse(args); err != nil {
		return err
	}

	return usbip.Run(ctx, usbip.RunOptions{
		Host:          *host,
		Port:          *port,
		BusID:         *busid,
		ServiceType:   *svcType,
		DeviceID:      *deviceID,
		Iface:         *iface,
		QueryInterval: time.Duration(*queryInterval * float64(time.Second)),
		USBIPBin:      *usbipBin,
		ReceiveMode:   *receiveMode,
		Logger:        logger,
	})
}

func cmdUHID(ctx context.Context, args []string, logger *log.Logger) error {
	fs := flag.NewFlagSet("uhid", flag.ContinueOnError)
	host := fs.String("host", "", "Fixed ESP32 IP or .local hostname (empty = mDNS auto-discover)")
	port := fs.Int("port", uhid.DefaultTCPPort, "ESP32 WIFI_HID TCP port (5555)")
	svcType := fs.String("service", mdns.ServiceUHID, "DNS-SD service type")
	deviceID := fs.String("device-id", "", "Optional 4-hex ESP32 device ID filter")
	iface := fs.String("iface", "", "Optional local IPv4 address for mDNS multicast")
	if err := fs.Parse(args); err != nil {
		return err
	}

	return uhid.Run(ctx, uhid.RunOptions{
		Host:        *host,
		Port:        *port,
		ServiceType: *svcType,
		DeviceID:    *deviceID,
		Iface:       *iface,
		Logger:      logger,
	})
}

func cmdAll(ctx context.Context, args []string, logger *log.Logger) error {
	fs := flag.NewFlagSet("all", flag.ContinueOnError)
	host := fs.String("host", "", "Fixed ESP32 IP or .local hostname (empty = mDNS auto-discover)")
	deviceID := fs.String("device-id", "", "Optional 4-hex ESP32 device ID filter")
	iface := fs.String("iface", "", "Optional local IPv4 address for mDNS multicast")
	receiveMode := fs.String("receive-mode", "", "Windows usbip-win2 receive mode")
	if err := fs.Parse(args); err != nil {
		return err
	}

	if !uhid.Supported() {
		return usbip.Run(ctx, usbip.RunOptions{
			Host:        *host,
			DeviceID:    *deviceID,
			Iface:       *iface,
			ReceiveMode: *receiveMode,
			Logger:      logger,
		})
	}

	var wg sync.WaitGroup
	errCh := make(chan error, 2)
	runCtx, cancel := context.WithCancel(ctx)
	defer cancel()

	wg.Add(2)
	go func() {
		defer wg.Done()
		if err := usbip.Run(runCtx, usbip.RunOptions{
			Host:     *host,
			DeviceID: *deviceID,
			Iface:    *iface,
			Logger:   logger,
		}); err != nil && runCtx.Err() == nil {
			errCh <- fmt.Errorf("usbip: %w", err)
		}
	}()
	go func() {
		defer wg.Done()
		if err := uhid.Run(runCtx, uhid.RunOptions{
			Host:     *host,
			DeviceID: *deviceID,
			Iface:    *iface,
			Logger:   logger,
		}); err != nil && runCtx.Err() == nil {
			errCh <- fmt.Errorf("uhid: %w", err)
		}
	}()

	select {
	case err := <-errCh:
		cancel()
		wg.Wait()
		return err
	case <-ctx.Done():
		cancel()
		wg.Wait()
		return nil
	}
}

func cmdDriver(ctx context.Context, args []string) error {
	if len(args) == 0 {
		args = []string{"status"}
	}
	action := strings.ToLower(args[0])
	rest := args[1:]

	switch action {
	case "status":
		st := driver.GetStatus(ctx)
		fmt.Printf("Platform:        %s/%s\n", runtime.GOOS, runtime.GOARCH)
		fmt.Printf("Embedded Driver: %v", st.Embedded)
		if st.Embedded {
			fmt.Printf(" (%s, %.1f MiB)", st.EmbeddedName, float64(st.EmbeddedSize)/(1024*1024))
		}
		fmt.Println()
		fmt.Printf("usbip.exe:       %s\n", fallback(st.USBIPBin, "(not found)"))
		if st.USBIPVersion != "" {
			fmt.Printf("usbip version:   %s\n", st.USBIPVersion)
		}
		fmt.Printf("usbip2_ude:      %v\n", st.UdeInstalled)
		fmt.Printf("usbip2_filter:   %v\n", st.FilterInstalled)
		fmt.Printf("Driver Ready:    %v (%s)\n", st.DriverReady, st.Detail)
		return nil

	case "install":
		fs := flag.NewFlagSet("driver install", flag.ContinueOnError)
		force := fs.Bool("force", false, "Reinstall even if usbip-win2 is already active")
		installer := fs.String("installer", "", "Optional external usbip-win2 installer exe path")
		if err := fs.Parse(rest); err != nil {
			return err
		}
		_, err := driver.Install(ctx, driver.InstallOptions{
			Force:         *force,
			InstallerPath: *installer,
		}, log.Default())
		return err

	case "uninstall":
		return driver.Uninstall(ctx, log.Default())

	default:
		return fmt.Errorf("unknown driver action %q (expected status|install|uninstall)", action)
	}
}

func cmdCheck(ctx context.Context, args []string) error {
	fs := flag.NewFlagSet("check", flag.ContinueOnError)
	iface := fs.String("iface", "", "Local IPv4 interface address for mDNS probe")
	probe := fs.Bool("probe", true, "Run a 2-second LAN mDNS discovery probe")
	if err := fs.Parse(args); err != nil {
		return err
	}

	printVersion()
	fmt.Printf("OS Service:      %s\n", service.ServiceStatus())

	switch runtime.GOOS {
	case "windows":
		st := driver.GetStatus(ctx)
		fmt.Printf("[%-4s] usbip-win2 driver: %s\n", okTag(st.DriverReady), st.Detail)
		if st.USBIPBin != "" {
			fmt.Printf("       usbip.exe: %s (%s)\n", st.USBIPBin, st.USBIPVersion)
		}
		fmt.Printf("[INFO] BLE HID: native Windows Bluetooth HOGP (zero daemon required)\n")
	case "linux":
		_, uhidErr := os.Stat("/dev/uhid")
		fmt.Printf("[%-4s] /dev/uhid (WIFI_HID & BLE_HID)\n", okTag(uhidErr == nil))
		usbipPath, usbipErr := exec.LookPath("usbip")
		fmt.Printf("[%-4s] usbip CLI: %s\n", okTag(usbipErr == nil), fallback(usbipPath, "missing"))
		_, vhciErr := os.Stat("/sys/devices/platform/vhci_hcd.0")
		fmt.Printf("[%-4s] vhci-hcd kernel driver loaded\n", okTag(vhciErr == nil))
	}

	addrs := mdns.DetectLocalIPv4Addrs()
	ipStrs := make([]string, 0, len(addrs))
	for _, ip := range addrs {
		ipStrs = append(ipStrs, ip.String())
	}
	fmt.Printf("[%-4s] Active LAN IPv4 interfaces: %s\n", okTag(len(ipStrs) > 0), fallback(strings.Join(ipStrs, ", "), "(none)"))

	if *probe {
		fmt.Println("Probing LAN mDNS (_usbip._tcp, _uhid._tcp, _http._tcp) for 2s...")
		found, err := mdns.DiscoverServices(
			ctx,
			[]string{mdns.ServiceUSBIP, mdns.ServiceUHID, mdns.ServiceHTTP},
			2*time.Second,
			"",
			false,
			mdns.BrowserOptions{Iface: *iface, UseMulticast: true},
		)
		if err != nil {
			fmt.Printf("[WARN] mDNS probe error: %v\n", err)
		} else if len(found) == 0 {
			fmt.Println("[INFO] No ESP32 services answered within 2s (verify ESP32 is on the same L2 LAN in Wi-Fi mode)")
		} else {
			for _, item := range found {
				fmt.Printf("[OK  ] Found %s -> %s (%s:%d) usb=%v busid=%s %s:%s %q\n",
					item.ServiceType, item.Hostname, item.IP, item.Port,
					item.USBAttached(), item.BusID(), item.VID(), item.PID(), item.Product())
			}
		}
	}
	return nil
}

func cmdInstall(ctx context.Context, args []string) error {
	fs := flag.NewFlagSet("install", flag.ContinueOnError)
	host := fs.String("host", "", "Optional fixed ESP32 IP (leave empty for mDNS auto-discovery)")
	port := fs.Int("port", usbip.DefaultPort, "USB/IP TCP port")
	busid := fs.String("busid", "1-1", "Fixed busid when --host is set")
	deviceID := fs.String("device-id", "", "Optional 4-hex ESP32 device ID filter")
	iface := fs.String("iface", "", "Optional local IPv4 address for mDNS multicast")
	receiveMode := fs.String("receive-mode", "", "Windows usbip-win2 receive mode (zero-copy or low-latency)")
	mode := fs.String("mode", "all", "Linux daemon mode (all|usbip|uhid)")
	skipDriver := fs.Bool("skip-driver", false, "Windows: skip installing embedded usbip-win2 driver")
	forceDriver := fs.Bool("force-driver", false, "Windows: force reinstalling usbip-win2 driver")
	installer := fs.String("installer", "", "Windows: external usbip-win2 installer path override")
	if err := fs.Parse(args); err != nil {
		return err
	}

	return service.Install(ctx, service.InstallOptions{
		Host:        *host,
		Port:        *port,
		BusID:       *busid,
		DeviceID:    *deviceID,
		Iface:       *iface,
		ReceiveMode: *receiveMode,
		Mode:        *mode,
		SkipDriver:  *skipDriver,
		ForceDriver: *forceDriver,
		Installer:   *installer,
	}, log.Default())
}

func cmdUninstall(ctx context.Context, args []string) error {
	fs := flag.NewFlagSet("uninstall", flag.ContinueOnError)
	purgeDriver := fs.Bool("purge-driver", false, "Windows: also uninstall the usbip-win2 kernel driver")
	if err := fs.Parse(args); err != nil {
		return err
	}
	return service.Uninstall(ctx, *purgeDriver, log.Default())
}

func okTag(ok bool) string {
	if ok {
		return "OK"
	}
	return "MISS"
}

func fallback(s, def string) string {
	if strings.TrimSpace(s) == "" {
		return def
	}
	return s
}
