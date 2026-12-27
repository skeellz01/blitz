"""Check the extracted executable in an interactive terminal and with redirected input."""
import os
from pathlib import Path
import subprocess
import sys
import time


def check_layout(output):
    # ASCII labels alone also pass when the console double-encodes UTF-8.
    for glyph in ("B L I T Z", "u Update", "↯", "╭", "─", "╮", "│", "╰", "╯"):
        if glyph not in output:
            raise RuntimeError(f"Missing dashboard glyph {glyph!r} in {ascii(output[-1500:])}")


def interactive(args):
    if os.name == "nt":
        from winpty import PtyProcess
        # Native Windows shells generally don't define TERM.
        os.environ.pop("TERM", None)
        terminal = PtyProcess.spawn(args, dimensions=(35, 120))
        try:
            output = ""
            while "q Quit" not in output:
                output += terminal.read(4096)
                if "Choice:" in output:
                    raise RuntimeError("Packaged executable defaulted to the console")
            check_layout(output)
            print("Windows packaged dashboard verified: lightning, four corners, horizontal and vertical lines.", flush=True)
            terminal.write("q")
            deadline = time.monotonic() + 10
            while terminal.isalive() and time.monotonic() < deadline:
                time.sleep(.1)
            if terminal.isalive() or terminal.exitstatus != 0:
                raise RuntimeError("Dashboard did not exit cleanly")
        finally:
            terminal.close()
    else:
        import fcntl
        import pty
        import struct
        import termios
        master, slave = pty.openpty()
        try:
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 35, 120, 0, 0))
            before = termios.tcgetattr(slave)
            with subprocess.Popen(args, stdin=slave, stdout=slave, stderr=slave,
                                  env=dict(os.environ, TERM="xterm-256color")) as child:
                try:
                    output = b""
                    while b"q Quit" not in output:
                        output += os.read(master, 65536)
                        if b"Choice:" in output:
                            raise RuntimeError("Packaged executable defaulted to the console")
                    check_layout(output.decode("utf-8", errors="replace"))
                    os.write(master, b"q")
                    while b"\x1b[?1049l" not in output:
                        output += os.read(master, 65536)
                    code = child.wait(timeout=10)
                    after = termios.tcgetattr(slave)
                    # macOS sets PENDIN while restoring canonical input.
                    after[3] &= ~getattr(termios, "PENDIN", 0)
                    before[3] &= ~getattr(termios, "PENDIN", 0)
                    if code or after != before:
                        raise RuntimeError(f"Dashboard exited {code}, settings {before} -> {after}")
                finally:
                    if child.poll() is None:
                        child.kill()
        finally:
            os.close(slave)
            os.close(master)


if __name__ == "__main__":
    root = Path(sys.argv[2])
    root.mkdir(parents=True, exist_ok=True)
    args = [sys.argv[1], "--standalone", "--data-dir", str(root / "data"),
            "--downloads-dir", str(root / "downloads")]
    (root / "data").mkdir(exist_ok=True)
    for flag, expected in [("--enable-update-checks", b"on"), ("--disable-update-checks", b"off")]:
        subprocess.run(args + [flag], check=True, timeout=10)
        if (root / "data" / "update-preference").read_bytes() != expected:
            raise RuntimeError("Update preference was not saved")
    piped = subprocess.run(args + ["--update"], input=b"install v1.2.1\n", capture_output=True, timeout=10)
    if piped.returncode == 0 or b"interactive terminal" not in piped.stderr:
        raise RuntimeError("Updater accepted redirected input")
    interactive(args)
    for flags in ([], ["--console"]):
        result = subprocess.run(args + flags, input=b"5\n", capture_output=True, check=True, timeout=10)
        if b"Choice:" not in result.stdout or b"\x1b[?1049h" in result.stdout:
            raise RuntimeError("Expected the plain console for redirected input")
    print("Packaged dashboard startup, exit and console fallback passed.")
