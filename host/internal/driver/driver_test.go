package driver

import (
	"reflect"
	"testing"
)

func TestVerifySHA256(t *testing.T) {
	// SHA-256("") = e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855
	got, ok := VerifySHA256(nil, "E3B0C44298FC1C149AFBF4C8996FB92427AE41E4649B934CA495991B7852B855")
	if !ok {
		t.Fatalf("expected match, got %s", got)
	}
	if _, ok := VerifySHA256([]byte("abc"), "0000"); ok {
		t.Fatalf("expected mismatch")
	}
}

func TestParseUninstallExecutable(t *testing.T) {
	cases := []struct {
		in   string
		want string
	}{
		{`"C:\Program Files\USBip\unins000.exe"`, `C:\Program Files\USBip\unins000.exe`},
		{`"C:\Program Files\USBip\unins000.exe" /SILENT`, `C:\Program Files\USBip\unins000.exe`},
		{`C:\Program Files\USBip\unins000.exe /VERYSILENT`, `C:\Program Files\USBip\unins000.exe`},
		{`C:\USBip\unins000.exe`, `C:\USBip\unins000.exe`},
		{``, ``},
	}
	for _, tc := range cases {
		if got := ParseUninstallExecutable(tc.in); got != tc.want {
			t.Errorf("ParseUninstallExecutable(%q) = %q, want %q", tc.in, got, tc.want)
		}
	}
}

func TestBuildSilentInstallArgs(t *testing.T) {
	got := BuildSilentInstallArgs(`C:\Temp\install.log`)
	want := []string{
		"/VERYSILENT",
		"/SUPPRESSMSGBOXES",
		"/NORESTART",
		"/COMPONENTS=main,client",
		"/TASKS=vcredist",
		`/LOG=C:\Temp\install.log`,
	}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("got %v want %v", got, want)
	}
}
