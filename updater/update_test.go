package main

import (
	"archive/tar"
	"archive/zip"
	"bytes"
	"compress/gzip"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/sha256"
	"crypto/x509"
	"encoding/pem"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// The fixture package uses a copy of this test executable as its version probe.
func TestMain(m *testing.M) {
	if len(os.Args) == 2 && os.Args[1] == "--version" {
		path, _ := os.Executable()
		marker, _ := os.ReadFile(filepath.Join(filepath.Dir(path), "..", ".blitz-package"))
		fmt.Print("Blitz " + strings.TrimPrefix(string(marker), "v"))
		return
	}
	version = "1.2.0"
	os.Exit(m.Run())
}

func must(t *testing.T, err error) {
	t.Helper()
	if err != nil {
		t.Fatal(err)
	}
}

type transport func(*http.Request) (*http.Response, error)

func (f transport) RoundTrip(r *http.Request) (*http.Response, error) { return f(r) }
func mock(t *testing.T, files map[string][]byte) *int {
	old := github.Transport
	t.Cleanup(func() { github.Transport = old })
	count := 0
	github.Transport = transport(func(r *http.Request) (*http.Response, error) {
		count++
		b, ok := files[r.URL.String()]
		if !ok {
			t.Errorf("unexpected request %s", r.URL)
			return nil, errors.New("unexpected request")
		}
		return &http.Response{StatusCode: 200, Body: io.NopCloser(bytes.NewReader(b)), ContentLength: int64(len(b))}, nil
	})
	return &count
}

const targetTag = "v1.2.1"

func TestDiscoveryAndConsent(t *testing.T) {
	for _, tag := range []string{"v1.1.99", "v1.2.0", "v1.02.1", "v2.0.0-beta", "2.0.0", "v2.0.0/..", ""} {
		if newer(tag, "v1.2.0") {
			t.Fatal(tag)
		}
	}
	if !newer("v1.10.0", "v1.9.9") {
		t.Fatal("lexical comparison")
	}
	for _, addr := range []string{"http://github.com", "https://github.com.evil.test", "https://user@github.com", "https://github.com:8443"} {
		u, err := url.Parse(addr)
		must(t, err)
		if trustedURL(u) {
			t.Fatal(addr)
		}
	}
	name := packageName(targetTag)
	if name == "" {
		t.Skip("no archive for host")
	}
	meta := fmt.Sprintf(`{"tag_name":"v1.2.1","body":"test\u001b[2J","assets":[{"name":"%s"},{"name":"SHA256SUMS.txt"},{"name":"SHA256SUMS.txt.sig"}]}`, name)
	calls := mock(t, map[string][]byte{latest: []byte(meta)})
	s := state{t.TempDir()}
	must(t, s.preference(false))
	_, err := s.check(true)
	must(t, err)
	if *calls != 0 {
		t.Fatal("disabled check")
	}
	must(t, s.preference(true))
	r, err := s.check(true)
	must(t, err)
	_, err = s.check(true)
	must(t, err)
	if *calls != 1 || s.read(s.notice()) != targetTag {
		t.Fatal("invalid daily check")
	}
	installs := 0
	apply := func(tag string) error {
		if tag != targetTag {
			t.Fatal(tag)
		}
		installs++
		return nil
	}
	for _, input := range []string{"", "\n", "yes\n", "install v1.2.2\n", "install v1.2.1", "skip\n"} {
		var output bytes.Buffer
		ok, err := review(s, r, strings.NewReader(input), &output, apply)
		must(t, err)
		if ok || installs != 0 || strings.Contains(output.String(), "\x1b") {
			t.Fatal(input)
		}
	}
	r, err = s.check(false)
	must(t, err)
	if s.read(s.notice()) != "" || s.read("skip") != targetTag {
		t.Fatal("skip not respected")
	}
	ok, err := review(s, r, strings.NewReader("install v1.2.1\n"), io.Discard, apply)
	must(t, err)
	if !ok || installs != 1 {
		t.Fatal("approval failed")
	}
	r.Assets = nil
	_, err = review(s, r, strings.NewReader("install v1.2.1\n"), io.Discard, apply)
	if err == nil || installs != 1 {
		t.Fatal("unsigned update offered")
	}
}

func archiveBytes(t *testing.T, name string, files map[string][]byte) []byte {
	var b bytes.Buffer
	prefix := strings.TrimSuffix(strings.TrimSuffix(name, ".tar.gz"), ".zip") + "/"
	if strings.HasSuffix(name, ".zip") {
		z := zip.NewWriter(&b)
		for path, data := range files {
			h := &zip.FileHeader{Name: prefix + path}
			h.SetMode(0755)
			w, err := z.CreateHeader(h)
			must(t, err)
			_, err = w.Write(data)
			must(t, err)
		}
		must(t, z.Close())
	} else {
		gz := gzip.NewWriter(&b)
		w := tar.NewWriter(gz)
		for path, data := range files {
			must(t, w.WriteHeader(&tar.Header{Name: prefix + path, Mode: 0755, Size: int64(len(data))}))
			_, err := w.Write(data)
			must(t, err)
		}
		must(t, w.Close())
		must(t, gz.Close())
	}
	return b.Bytes()
}

func TestTraversalAndRollback(t *testing.T) {
	for _, name := range []string{"test.zip", "test.tar.gz"} {
		root := t.TempDir()
		f := filepath.Join(root, name)
		must(t, os.WriteFile(f, archiveBytes(t, name, map[string][]byte{"../outside": {1}}), 0600))
		if unpack(f, filepath.Join(root, "stage"), name) == nil {
			t.Fatal("accepted traversal")
		}
	}
	root, next := t.TempDir(), t.TempDir()
	path := filepath.Join(root, "old")
	must(t, os.WriteFile(path, []byte("old"), 0600))
	for _, name := range []string{"old", "new"} {
		must(t, os.WriteFile(filepath.Join(next, name), []byte("new"), 0600))
	}
	failure := errors.New("failed post-install check")
	err := replaceFiles(root, next, t.TempDir(), func() error { return failure })
	if !errors.Is(err, failure) {
		t.Fatal(err)
	}
	b, err := os.ReadFile(path)
	must(t, err)
	if _, err = os.Stat(filepath.Join(root, "new")); !os.IsNotExist(err) || string(b) != "old" {
		t.Fatal("incomplete rollback")
	}
}

func TestSignedUpgrade(t *testing.T) {
	name := packageName(targetTag)
	if name == "" {
		t.Skip("no archive for host")
	}
	exe, err := os.Executable()
	must(t, err)
	binary, err := os.ReadFile(exe)
	must(t, err)
	fixture := func(tag string) map[string][]byte {
		return map[string][]byte{
			".blitz-package": []byte(tag + "\n"), "bin/blitz" + suffix: binary,
			"bin/blitz-native-host" + suffix: {1}, "bin/" + helper(tag): {1},
			"share/blitz/browser-extension/manifest.json": []byte("{}"),
		}
	}
	root, data := t.TempDir(), t.TempDir()
	for rel, b := range fixture("v1.2.0") {
		p := filepath.Join(root, rel)
		must(t, os.MkdirAll(filepath.Dir(p), 0755))
		must(t, os.WriteFile(p, b, 0755))
	}
	archive := archiveBytes(t, name, fixture(targetTag))
	pub, priv, err := ed25519.GenerateKey(rand.Reader)
	must(t, err)
	der, err := x509.MarshalPKIXPublicKey(pub)
	must(t, err)
	original := publicPEM
	t.Cleanup(func() { publicPEM = original })
	list := fmt.Appendf(nil, "%x  %s\n", sha256.Sum256(archive), name)
	base := assets + targetTag + "/"
	files := map[string][]byte{base + sums: list, base + sums + ".sig": ed25519.Sign(priv, list), base + name: []byte("corrupt")}
	calls := mock(t, files)
	if install(root, data, targetTag) == nil || *calls != 2 {
		t.Fatal("untrusted signing key accepted")
	}
	publicPEM = pem.EncodeToMemory(&pem.Block{Type: "PUBLIC KEY", Bytes: der})
	if install(root, data, targetTag) == nil || *calls != 5 {
		t.Fatal("tampered archive accepted")
	}
	must(t, checkPackage(root, "v1.2.0"))
	files[base+name] = archive
	held, err := lock(filepath.Join(data, "history.lock"))
	must(t, err)
	if install(root, data, targetTag) == nil {
		t.Fatal("ignored active standalone downloader")
	}
	must(t, held.Close())
	must(t, checkPackage(root, "v1.2.0"))
	must(t, install(root, data, targetTag))
	must(t, checkPackage(root, targetTag))
	if install(root, data, targetTag) == nil {
		t.Fatal("stale helper allowed replay")
	}
}

// The packaging workflow provides the just-built archive on each native OS.
func TestPackagedRelease(t *testing.T) {
	path := os.Getenv("BLITZ_TEST_ARCHIVE")
	if path == "" {
		t.Skip("no release archive supplied")
	}
	tag := os.Getenv("BLITZ_TEST_TAG")
	name := packageName(tag)
	if name == "" || filepath.Base(path) != name {
		t.Fatalf("unexpected asset %q, expected %q", filepath.Base(path), name)
	}
	stage := t.TempDir()
	must(t, unpack(path, stage, name))
	must(t, checkPackage(stage, tag))
}
