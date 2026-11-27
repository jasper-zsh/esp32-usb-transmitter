package service

import (
	"os"
	"path/filepath"
	"testing"
)

func TestRotatingFileWriter(t *testing.T) {
	dir := t.TempDir()
	logPath := filepath.Join(dir, "host.log")
	w, err := NewRotatingFileWriter(logPath, 64)
	if err != nil {
		t.Fatalf("NewRotatingFileWriter: %v", err)
	}
	defer w.Close()

	for i := 0; i < 4; i++ {
		if _, err := w.Write([]byte("0123456789abcdef0123456789abcdef\n")); err != nil {
			t.Fatalf("Write %d: %v", i, err)
		}
	}
	if _, err := os.Stat(logPath + ".old"); err != nil {
		t.Fatalf("expected rotated .old backup file: %v", err)
	}
}

func TestCopyExecutable(t *testing.T) {
	dir := t.TempDir()
	src := filepath.Join(dir, "src.bin")
	dst := filepath.Join(dir, "sub", "dst.bin")
	if err := os.WriteFile(src, []byte("hello-binary"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := CopyExecutable(src, dst); err != nil {
		t.Fatalf("CopyExecutable: %v", err)
	}
	got, err := os.ReadFile(dst)
	if err != nil || string(got) != "hello-binary" {
		t.Fatalf("dst content=%q err=%v", string(got), err)
	}
	// Copying to same path must be a safe no-op
	if err := CopyExecutable(dst, dst); err != nil {
		t.Fatalf("self CopyExecutable: %v", err)
	}
}
