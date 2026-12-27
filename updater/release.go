// The updater uses only the Go standard library. No runtime, token, or update
// server is needed on the user's computer.
package main

import (
	"context"
	"crypto/ed25519"
	"crypto/sha256"
	"crypto/x509"
	_ "embed"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"runtime"
	"strconv"
	"strings"
	"time"
	"unicode"
)

const repo = "skeellz01/blitz"
const latest = "https://api.github.com/repos/" + repo + "/releases/latest"
const assets = "https://github.com/" + repo + "/releases/download/"
const sums = "SHA256SUMS.txt"
const discoveryTimeout = 25 * time.Second
const maxArchive = 128 << 20

// Set at build time from PROJECT_VERSION.
var version string

//go:embed release.pub
var publicPEM []byte

type release struct {
	Tag        string `json:"tag_name"`
	Body       string `json:"body"`
	Draft      bool   `json:"draft"`
	Prerelease bool   `json:"prerelease"`
	Assets     []struct {
		Name string `json:"name"`
	} `json:"assets"`
}

// Accept only canonical stable tags. Tags are also used as path components.
func parseTag(tag string) ([3]uint64, bool) {
	var v [3]uint64
	if !strings.HasPrefix(tag, "v") {
		return v, false
	}
	parts := strings.Split(tag[1:], ".")
	if len(parts) != 3 {
		return v, false
	}
	for i, s := range parts {
		n, err := strconv.ParseUint(s, 10, 32)
		if err != nil || strconv.FormatUint(n, 10) != s {
			return v, false
		}
		v[i] = n
	}
	return v, true
}

func newer(tag, current string) bool {
	a, ok := parseTag(tag)
	b, valid := parseTag(current)
	if !ok || !valid {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return a[i] > b[i]
		}
	}
	return false
}

func packageName(tag string) string {
	if _, ok := parseTag(tag); !ok {
		return ""
	}
	switch runtime.GOOS + "/" + runtime.GOARCH {
	case "windows/amd64":
		return "blitz-" + tag[1:] + "-windows-x64.zip"
	case "darwin/arm64":
		return "blitz-" + tag[1:] + "-macos-arm64.tar.gz"
	case "linux/amd64":
		return "blitz-" + tag[1:] + "-ubuntu-24.04-x64.tar.gz"
	}
	return ""
}

func (r release) ready() bool {
	name := packageName(r.Tag)
	if name == "" {
		return false
	}
	found := map[string]int{}
	for _, a := range r.Assets {
		found[a.Name]++
	}
	return found[name] == 1 && found[sums] == 1 && found[sums+".sig"] == 1
}

func trustedURL(u *url.URL) bool {
	if u.Scheme != "https" || u.User != nil || u.Port() != "" {
		return false
	}
	switch u.Hostname() {
	case "api.github.com", "github.com", "release-assets.githubusercontent.com", "objects.githubusercontent.com", "github-releases.githubusercontent.com":
		return true
	}
	return false
}

var github = &http.Client{
	Timeout: 3 * time.Minute,
	CheckRedirect: func(req *http.Request, via []*http.Request) error {
		if len(via) > 5 || !trustedURL(req.URL) {
			return errors.New("untrusted GitHub redirect")
		}
		return nil
	},
}

func get(ctx context.Context, address string, limit int64, w io.Writer) error {
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, address, nil)
	if err != nil || !trustedURL(req.URL) {
		return errors.New("invalid GitHub URL")
	}
	req.Header.Set("User-Agent", "Blitz/"+version)
	res, err := github.Do(req)
	if err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			return errors.New("GitHub Releases timed out. Try again later")
		}
		return errors.New("could not connect to GitHub Releases")
	}
	defer res.Body.Close()
	if res.StatusCode != 200 {
		return fmt.Errorf("GitHub returned HTTP %d", res.StatusCode)
	}
	if res.ContentLength > limit {
		return errors.New("release file is too large")
	}
	n, err := io.Copy(w, io.LimitReader(res.Body, limit+1))
	if err != nil {
		return errors.New("release download interrupted")
	}
	if n > limit {
		return errors.New("release file exceeds size limit")
	}
	return nil
}

func metadata(ctx context.Context, address string, limit int64) ([]byte, error) {
	var b strings.Builder
	err := get(ctx, address, limit, &b)
	return []byte(b.String()), err
}

func discover() (release, error) {
	ctx, cancel := context.WithTimeout(context.Background(), discoveryTimeout)
	defer cancel()
	data, err := metadata(ctx, latest, 2<<20)
	var r release
	if err != nil {
		return r, err
	}
	if json.Unmarshal(data, &r) != nil || r.Draft || r.Prerelease {
		return r, errors.New("invalid stable release")
	}
	if _, ok := parseTag(r.Tag); !ok {
		return r, errors.New("unrecognized GitHub release version")
	}
	return r, nil
}

// Never print remote terminal control sequences or bidi overrides.
func cleanNotes(s string) string {
	return strings.Map(func(r rune) rune {
		if r == '\n' || unicode.IsPrint(r) {
			return r
		}
		return ' '
	}, s)
}

func verify(list, sig []byte, name string, key []byte) (string, error) {
	block, _ := pem.Decode(key)
	if block == nil {
		return "", errors.New("missing signing key")
	}
	k, err := x509.ParsePKIXPublicKey(block.Bytes)
	pk, ok := k.(ed25519.PublicKey)
	if err != nil || !ok || !ed25519.Verify(pk, list, sig) {
		return "", errors.New("release signature verification failed")
	}
	digest := ""
	for _, line := range strings.Split(string(list), "\n") {
		fields := strings.Fields(line)
		if len(fields) != 2 || fields[1] != name {
			continue
		}
		if digest != "" || len(fields[0]) != 64 || strings.Trim(fields[0], "0123456789abcdef") != "" {
			return "", errors.New("invalid signed checksum")
		}
		digest = fields[0]
	}
	if digest == "" {
		return "", errors.New("platform archive missing from signed checksums")
	}
	return digest, nil
}

type progress struct {
	n    int64
	last time.Time
}

func (p *progress) Write(b []byte) (int, error) {
	p.n += int64(len(b))
	if time.Since(p.last) < 100*time.Millisecond {
		return len(b), nil
	}
	p.last = time.Now()
	fmt.Printf("\rDownloading from GitHub  %.2f MiB", float64(p.n)/(1<<20))
	return len(b), nil
}

func download(ctx context.Context, tag, file string) error {
	base := assets + tag + "/"
	name := packageName(tag)
	list, err := metadata(ctx, base+sums, 65536)
	if err != nil {
		return err
	}
	sig, err := metadata(ctx, base+sums+".sig", ed25519.SignatureSize)
	if err != nil {
		return err
	}
	digest, err := verify(list, sig, name, publicPEM)
	if err != nil {
		return err
	}
	f, err := os.OpenFile(file, os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0600)
	if err != nil {
		return err
	}
	h := sha256.New()
	err = get(ctx, base+name, maxArchive, io.MultiWriter(f, h, &progress{}))
	fmt.Println()
	if closeErr := f.Close(); err == nil {
		err = closeErr
	}
	if err != nil {
		return err
	}
	if fmt.Sprintf("%x", h.Sum(nil)) != digest {
		return errors.New("download does not match the signed checksum")
	}
	return nil
}
