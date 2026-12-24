"""Optional real Notcurses PTY integration tests (POSIX + pyte).

The fixture executable always uses fake OS actions and a controllable clock.
No test opens files or issues real shutdown/restart requests.
"""
import codecs
import csv
import errno
import fcntl
import os
from pathlib import Path
import pty
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time
import threading

import pyte
sys.dont_write_bytecode = True
from download_server import fixture


# Record intermediate visible cursor positions as well as the final screen.
# A repaint can look correct after settling while visibly sweeping a text field.
class CursorScreen(pyte.Screen):
    def __init__(self, cols, rows):
        self.visible_positions = set()
        super().__init__(cols, rows)

    def cursor_position(self, *args, **kwargs):
        super().cursor_position(*args, **kwargs)
        if not self.cursor.hidden:
            self.visible_positions.add((self.cursor.y, self.cursor.x))

    def cursor_to_column(self, *args, **kwargs):
        super().cursor_to_column(*args, **kwargs)
        if not self.cursor.hidden:
            self.visible_positions.add((self.cursor.y, self.cursor.x))

    def set_mode(self, *args, **kwargs):
        super().set_mode(*args, **kwargs)
        if not self.cursor.hidden:
            self.visible_positions.add((self.cursor.y, self.cursor.x))


# A real PTY exercises terminal modes and Notcurses output, while injected
# services keep completion-action tests isolated from actual desktop/power operations.
class Terminal:
    def __init__(self, executable, root, cols=120, rows=40, mode="--tui", term="xterm-256color", expected="B L I T Z"):
        self.master, slave = pty.openpty()
        self.cols, self.rows = cols, rows
        self.screen = CursorScreen(cols, rows)
        self.stream = pyte.Stream(self.screen)
        self.decoder = codecs.getincrementaldecoder("utf-8")("replace")
        self.raw = b""
        self.query_tail = b""
        self.before = termios.tcgetattr(slave)
        self.slave = slave
        self.resize(cols, rows, notify=False)
        isolated_home = root / "home"
        isolated_home.mkdir(parents=True, exist_ok=True)
        environment = dict(os.environ, HOME=str(isolated_home),
                           XDG_CONFIG_HOME=str(isolated_home / ".config"),
                           XDG_DATA_HOME=str(isolated_home / ".local" / "share"),
                           TERM=term, COLORTERM="truecolor", LANG="en_US.UTF-8",
                           NO_PROXY="127.0.0.1,localhost", no_proxy="127.0.0.1,localhost")

        def setup():
            os.setsid()
            fcntl.ioctl(0, termios.TIOCSCTTY, 0)

        arguments = [executable] + ([mode] if mode else []) + ["--data-dir", str(root / "data"),
                     "--downloads-dir", str(root / "Downloads-文件")]
        self.process = subprocess.Popen(arguments,
                                        stdin=slave, stdout=slave, stderr=slave,
                                        preexec_fn=setup, env=environment)
        self.wait(expected)

    @property
    def display(self):
        return "\n".join(self.screen.display)

    def pump(self, duration=.12):
        deadline = time.monotonic() + duration
        while time.monotonic() < deadline:
            ready, _, _ = select.select([self.master], [], [], max(0, deadline - time.monotonic()))
            if not ready:
                continue
            try:
                data = os.read(self.master, 65536)
            except OSError as error:
                if error.errno == errno.EIO:
                    break
                raise
            if not data:
                break
            self.raw += data
            queries = self.query_tail + data
            # Answer terminal interrogation; the final primary DA is Notcurses'
            # barrier. All drawing still comes from the real library/process.
            for query, reply in ((b"\x1b[c", b"\x1b[?62;4;22c"),
                                 (b"\x1b[6n", b"\x1b[1;1R"),
                                 (b"\x1b[>c", b"\x1b[>0;370;0c")):
                if query in queries and query not in self.query_tail:
                    os.write(self.master, reply)
            self.query_tail = data[-8:]
            self.stream.feed(self.decoder.decode(data))

    def wait(self, text, timeout=6):
        print("Waiting:", text, flush=True)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.pump()
            if text in self.display:
                return
            if self.process.poll() is not None:
                break
        raise AssertionError(f"Missing {text!r}:\n{self.display}\nProcess: {self.process.poll()}")

    def send(self, text):
        os.write(self.master, text.encode() if isinstance(text, str) else text)
        self.pump()

    def resize(self, cols, rows, notify=True):
        self.cols, self.rows = cols, rows
        fcntl.ioctl(self.master, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
        self.screen.resize(rows, cols)
        if notify:
            os.kill(self.process.pid, signal.SIGWINCH)
            self.pump()

    def click(self, col, row):
        self.send(f"\x1b[<0;{col + 1};{row + 1}M\x1b[<0;{col + 1};{row + 1}m")

    def snapshot(self, name):
        destination = os.environ.get("BLITZ_TUI_SNAPSHOTS")
        if not destination:
            return
        root = Path(destination)
        root.mkdir(parents=True, exist_ok=True)
        (root / (name + ".txt")).write_text(self.display)
        # Optional image output for visual QA; Pillow is not a test dependency.
        try:
            from PIL import Image, ImageDraw, ImageFont
            font_path = "/System/Library/Fonts/Menlo.ttc" if sys.platform == "darwin" else "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"
            font = ImageFont.truetype(font_path, 16)
            image = Image.new("RGB", (self.cols * 10 + 24, self.rows * 22 + 24), "#0b1120")
            draw = ImageDraw.Draw(image)
            for y in range(self.rows):
                for x in range(self.cols):
                    char = self.screen.buffer[y][x]
                    if char.bg != "default":
                        draw.rectangle((12+x*10,12+y*22,21+x*10,33+y*22), fill="#"+char.bg)
                    if char.data:
                        draw.text((12+x*10,12+y*22),char.data,font=font,fill="#"+char.fg if char.fg != "default" else "#e6edf7")
            image.save(root / (name + ".png"))
        except ImportError:
            pass

    def finish(self):
        deadline = time.monotonic() + 10
        while self.process.poll() is None and time.monotonic() < deadline:
            self.pump()
        assert self.process.poll() == 0, (self.process.poll(), self.display)
        self.pump()
        assert b"\x1b[?1049l" in self.raw, "alternate screen was not restored"

    def close(self):
        # Close terminal descriptors before waiting: macOS can retain a killed
        # process in terminal teardown until its controller releases the PTY.
        if self.process.poll() is None:
            self.process.kill()
        os.close(self.master)
        os.close(self.slave)
        self.process.wait(timeout=5)


def test_ui(executable, root, state, base):
    terminal = Terminal(executable, root)
    try:
        terminal.wait("Your next download starts here.")
        terminal.snapshot("wide-empty")
        assert "INSPECTOR" in terminal.display
        terminal.send("n")
        terminal.wait("NEW DOWNLOAD")
        long_url = base + "/error/文件ϨϩϪϫϬ.zip?q=n,s,r,a&token=" + "x" * 180
        terminal.send(long_url)
        terminal.resize(70, 20)
        terminal.wait("Resize to at least")
        terminal.resize(80, 24)
        terminal.wait("NEW DOWNLOAD")
        terminal.send("\r")
        terminal.wait("Download added")
        assert "INSPECTOR" not in terminal.display
        terminal.snapshot("compact-queued")
        assert "MANUAL STOPPED" in terminal.display
        terminal.click(9, 9)  # Active filter.
        terminal.wait("No downloads in this view.")
        terminal.send(b"\x1b[Z")  # Shift-Tab -> All.
        terminal.wait("ϨϩϪϫϬ.zip")
        terminal.send("\r")
        terminal.wait("DOWNLOAD DETAILS")
        terminal.send(b"\x1b[B\x1b[B\x1b[A\x1b")
        terminal.wait("MANUAL STOPPED")
        # All user text must remain inside the field; validation preserves it.
        terminal.send("nnot a url\r")
        terminal.wait("Enter one HTTP or HTTPS URL")
        terminal.snapshot("url-validation")
        terminal.send(b"\x1b")
        terminal.send(",")
        terminal.wait("SAVED DOWNLOAD DIRECTORY")
        terminal.send(b"\x01\x0b")  # Reader Home + kill-to-end.
        terminal.send("relative-path")
        terminal.send(b"\t\t\t\r")
        terminal.wait("absolute")
        terminal.snapshot("settings-validation")
        terminal.send(b"\x1b")
        terminal.send("?")
        terminal.wait("KEYBOARD & MOUSE")
        terminal.snapshot("compact-help")
        terminal.send(b"\x1b")
        terminal.resize(120, 40)
        terminal.send(",")
        terminal.wait("SETTINGS")
        terminal.send(b"\t\t\r\r\t\r")  # Cycle None -> Open -> Shutdown, save.
        terminal.wait("Settings saved")
        terminal.send("n" + base + "/gated/dashboard.zip")
        terminal.click((120 - 86) // 2 + 26, (40 - 15) // 2 + 11)  # Add & Start.
        terminal.wait("MANUAL RUNNING")
        terminal.snapshot("wide-active")
        terminal.send("a")
        terminal.wait("Enable Shut down")
        terminal.send(b"\t\r")
        terminal.wait("This queue run has already failed")
        terminal.send(b"\x1b")
        state.gate("/gated/dashboard.zip").set()
        # The earlier /error/ job fails and disables this run. A new
        # successful run is enabled below so failure behavior is tested too.
        terminal.wait("1 files", timeout=12)
        terminal.send("n" + base + "/gated/power.zip\r")
        terminal.wait("Download added")
        terminal.send("a\t\r")
        terminal.wait("ENABLED FOR THIS RUN")
        state.gate("/gated/power.zip").set()
        terminal.wait("in 60s", timeout=12)
        terminal.send("nhttps://example.invalid/typed-url")
        terminal.wait("NEW DOWNLOAD")
        terminal.snapshot("countdown-over-dialog")
        terminal.send(b"\x1b[19~")  # F8 cancels while a reader is focused.
        terminal.wait("On-complete action disabled")
        assert "typed-url" in terminal.display
        terminal.send(b"\x1b")
        assert not (root / "data" / "actions.log").exists()
        terminal.send("n" + base + "/gated/exit.zip\r")
        terminal.wait("Download added")
        terminal.send("q")
        terminal.wait("PAUSE & EXIT")
        terminal.send("\r")  # Staying is the default.
        assert terminal.process.poll() is None
        terminal.send("q\t\r")
        terminal.wait("Finishing current requests")
        after = termios.tcgetattr(terminal.slave)
        assert (after[3] & (termios.ECHO | termios.ICANON)) == (terminal.before[3] & (termios.ECHO | termios.ICANON))
        state.gate("/gated/exit.zip").set()
        terminal.finish()
        with (root / "data" / "downloads.csv").open(newline="") as source:
            rows = list(csv.DictReader(source))
        assert rows[0]["url"] == long_url
        assert len(rows) == 4 and rows[-1]["status"] == "paused"
    except BaseException:
        print(terminal.display, flush=True)
        raise
    finally:
        terminal.close()


def test_clear_completed(executable, root, state, base):
    terminal = Terminal(executable, root, cols=80, rows=24)
    try:
        assert "c Clear" in terminal.display and "q Quit" in terminal.display
        # The c in a pasted filename belongs to the URL field, not the dashboard.
        terminal.send("n" + base + "/normal/completed.zip\r")
        terminal.wait("Download added")
        terminal.send("s")
        terminal.wait("1 files", timeout=12)
        with (root / "data" / "downloads.csv").open(newline="") as source:
            completed = next(csv.DictReader(source))
        saved_file = Path(completed["destination"])
        original = saved_file.read_bytes()
        terminal.send("n" + base + "/gated/active.zip\r")
        terminal.wait("Download added")
        terminal.send("c")
        terminal.wait("Cleared 1 completed entries")
        terminal.send("\r")
        terminal.wait("DOWNLOAD DETAILS")
        assert "active.zip" in terminal.display
        terminal.send(b"\x1b")
        terminal.send("q\t\r")
        state.gate("/gated/active.zip").set()
        terminal.finish()
        assert saved_file.read_bytes() == original
        with (root / "data" / "downloads.csv").open(newline="") as source:
            rows = list(csv.DictReader(source))
        assert rows[0]["status"] == "cleared" and rows[1]["status"] == "paused"
    finally:
        terminal.close()
    # A fresh interface must not bring back the completed row.
    terminal = Terminal(executable, root, cols=80, rows=24)
    try:
        assert "completed.zip" not in terminal.display and "active.zip" in terminal.display
        terminal.send("q")
        terminal.finish()
    finally:
        terminal.close()


def test_launch_modes(executable, root):
    # Interactive automatic selection and explicit console both remain usable.
    for name, mode, term, expected, exit_key in (
        ("auto", None, "xterm-256color", "B L I T Z", "q"),
        ("console", "--console", "xterm-256color", "Choice:", "5\n"),
        ("fallback", None, "dumb", "Choice:", "5\n"),
    ):
        terminal = Terminal(executable, root / name, mode=mode, term=term, expected=expected)
        try:
            terminal.send(exit_key)
            if name == "auto":
                terminal.finish()
            else:
                deadline = time.monotonic() + 5
                while terminal.process.poll() is None and time.monotonic() < deadline:
                    terminal.pump()
                assert terminal.process.poll() == 0
                if name == "console":
                    assert b"\x1b[?1049h" not in terminal.raw
                elif b"\x1b[?1049h" in terminal.raw:
                    assert b"\x1b[?1049l" in terminal.raw
        finally:
            terminal.close()


def test_recovery_ui(executable, helper, root, state, base):
    subprocess.run([helper, "prepare-recovery", base, str(root)], check=True, timeout=25)
    with state.lock:
        state.versions["/pause/ui-source.bin"] = 2
    terminal = Terminal(executable, root, cols=80, rows=24)
    try:
        terminal.send("rs")
        terminal.wait("Needs attention")
        assert "DOWNLOAD RECOVERY" not in terminal.display
        terminal.send("r")
        terminal.wait("DOWNLOAD RECOVERY")
        terminal.snapshot("source-change-compact")
        terminal.send("\r")  # Default is Keep for later, not restart.
        terminal.wait("Needs attention")
        with (root / "data" / "downloads.csv").open(newline="") as source:
            assert next(csv.DictReader(source))["generation"] == "1"
        terminal.send("r")
        terminal.send(b"\x1b[19~")  # Power cancellation never leaves the recovery dialog.
        terminal.wait("DOWNLOAD RECOVERY")
        terminal.resize(120, 40)
        terminal.wait("DOWNLOAD RECOVERY")
        terminal.send("\t\t\t\r")  # Cancel download, preserving parts.
        terminal.wait("Canceled")
        assert (root / "data" / "partials" / "1" / "1").is_dir()
        terminal.send("r\t\r")
        terminal.wait("REPLACEMENT LINK")
        terminal.send(b"\x01\x0b")
        terminal.send("invalid-link\r")
        terminal.wait("Enter one HTTP or HTTPS replacement URL")
        assert "invalid-link" in terminal.display
        terminal.send(b"\x01\x0b")
        terminal.send(base + "/normal/not-original.bin\r")
        terminal.wait("Cannot verify the original file")
        terminal.send("r")
        terminal.wait("Cannot verify original file")
        terminal.snapshot("source-change-unverified")
        assert "not-original.bin" in terminal.display
        terminal.send("\t\t\r")  # Explicitly restart this different resource.
        terminal.wait("1 files", timeout=12)
        terminal.send("q")
        terminal.finish()
        with (root / "data" / "downloads.csv").open(newline="") as source:
            saved = next(csv.DictReader(source))
        assert saved["generation"] == "2" and saved["status"] == "completed"
        assert Path(saved["destination"]).name == "not-original.bin"
    except BaseException:
        print(terminal.display, flush=True)
        raise
    finally:
        terminal.close()


def test_settings_cursor(executable, root):
    terminal = Terminal(executable, root)
    try:
        terminal.send(",")
        terminal.wait("SAVED DOWNLOAD DIRECTORY")

        def stable_cursor():
            terminal.pump(.2)
            terminal.screen.visible_positions.clear()
            terminal.pump(.3)
            # Rasterization may briefly hide the cursor. Every visible position
            # across complete frames must still be the same editing location.
            positions = terminal.screen.visible_positions
            # An unchanged frame needs no cursor movement or output.
            cursor = terminal.screen.cursor
            if not cursor.hidden:
                positions.add((cursor.y, cursor.x))
            assert len(positions) == 1, sorted(positions)
            return next(iter(positions))

        end = stable_cursor()
        terminal.send(b"\x1b[D\x1b[D")
        middle = stable_cursor()
        assert middle == (end[0], end[1] - 2)
        terminal.send("x")
        assert stable_cursor() == (middle[0], middle[1] + 1)
        terminal.send(b"\t")
        terminal.pump(.2)
        assert terminal.screen.cursor.hidden
        terminal.send(b"\x1b[Z")
        stable_cursor()
        terminal.resize(80, 24)
        stable_cursor()
        terminal.send(b"\x1b")
        terminal.send("q")
        terminal.finish()
    finally:
        terminal.close()


def test_pause_toggle(executable, root, state, base):
    terminal = Terminal(executable, root)
    try:
        terminal.send("n" + base + "/normal/waiting.zip\r")
        terminal.wait("Download added")
        terminal.send("n" + base + "/gated/selected.zip\r")
        terminal.wait("Download added")
        terminal.send(" ")
        terminal.wait("Paused")
        terminal.wait("MANUAL STOPPED")
        assert state.counts["/normal/waiting.zip"] == 0
        terminal.send(" ")
        terminal.wait("Download resumed")
        deadline = time.monotonic() + 6
        while state.held["/gated/selected.zip"] != 10 and time.monotonic() < deadline:
            terminal.pump()
        assert state.held["/gated/selected.zip"] == 10
        terminal.send(" ")
        terminal.wait("Pausing")
        terminal.send(" ")
        terminal.wait("Download resumed")
        state.gate("/gated/selected.zip").set()
        terminal.wait("1 files", timeout=12)
        assert state.counts["/normal/waiting.zip"] == 0
        terminal.send("\r")
        terminal.wait("DOWNLOAD DETAILS")
        terminal.send("\r")
        terminal.pump()
        assert "DOWNLOAD DETAILS" not in terminal.display
        terminal.send("\r")
        terminal.wait("DOWNLOAD DETAILS")
        terminal.send(b"\x1b")
        terminal.pump()
        assert "DOWNLOAD DETAILS" not in terminal.display
        terminal.send("q")
        terminal.finish()
    finally:
        state.release_all()
        terminal.close()


def test_cancel_ui(executable, root, state, base):
    terminal = Terminal(executable, root)
    try:
        terminal.send("n" + base + "/gated/ui-cancel.zip\r")
        terminal.wait("Download added")
        terminal.send(" "); terminal.wait("Paused")
        terminal.send(" "); terminal.wait("Download resumed")
        deadline = time.monotonic() + 6
        while state.held["/gated/ui-cancel.zip"] != 10 and time.monotonic() < deadline:
            terminal.pump()
        assert state.held["/gated/ui-cancel.zip"] == 10
        terminal.send("x")
        terminal.wait("Download canceled")
        terminal.wait("Canceled")
        terminal.wait("0 / 3", timeout=5)
        with (root / "data" / "downloads.csv").open(newline="") as source:
            record = next(csv.DictReader(source))
        assert record["status"] == "canceled" and not Path(record["destination"]).exists()
        # Form text must not invoke the cancel shortcut.
        terminal.send("n" + base + "/normal/x-in-url.zip")
        terminal.wait("x-in-url.zip")
        terminal.send(b"\x1b")
        state.gate("/gated/ui-cancel.zip").set()
        terminal.send("rs")
        terminal.wait("1 files", timeout=12)
        terminal.send("q"); terminal.finish()
    finally:
        state.release_all(); terminal.close()


def test_service_ui(executable, root, state, base):
    pause_root = root / "pause"
    try:
        test_pause_toggle(executable, pause_root, state, base)
        test_cancel_ui(executable, pause_root / "cancel", state, base)
    finally:
        subprocess.run([executable, "--stop-service", "--data-dir", str(pause_root / "data")], capture_output=True, timeout=90)
        subprocess.run([executable, "--stop-service", "--data-dir", str(pause_root / "cancel" / "data")], capture_output=True, timeout=90)
    restart_root = root / "restart"
    terminal = Terminal(executable, restart_root)
    try:
        terminal.send("b")
        terminal.wait("BROWSER INTEGRATION")
        terminal.wait("Load unpacked")
        terminal.snapshot("browser-setup")
        terminal.resize(80, 24)
        terminal.wait("Load unpacked")
        terminal.snapshot("browser-setup-compact")
        terminal.resize(120, 40)
        terminal.send(b"\x1b")
        terminal.send("n" + base + "/gated/restart.zip\r")
        terminal.wait("Download added")
        terminal.send(" ")
        terminal.wait("Paused")
        terminal.send(" ")
        terminal.wait("Download resumed")
        deadline = time.monotonic() + 6
        while state.held["/gated/restart.zip"] != 10 and time.monotonic() < deadline:
            terminal.pump()
        assert state.held["/gated/restart.zip"] == 10
        terminal.send("," + "\t" * 6 + "\r")
        terminal.wait("RESTART BACKGROUND SERVICE")
        terminal.send("\r")  # Keep connected is the default.
        terminal.wait("Downloading")
        assert state.held["/gated/restart.zip"] == 10
        terminal.send("," + "\t" * 6 + "\r")
        terminal.wait("RESTART BACKGROUND SERVICE")
        terminal.snapshot("service-restart")
        release = threading.Timer(.5, state.gate("/gated/restart.zip").set)
        release.start()
        terminal.send("\t\r")
        terminal.wait("Service updated", timeout=15)
        release.join()
        terminal.wait("Paused")
        terminal.send(" ")
        terminal.wait("1 files", timeout=12)
        terminal.send("q")
        terminal.finish()
    finally:
        state.release_all()
        terminal.close()
        subprocess.run([executable, "--stop-service", "--data-dir", str(restart_root / "data")], capture_output=True, timeout=90)


def main():
    executable = os.path.abspath(sys.argv[1])
    with tempfile.TemporaryDirectory(prefix="blitz-tui-") as temporary:
        test_launch_modes(executable, Path(temporary) / "launch")
        test_settings_cursor(executable, Path(temporary) / "settings-cursor")
        with fixture() as (state, base):
            test_ui(executable, Path(temporary), state, base)
        with fixture() as (state, base):
            test_clear_completed(executable, Path(temporary) / "clear-completed", state, base)
        with fixture() as (state, base):
            test_pause_toggle(executable, Path(temporary) / "pause-toggle", state, base)
        with fixture() as (state, base):
            test_cancel_ui(executable, Path(temporary) / "cancel", state, base)
        if len(sys.argv) > 2:
            with fixture() as (state, base):
                test_recovery_ui(executable, os.path.abspath(sys.argv[2]), Path(temporary) / "recovery", state, base)
        if len(sys.argv) > 3:
            with fixture() as (state, base):
                test_service_ui(os.path.abspath(sys.argv[3]), Path(temporary) / "service", state, base)
    print("Notcurses PTY layout, Unicode input, resize, mouse, settings and power cancellation passed.")


if __name__ == "__main__":
    main()
