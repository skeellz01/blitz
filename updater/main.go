package main

import (
	"bufio"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"time"
)

// Only a version string crosses into the desktop and browser notification
// surfaces. No cached URL, release notes or authorization can initiate a swap.
type state struct{ dir string }

func (s state) path(name string) string { return filepath.Join(s.dir, "update-"+name) }
func (s state) read(name string) string {
	f, err := os.Open(s.path(name))
	if err != nil {
		return ""
	}
	defer f.Close()
	b, _ := io.ReadAll(io.LimitReader(f, 64))
	return string(b)
}
func (s state) write(name, value string) error {
	tmp, err := os.CreateTemp(s.dir, ".update-")
	if err != nil {
		return err
	}
	defer os.Remove(tmp.Name())
	_, err = tmp.WriteString(value)
	if e := tmp.Close(); err == nil {
		err = e
	}
	if err != nil {
		return err
	}
	return os.Rename(tmp.Name(), s.path(name))
}
func (s state) enabled() bool  { return s.read("preference") != "off" }
func (s state) notice() string { return "available-" + version }

func (s state) check(auto bool) (release, error) {
	guard, err := lock(s.path("check.lock"))
	deadline := time.Now().Add(discoveryTimeout + time.Second)
	for !auto && err != nil && time.Now().Before(deadline) {
		time.Sleep(100 * time.Millisecond)
		guard, err = lock(s.path("check.lock"))
	}
	if err != nil {
		return release{}, errors.New("another update check is running. Try again shortly")
	}
	defer guard.Close()
	if auto {
		if !s.enabled() {
			return release{}, nil
		}
		if info, e := os.Stat(s.path("checked")); e == nil {
			age := time.Since(info.ModTime())
			if age >= 0 && age < 24*time.Hour {
				return release{}, nil
			}
		}
	}
	// Count attempts too: avoid a request on every launch when offline.
	if err = s.write("checked", version); err != nil {
		return release{}, err
	}
	r, err := discover()
	if err != nil {
		return release{}, err
	}
	available := ""
	if r.ready() && newer(r.Tag, "v"+version) && s.enabled() && s.read("skip") != r.Tag {
		available = r.Tag
	}
	return r, s.write(s.notice(), available)
}

func (s state) preference(enabled bool) error {
	value := "off"
	if enabled {
		value = "on"
	}
	if err := s.write("preference", value); err != nil {
		return err
	}
	if enabled {
		os.Remove(s.path("checked"))
	}
	return s.write(s.notice(), "")
}

func review(s state, r release, input io.Reader, output io.Writer, apply func(string) error) (bool, error) {
	if !newer(r.Tag, "v"+version) {
		fmt.Fprintf(output, "Blitz v%s is up to date.\n", version)
		return false, nil
	}
	fmt.Fprintf(output, "\nBlitz v%s  →  %s\nhttps://github.com/%s/releases/tag/%s\n\n", version, r.Tag, repo, r.Tag)
	notes := []rune(cleanNotes(r.Body))
	if len(notes) > 1800 {
		notes = append(notes[:1800], '…')
	}
	fmt.Fprintln(output, string(notes))
	if !r.ready() {
		return false, errors.New("no signed update for this platform yet. Check the release page")
	}
	fmt.Fprintln(output, "\nClose other Blitz windows and the browser popup. Active downloads will be checkpointed and paused.")
	fmt.Fprintf(output, "Type install %s to update and restart, skip to skip this version, or Enter for later: ", r.Tag)
	line, err := bufio.NewReader(io.LimitReader(input, 96)).ReadString('\n')
	if err != nil {
		return false, nil
	}
	switch strings.TrimSpace(line) {
	case "skip":
		if err = s.write("skip", r.Tag); err != nil {
			return false, err
		}
		return false, s.write(s.notice(), "")
	case "install " + r.Tag:
		if err = apply(r.Tag); err != nil {
			return false, err
		}
		return true, nil
	}
	return false, nil
}

func run(args []string) error {
	if _, ok := parseTag("v" + version); !ok || len(args) < 2 {
		return errors.New("launch updates from Blitz")
	}
	mode := args[0]
	s := state{args[1]}
	switch mode {
	case "auto":
		_, err := s.check(true)
		return err
	case "enable", "disable":
		if err := s.preference(mode == "enable"); err != nil {
			return err
		}
		fmt.Println("Automatic update checks:", s.read("preference"))
		return nil
	case "review", "return":
	default:
		return errors.New("unknown update action")
	}
	for _, f := range []*os.File{os.Stdin, os.Stdout} {
		info, err := f.Stat()
		if err != nil || info.Mode()&os.ModeCharDevice == 0 {
			return errors.New("open an interactive terminal to review an update")
		}
	}
	path, err := os.Executable()
	if err != nil {
		return err
	}
	path, err = filepath.EvalSymlinks(path)
	if err != nil {
		return err
	}
	root := filepath.Dir(filepath.Dir(path))
	fmt.Println("Checking GitHub Releases…")
	r, err := s.check(false)
	installed := false
	if err == nil {
		installed, err = review(s, r, os.Stdin, os.Stdout, func(tag string) error { return install(root, s.dir, tag) })
	}
	if runtime.GOOS == "windows" && mode == "review" && !installed {
		if err != nil {
			fmt.Fprintln(os.Stderr, "Blitz:", err)
		}
		fmt.Print("Press Enter to close.")
		bufio.NewReader(os.Stdin).ReadString('\n')
		return nil
	}
	if mode == "return" || installed {
		if !installed {
			if err != nil {
				fmt.Fprintln(os.Stderr, "Blitz:", err)
			}
			if err != nil || !newer(r.Tag, "v"+version) {
				fmt.Print("Press Enter to return to Blitz.")
				bufio.NewReader(os.Stdin).ReadString('\n')
			}
		}
		return relaunch(executable(root), args[2:])
	}
	return err
}

func main() {
	if err := run(os.Args[1:]); err != nil {
		fmt.Fprintln(os.Stderr, "Blitz:", err)
		os.Exit(1)
	}
}
