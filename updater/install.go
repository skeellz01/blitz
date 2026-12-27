package main

import (
	"context"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"strings"
	"time"
)

func lock(path string) (*os.File, error) {
	f, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return nil, err
	}
	if err = lockFile(f); err != nil {
		f.Close()
		return nil, err
	}
	return f, nil
}

func executable(root string) string { return filepath.Join(root, "bin", "blitz"+suffix) }
func helper(tag string) string      { return "blitz-updater-" + tag[1:] + suffix }

func checkPackage(root, tag string) error {
	marker, err := os.ReadFile(filepath.Join(root, ".blitz-package"))
	if err != nil || string(marker) != tag+"\n" {
		return errors.New("expected the complete, matching Blitz release folder")
	}
	for _, file := range []string{"bin/blitz" + suffix, "bin/blitz-native-host" + suffix, "bin/" + helper(tag), "share/blitz/browser-extension/manifest.json"} {
		if st, err := os.Lstat(filepath.Join(root, file)); err != nil || !st.Mode().IsRegular() {
			return errors.New("incomplete Blitz package")
		}
	}
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	output, err := exec.CommandContext(ctx, executable(root), "--version").Output()
	if err != nil || strings.TrimSpace(string(output)) != "Blitz "+tag[1:] {
		return errors.New("Blitz version check failed")
	}
	return nil
}

// Serialize against the desktop and browser launchers. Stop requests use
// the same checkpoint and shutdown path as blitz --stop-service.
func checkpoint(root, data string) error {
	path := filepath.Join(data, "service.lock")
	if idle, err := lock(path); err == nil {
		return idle.Close()
	}
	fmt.Println("Saving active downloads. They will remain paused after restart.")
	ctx, cancel := context.WithTimeout(context.Background(), 100*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, executable(root), "--stop-service", "--data-dir", data)
	cmd.Stderr = os.Stderr
	if err := cmd.Run(); err != nil {
		return errors.New("could not safely stop the download service")
	}
	for i := 0; i < 50; i++ {
		if idle, err := lock(path); err == nil {
			return idle.Close()
		}
		time.Sleep(100 * time.Millisecond)
	}
	return errors.New("download service is still running")
}

type replacement struct {
	target, backup   string
	saved, installed bool
}

// Keep unrelated files intact. Each destination is saved on the same volume
// before replacement. The running helper has a versioned filename on Windows.
func replaceFiles(root, next, backup string, verify func() error) (err error) {
	var changes []replacement
	defer func() {
		if err == nil {
			return
		}
		for i := len(changes) - 1; i >= 0; i-- {
			c := changes[i]
			if c.installed {
				err = errors.Join(err, os.Remove(c.target))
			}
			if c.saved {
				err = errors.Join(err, os.Rename(c.backup, c.target))
			}
		}
	}()
	err = filepath.WalkDir(next, func(path string, d fs.DirEntry, walkErr error) error {
		if walkErr != nil {
			return walkErr
		}
		if path == next {
			return nil
		}
		rel, e := filepath.Rel(next, path)
		if e != nil {
			return e
		}
		target := filepath.Join(root, rel)
		old, e := os.Lstat(target)
		if e != nil && !os.IsNotExist(e) {
			return e
		}
		if d.IsDir() {
			if old == nil {
				return os.Mkdir(target, 0755)
			}
			if !old.IsDir() || old.Mode()&os.ModeSymlink != 0 {
				return errors.New("unexpected destination directory")
			}
			return nil
		}
		if !d.Type().IsRegular() || (old != nil && !old.Mode().IsRegular()) {
			return errors.New("unexpected destination file")
		}
		saved := filepath.Join(backup, rel)
		if old != nil {
			if e = os.MkdirAll(filepath.Dir(saved), 0700); e != nil {
				return e
			}
			e = os.Rename(target, saved)
			// The service can release its lock slightly before Windows unmaps its image.
			for retries := 0; suffix == ".exe" && e != nil && retries < 20; retries++ {
				time.Sleep(100 * time.Millisecond)
				e = os.Rename(target, saved)
			}
			if e != nil {
				return e
			}
		}
		changes = append(changes, replacement{target: target, backup: saved, saved: old != nil})
		if e = os.Rename(path, target); e != nil {
			return e
		}
		changes[len(changes)-1].installed = true
		return nil
	})
	if err == nil {
		err = verify()
	}
	return err
}

func install(root, data, tag string) error {
	if !newer(tag, "v"+version) {
		return errors.New("refusing a downgrade or invalid version")
	}
	guard, err := lock(filepath.Join(root, ".blitz-update.lock"))
	if err != nil {
		return errors.New("installation folder is busy or read-only. Close other copies or use a writable release folder")
	}
	defer guard.Close()
	if err = checkPackage(root, "v"+version); err != nil {
		return err
	}
	work, err := os.MkdirTemp(root, ".blitz-stage-")
	if err != nil {
		return err
	}
	cleanup := true
	defer func() {
		if cleanup {
			os.RemoveAll(work)
		}
	}()
	archive := filepath.Join(work, "release")
	next := filepath.Join(work, "next")
	if err = download(context.Background(), tag, archive); err != nil {
		return err
	}
	fmt.Println("Signature and archive verified. Checking the new version…")
	if err = unpack(archive, next, packageName(tag)); err != nil {
		return err
	}
	if err = checkPackage(next, tag); err != nil {
		return err
	}
	launcher, err := lock(filepath.Join(data, "service-start.lock"))
	if err != nil {
		return errors.New("another Blitz launcher is busy")
	}
	defer launcher.Close()
	if err = checkpoint(root, data); err != nil {
		return err
	}
	history, err := lock(filepath.Join(data, "history.lock"))
	if err != nil {
		return errors.New("close standalone Blitz before installing an update")
	}
	defer history.Close()
	// Keep Ctrl+C from interrupting the file swap or its rollback.
	interrupts := make(chan os.Signal, 1)
	signal.Notify(interrupts, os.Interrupt)
	defer signal.Stop(interrupts)
	err = replaceFiles(root, next, filepath.Join(work, "previous"), func() error { return checkPackage(root, tag) })
	if err != nil {
		cleanup = false
		return fmt.Errorf("installation failed, attempted rollback. Recovery files: %s. %w", work, err)
	}
	fmt.Println("Installed Blitz", tag)
	return nil
}
