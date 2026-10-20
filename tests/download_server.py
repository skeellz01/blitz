"""Exercise scheduling, durable checkpoints, process death, and the console UI."""

import collections
import contextlib
import csv
import http.server
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

PIECE = 65536
SIZE = 10 * 3 * PIECE + 7
DATA = {version: (bytes((i + (version - 1) * 17) % 256 for i in range(256)) *
                  ((SIZE + 255) // 256))[:SIZE] for version in (1, 2)}
STARTS = set()
position = 0
for index in range(10):
    STARTS.add(position)
    position += SIZE // 10 + (index < SIZE % 10)


class State:
    def __init__(self):
        self.lock = threading.Lock()
        self.counts = collections.Counter()
        self.ranges = collections.Counter()
        self.versions = collections.defaultdict(lambda: 1)
        self.order = []
        self.gates = {}
        self.failed = set()
        self.held = collections.Counter()
        self.max_jobs = 0
        self.max_ranges = 0

    def gate(self, route):
        with self.lock:
            return self.gates.setdefault(route, threading.Event())

    def release_all(self):
        with self.lock:
            for gate in self.gates.values():
                gate.set()


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def reply(self, code, headers, body=b""):
        try:
            self.send_response(code)
            for key, value in headers:
                self.send_header(key, str(value))
            self.send_header("Connection", "close")
            self.end_headers()
            self.close_connection = True
            if len(body) > 1 and self.path.startswith(("/slow/", "/unknown/slow-")):
                for offset in range(0, len(body), 4096):
                    self.wfile.write(body[offset:offset + 4096])
                    self.wfile.flush()
                    time.sleep(0.008)
            else:
                self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass

    def control(self, path):
        state = self.server.state
        result = "ok"
        if path == "/metrics":
            with state.lock:
                result = f"{state.max_jobs} {state.max_ranges} {sum(state.held.values())}"
        elif path == "/order":
            with state.lock:
                result = "\n".join(state.order)
        elif path.startswith("/count/"):
            with state.lock:
                result = str(state.counts[path[len("/count"):]])
        elif path.startswith("/range-count/"):
            route, start, end = path[len("/range-count"):].rsplit("/", 2)
            with state.lock:
                result = str(state.ranges[(route, int(start), int(end))])
        elif path.startswith("/clear-failure/"):
            with state.lock:
                state.failed.discard(path[len("/clear-failure"):])
        elif path.startswith("/change/"):
            with state.lock:
                state.versions[path[len("/change"):]] = 2
        elif path.startswith("/release-after/"):
            gate = state.gate(path[len("/release-after"):])
            timer = threading.Timer(0.4, gate.set)
            timer.daemon = True
            timer.start()
        elif path.startswith("/release/") or path.startswith("/fail/"):
            prefix = "/fail" if path.startswith("/fail/") else "/release"
            route = path[len(prefix):]
            if prefix == "/fail":
                with state.lock:
                    state.failed.add(route)
            state.gate(route).set()
        else:
            raise AssertionError(f"Unknown test control: {path}")
        data = result.encode()
        self.reply(200, [("Content-Length", len(data))], data)

    def do_GET(self):
        if self.path.startswith("/control/"):
            self.control(self.path[len("/control"):])
            return
        filename_redirects = {"/short-zip": "/normal/resolved.zip", "/short-dmg": "/normal/installer.dmg",
                              "/explicit.zip": "/normal/other.bin", "/short-collision": "/normal/collision.zip",
                              "/": "/normal/rootfile.zip",
                              "/short-gated-collision": "/gated/collision.zip"}
        if self.path in filename_redirects:
            self.reply(302, [("Location", filename_redirects[self.path]), ("Content-Length", 0)])
            return
        if self.path.startswith("/redirect/"):
            self.reply(302, [("Location", "/normal/redirected.bin"), ("ETag", '"redirect-only"'),
                             ("Content-Length", 0)])
            return
        route, state = self.path, self.server.state
        match = re.fullmatch(r"bytes=(\d+)-(\d+)", self.headers.get("Range", ""))
        start, end = map(int, match.groups()) if match else (0, SIZE - 1)
        probe = match is not None and start == end == 0
        with state.lock:
            if state.counts[route] == 0:
                state.order.append(route)
            state.counts[route] += 1
            if match:
                state.ranges[(route, start, end)] += 1
            if route.startswith("/changing/") and not probe and state.versions[route] == 1:
                state.versions[route] = 2
            version = state.versions[route]
        if route.startswith("/error/") or route.startswith("/must-not-contact/"):
            self.reply(404, [("Content-Length", 0)])
            return
        if route.startswith("/empty/"):
            self.reply(416 if match else 200,
                       [("Content-Length", 0)] + ([("Content-Range", "bytes */0")] if match else []))
            return
        tag = f'"v{version}"'
        headers = []
        if not route.startswith("/noetag/"):
            headers.append(("ETag", "W/" + tag if route.startswith("/weak/") else tag))
        ranged = match is not None and not route.startswith(("/ignore/", "/unknown/"))
        if self.headers.get("If-Range") not in (None, tag):
            ranged = False
        if route == "/ignore/close.bin" and not probe:
            # The test schedules release only after observing the full request.
            state.gate(route).wait(40)
        if not probe and ranged and (route.startswith("/gated/") or
                (route.startswith(("/pause/", "/crash/")) and start not in STARTS)):
            gate = state.gate(route)
            with state.lock:
                state.held[route] += 1
                state.max_jobs = max(state.max_jobs, sum(value > 0 for value in state.held.values()))
                state.max_ranges = max(state.max_ranges, sum(state.held.values()))
            try:
                gate.wait(40)
            finally:
                with state.lock:
                    state.held[route] -= 1
        with state.lock:
            failed = route in state.failed
        if failed:
            self.reply(500, [("Content-Length", 0)])
            return
        if ranged:
            if start >= SIZE:
                self.reply(416, [("Content-Length", 0), ("Content-Range", f"bytes */{SIZE}")])
                return
            end = min(end, SIZE - 1)
            body = DATA[version][start:end + 1]
            headers += [("Content-Range", f"bytes {start}-{end}/{SIZE}"), ("Content-Length", len(body))]
            self.reply(206, headers, body)
        else:
            if not route.startswith("/unknown/"):
                headers.append(("Content-Length", SIZE))
            self.reply(200, headers, DATA[version])


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 128


@contextlib.contextmanager
def fixture():
    state = State()
    server = Server(("127.0.0.1", 0), Handler)
    server.state = state
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        yield state, f"http://127.0.0.1:{server.server_port}"
    finally:
        state.release_all()
        server.shutdown()
        server.server_close()
        thread.join()


def wait_for(predicate, description, timeout=25):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.01)
    raise AssertionError(f"Timed out: {description}")


def test_crash(executable, root, environment):
    with fixture() as (state, base):
        child = subprocess.Popen([executable, "crash", base, str(root)],
                                 stdout=subprocess.PIPE, env=environment)
        ready = threading.Event()
        lines = []

        def read_ready():
            lines.append(child.stdout.readline())
            ready.set()

        reader = threading.Thread(target=read_ready, daemon=True)
        reader.start()
        try:
            assert ready.wait(25), "Child did not reach a durable checkpoint"
            assert lines == [b"CHECKPOINT_READY\n"], lines
        finally:
            child.kill()
            child.wait(timeout=10)
            child.stdout.close()
            state.release_all()
        wait_for(lambda: sum(state.held.values()) == 0, "dead child's requests to drain")
        different_cwd = root / "different-working-directory"
        different_cwd.mkdir()
        subprocess.run([executable, "recover", base, str(root)], check=True,
                       env=environment, cwd=different_cwd, timeout=35)


def test_console(executable, root, environment):
    with fixture() as (state, base):
        data, downloads = root / "data", root / "Downloads-文件"
        arguments = [executable, "--data-dir", str(data), "--downloads-dir", str(downloads)]
        process = subprocess.Popen(arguments, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, env=environment)
        output = bytearray()

        def read_output():
            while True:
                character = process.stdout.read(1)
                if not character:
                    break
                output.extend(character)

        reader = threading.Thread(target=read_output, daemon=True)
        reader.start()
        try:
            process.stdin.write(f"1\n{base}/gated/ui.bin\n4\n".encode())
            process.stdin.flush()
            wait_for(lambda: sum(state.held.values()) == 10, "console job's workers")
            process.stdin.write(b"5\nn\n")
            process.stdin.flush()
            wait_for(lambda: b"[y/N]" in output and output.count(b"Choice:") >= 4, "cancelled exit")
            assert process.poll() is None
            process.stdin.write(b"2\n5\ny\n")
            process.stdin.flush()
            wait_for(lambda: b"Finishing current requests and saving checkpoints..." in output, "confirmed exit")
            state.release_all()
            assert process.wait(timeout=25) == 0, output.decode(errors="replace")
            reader.join(timeout=5)
            assert b"ongoing" in output, output.decode(errors="replace")
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            process.stdin.close()
            process.stdout.close()
            state.release_all()
        with (data / "downloads.csv").open(newline="", encoding="utf-8") as source:
            rows = list(csv.DictReader(source))
        assert rows[0]["status"] == "paused", rows
        count = state.counts["/gated/ui.bin"]
        reopened = subprocess.run(arguments, input=b"2\n5\n", stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, env=environment, timeout=10, check=True)
        assert b"paused" in reopened.stdout and b"Queue: stopped" in reopened.stdout
        assert state.counts["/gated/ui.bin"] == count


def test_console_actions(executable, root, environment):
    """The separate console binary always injects fake OS calls and a file clock."""
    with fixture() as (state, base):
        data, downloads = root / "data", root / "Downloads-文件"
        arguments = [executable, "--data-dir", str(data), "--downloads-dir", str(downloads)]
        process = subprocess.Popen(arguments, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, env=environment)
        output = bytearray()

        def read_output():
            while True:
                character = process.stdout.read(1)
                if not character:
                    break
                output.extend(character)

        def send(text):
            process.stdin.write(text.encode())
            process.stdin.flush()

        def clock(value):
            temporary = data / "test-clock.tmp"
            temporary.write_text(str(value), encoding="ascii")
            temporary.replace(data / "test-clock")

        reader = threading.Thread(target=read_output, daemon=True)
        reader.start()
        try:
            # Persist shutdown, add work, explicitly arm, then start. Stay idle:
            # the countdown must appear without another newline on stdin.
            send(f"6\n3\n2\n1\n{base}/normal/ui-power.bin\n7\n4\n")
            wait_for(lambda: b"Power action in 60 seconds" in output, "idle countdown notice")
            assert not (data / "actions.log").exists()
            clock(2000)
            wait_for(lambda: b"59 seconds" in output, "idle countdown repaint")
            send(":cancel\n")
            wait_for(lambda: b"cancelled by the user" in output, "idle countdown cancellation")
            clock(100000)
            time.sleep(0.25)
            assert not (data / "actions.log").exists()
            # Cancellation also works at a nested prompt, including during edits.
            send(f"1\n{base}/gated/ui-second.bin\n7\n")
            wait_for(lambda: state.held["/gated/ui-second.bin"] == 10, "second console job")
            state.gate("/gated/ui-second.bin").set()
            wait_for(lambda: output.count(b"Power action in 60 seconds") == 2, "second countdown")
            send("6\n1\n:cancel\n")
            wait_for(lambda: output.count(b"cancelled by the user") == 2, "nested prompt cancellation")
            send(str(root / "new-output") + "\n")
            wait_for(lambda: b"new jobs" in output, "saved directory setting")
            assert str(downloads).encode() in output and b"Active session --downloads-dir override" in output
            clock(200000)
            time.sleep(0.25)
            assert not (data / "actions.log").exists()
            # Finally expire a fake request with no input. Exactly one call is logged.
            send(f"1\n{base}/gated/ui-third.bin\n7\n")
            wait_for(lambda: state.held["/gated/ui-third.bin"] == 10, "third console job")
            state.gate("/gated/ui-third.bin").set()
            wait_for(lambda: output.count(b"Power action in 60 seconds") == 3, "third countdown")
            clock(260000)
            wait_for(lambda: (data / "actions.log").exists(), "fake power expiry while console idle")
            wait_for(lambda: b"accepted by the OS launcher" in output, "idle action result notice")
            assert (data / "actions.log").read_text().splitlines() == ["2 power"]
            clock(400000)
            send("5\n")
            assert process.wait(timeout=10) == 0
            reader.join(timeout=5)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            process.stdin.close()
            process.stdout.close()
            state.release_all()
        assert (data / "actions.log").read_text().splitlines() == ["2 power"]


def main():
    executable, console, action_console = map(os.path.abspath, sys.argv[1:])
    environment = os.environ.copy()
    environment["NO_PROXY"] = environment["no_proxy"] = "127.0.0.1,localhost"
    with tempfile.TemporaryDirectory(prefix="blitz-downloader-") as temporary:
        root = Path(temporary)
        for mode in ("progress-resume", "progress", "basic", "filenames", "queue", "saved-queue", "pause", "changed", "changing", "publication", "storage-failure",
                     "action-directories", "power-success", "power-cancel", "action-failure", "action-storage", "settings-failure", "pending-power-cancel", "power-pause"):
            with fixture() as (_, base):
                subprocess.run([executable, mode, base, str(root / mode)],
                               check=True, env=environment, timeout=40)
        test_crash(executable, root / "crash", environment)
        test_console(console, root / "console", environment)
        test_console_actions(action_console, root / "console-actions", environment)
    print("Persistent downloader and console integration tests passed.")


if __name__ == "__main__":
    main()
