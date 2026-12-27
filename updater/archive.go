package main

import (
	"archive/tar"
	"archive/zip"
	"compress/gzip"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
)

const maxExpanded = 512 << 20

// Archives have exactly one versioned top-level directory. Never unpack
// links, absolute paths, device files or components outside that directory.
func unpack(archive, dest, name string) error {
	prefix := strings.TrimSuffix(strings.TrimSuffix(name, ".tar.gz"), ".zip")
	budget := int64(maxExpanded)
	entries := 0
	extract := func(path string, mode os.FileMode, size int64, r io.Reader) error {
		entries++
		if entries > 8192 || strings.ContainsAny(path, "\\:") || size < 0 || size > budget {
			return errors.New("invalid archive entry")
		}
		path = strings.TrimSuffix(path, "/")
		if path == prefix && mode.IsDir() {
			return nil
		}
		if !strings.HasPrefix(path, prefix+"/") {
			return errors.New("unexpected release folder")
		}
		rel, err := filepath.Localize(path[len(prefix)+1:])
		if err != nil || rel == "." || !filepath.IsLocal(rel) {
			return errors.New("invalid archive path")
		}
		target := filepath.Join(dest, rel)
		if mode.IsDir() {
			return os.MkdirAll(target, 0755)
		}
		if !mode.IsRegular() {
			return errors.New("only regular release files are allowed")
		}
		budget -= size
		if err := os.MkdirAll(filepath.Dir(target), 0755); err != nil {
			return err
		}
		perm := os.FileMode(0644)
		if mode&0111 != 0 {
			perm = 0755
		}
		f, err := os.OpenFile(target, os.O_CREATE|os.O_EXCL|os.O_WRONLY, perm)
		if err != nil {
			return err
		}
		n, err := io.Copy(f, io.LimitReader(r, size+1))
		if err == nil && n != size {
			err = errors.New("incorrect archive entry length")
		}
		if err == nil {
			err = f.Sync()
		}
		if closeErr := f.Close(); err == nil {
			err = closeErr
		}
		return err
	}
	if strings.HasSuffix(name, ".zip") {
		z, err := zip.OpenReader(archive)
		if err != nil {
			return err
		}
		defer z.Close()
		for _, item := range z.File {
			r, err := item.Open()
			if err != nil {
				return err
			}
			err = extract(item.Name, item.Mode(), int64(item.UncompressedSize64), r)
			r.Close()
			if err != nil {
				return err
			}
		}
		return nil
	}
	f, err := os.Open(archive)
	if err != nil {
		return err
	}
	defer f.Close()
	gz, err := gzip.NewReader(f)
	if err != nil {
		return err
	}
	defer gz.Close()
	tr := tar.NewReader(io.LimitReader(gz, maxExpanded+16<<20))
	for {
		h, err := tr.Next()
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return err
		}
		if h.Typeflag != tar.TypeReg && h.Typeflag != tar.TypeDir {
			return fmt.Errorf("unsupported release entry type %d", h.Typeflag)
		}
		if err := extract(h.Name, h.FileInfo().Mode(), h.Size, tr); err != nil {
			return err
		}
	}
}
