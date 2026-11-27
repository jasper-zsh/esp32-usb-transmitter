package service

import (
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sync"
)

// RotatingFileWriter is a simple size-bounded file logger (keeps at most 1 .old backup).
type RotatingFileWriter struct {
	path     string
	maxBytes int64

	mu   sync.Mutex
	file *os.File
	size int64
}

func NewRotatingFileWriter(path string, maxBytes int64) (*RotatingFileWriter, error) {
	if maxBytes <= 0 {
		maxBytes = 5 * 1024 * 1024
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return nil, err
	}
	f, err := os.OpenFile(path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o644)
	if err != nil {
		return nil, err
	}
	st, err := f.Stat()
	var sz int64
	if err == nil {
		sz = st.Size()
	}
	return &RotatingFileWriter{
		path:     path,
		maxBytes: maxBytes,
		file:     f,
		size:     sz,
	}, nil
}

func (w *RotatingFileWriter) Write(p []byte) (int, error) {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.file == nil {
		return 0, io.ErrClosedPipe
	}
	if w.size+int64(len(p)) > w.maxBytes {
		_ = w.file.Close()
		backup := w.path + ".old"
		_ = os.Remove(backup)
		_ = os.Rename(w.path, backup)
		f, err := os.OpenFile(w.path, os.O_CREATE|os.O_TRUNC|os.O_WRONLY, 0o644)
		if err != nil {
			w.file = nil
			return 0, err
		}
		w.file = f
		w.size = 0
	}
	n, err := w.file.Write(p)
	w.size += int64(n)
	return n, err
}

func (w *RotatingFileWriter) Close() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.file == nil {
		return nil
	}
	err := w.file.Close()
	w.file = nil
	return err
}

// InstallOptions defines parameters for OS service installation.
type InstallOptions struct {
	Host        string
	Port        int
	BusID       string
	DeviceID    string
	Iface       string
	ReceiveMode string
	Mode        string // Linux: "all", "usbip", "uhid"
	SkipDriver  bool   // Windows: skip embedded driver install
	ForceDriver bool   // Windows: force driver reinstall
	Installer   string // Windows: optional external usbip-win2 installer exe
}

// CopyExecutable copies srcPath to dstPath atomically where possible.
func CopyExecutable(srcPath, dstPath string) error {
	srcAbs, err := filepath.Abs(srcPath)
	if err != nil {
		return err
	}
	dstAbs, err := filepath.Abs(dstPath)
	if err != nil {
		return err
	}
	if srcAbs == dstAbs {
		return nil
	}
	if err := os.MkdirAll(filepath.Dir(dstAbs), 0o755); err != nil {
		return err
	}
	in, err := os.Open(srcAbs)
	if err != nil {
		return err
	}
	defer in.Close()

	tmp := dstAbs + ".tmp"
	out, err := os.OpenFile(tmp, os.O_CREATE|os.O_TRUNC|os.O_WRONLY, 0o755)
	if err != nil {
		return err
	}
	if _, err := io.Copy(out, in); err != nil {
		_ = out.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := out.Close(); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	if err := os.Rename(tmp, dstAbs); err != nil {
		// On Windows, Rename fails if target exists; remove then rename.
		_ = os.Remove(dstAbs)
		if err2 := os.Rename(tmp, dstAbs); err2 != nil {
			_ = os.Remove(tmp)
			return fmt.Errorf("replace %s: %w", dstAbs, err2)
		}
	}
	return nil
}
