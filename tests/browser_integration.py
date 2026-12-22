"""Real native framing, private IPC, shared service and browser-job persistence."""
import concurrent.futures
import csv
import hashlib
import io
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
from download_server import fixture, DATA

BLITZ, HOST = map(lambda p: str(Path(p).resolve()), sys.argv[1:3])
CORE = str(Path(sys.argv[3]).resolve()) if len(sys.argv) > 3 else None
ORIGIN = "chrome-extension://" + "a" * 32 + "/"


def endpoint(root):
    directory = str(root.resolve())
    if os.name == "nt":
        directory = "\\\\?\\" + directory.lower()
        sid = next(row[1] for row in csv.reader(subprocess.check_output(["whoami", "/user", "/fo", "csv", "/nh"], text=True).splitlines()) if len(row) > 1)
        return rf"\\.\pipe\Blitz-{sid}-{hashlib.sha256(directory.encode()).hexdigest()}"
    return f"/tmp/blitz-{os.getuid()}/{hashlib.sha256(directory.encode()).hexdigest()[:32]}.sock"


def read_exact(stream, size):
    parts = []
    while size:
        data = stream.read(size)
        if not data:
            raise EOFError("truncated response")
        parts.append(data)
        size -= len(data)
    return b"".join(parts)


def rpc(root, op, **fields):
    payload = json.dumps(dict(version=1, op=op, **fields), ensure_ascii=False).encode()
    if os.name == "nt":
        stream = open(endpoint(root), "r+b", buffering=0)
        sock = None
    else:
        sock = socket.socket(socket.AF_UNIX)
        sock.settimeout(15)
        sock.connect(endpoint(root))
        stream = sock.makefile("rwb", buffering=0)
    try:
        stream.write(struct.pack("=I", len(payload)) + payload)
        size, = struct.unpack("=I", read_exact(stream, 4))
        response = json.loads(read_exact(stream, size))
        return response
    finally:
        stream.close()
        if sock:
            sock.close()


def wait(predicate, description, timeout=15):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = predicate()
        if result:
            return result
        time.sleep(.04)
    raise AssertionError("Timed out: " + description)


# Exchange raw bytes with the actual host binary. Parsing its entire stdout
# catches stray logs as well as incorrect UTF-8 byte lengths or framing.
def native(config, op, **fields):
    data = json.dumps(dict(version=1, op=op, **fields), ensure_ascii=False).encode()
    result = subprocess.run([HOST, ORIGIN, "--config", str(config)], input=struct.pack("=I", len(data)) + data, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=25)
    assert result.returncode == 0, result.stderr
    stream = io.BytesIO(result.stdout)
    size, = struct.unpack("=I", read_exact(stream, 4))
    response = json.loads(read_exact(stream, size))
    assert not stream.read(), "Unexpected stdout after framed response"
    return response


def stop(root):
    return subprocess.run([BLITZ, "--stop-service", "--data-dir", str(root)], capture_output=True, timeout=90)


def history(root):
    response = rpc(root, "history")
    assert response["ok"], response
    return response["snapshot"]


def ready(data):
    try:
        return rpc(data, "ping")["ok"]
    except (OSError, EOFError):
        return False


def run(root):
    data, downloads = root / "data-文件", root / "Downloads-文件"
    config = root / "bridge-文件.json"
    config.write_text(json.dumps(dict(version=1, blitz_executable=BLITZ, data_directory=str(data), downloads_directory=str(downloads), allowed_origins=[ORIGIN])), encoding="utf-8")
    with fixture() as (server, base):
        try:
            if CORE:
                subprocess.run([CORE, base, str(root / "browser-core")], check=True, timeout=30)
            # Six simultaneous foreground clients must attach to one owner.
            args = [BLITZ, "--console", "--data-dir", str(data), "--downloads-dir", str(downloads)]
            with concurrent.futures.ThreadPoolExecutor(6) as pool:
                results = list(pool.map(lambda _: subprocess.run(args, input=b"5\n", capture_output=True, timeout=20), range(6)))
            assert all(r.returncode == 0 for r in results), [(r.stdout, r.stderr) for r in results]
            assert native(config, "ping")["ok"]
            first, second = rpc(data, "hello"), rpc(data, "hello")
            assert first["ok"] and second["ok"]
            conflict = subprocess.run([BLITZ, "--console", "--data-dir", str(data), "--downloads-dir", str(root / "other")], input=b"5\n", capture_output=True, timeout=15)
            assert conflict.returncode != 0 and b"conflict" in conflict.stderr
            manual = rpc(data, "add", url=base + "/normal/manual.zip")
            assert manual["ok"]
            held = native(config, "prepare", request_id="held-request", url=base + "/normal/held.zip")
            assert held["ok"] and held["handoff"] == "prepared"
            page = native(config, "browser_queue", view="active", offset="0")
            assert page["ok"] and [j["id"] for j in page["jobs"]] == [manual["job_id"]], page
            assert page["jobs"][0]["name"] == "manual.zip" and "url" not in page["jobs"][0]
            assert not native(config, "history")["ok"]
            assert not native(config, "browser_cancel", job_id=held["job_id"])["ok"]
            duplicate = native(config, "prepare", request_id="held-request", url=base + "/normal/held.zip")
            assert duplicate["job_id"] == held["job_id"]
            assert not native(config, "prepare", request_id="held-request", url=base + "/normal/different.zip")["ok"]
            assert native(config, "abort", request_id="held-request")["handoff"] == "aborted"
            assert not native(config, "commit", request_id="held-request")["ok"]
            assert native(config, "abort", request_id="before-prepare")["handoff"] == "aborted"
            assert not native(config, "prepare", request_id="before-prepare", url=base + "/normal/late.zip")["ok"]
            assert not native(config, "prepare", request_id="credentials", url="https://user:secret@example.test/file")["ok"]
            assert not native(config, "prepare", request_id="bad token", url=base + "/normal/a")["ok"]
            assert not native(config, "prepare", request_id="bad-url", url="file:///etc/passwd")["ok"]
            assert not native(config, "stop")["ok"], "Native host exposed service controls"
            assert not native(config, "toggle_pause", job_id=manual["job_id"])["ok"]
            assert not native(config, "cancel", job_id=manual["job_id"])["ok"], "Native host exposed terminal cancellation"
            assert not rpc(data, "toggle_pause", job_id=held["job_id"])["ok"], "Aborted handoff was resumed"
            # Real transfer validation fails before browser ownership is taken.
            assert not native(config, "prepare", request_id="unavailable", url="http://127.0.0.1:1/unavailable")["ok"]
            # Held preparation survives an orderly service restart.
            prepared = native(config, "prepare", request_id="restart-held", url=base + "/normal/restart.zip")
            assert stop(data).returncode == 0
            resumed = native(config, "lookup", request_id="restart-held")
            assert resumed["handoff"] == "prepared" and resumed["job_id"] == prepared["job_id"]
            assert history(data)["active"] == "0"
            native(config, "abort", request_id="restart-held")
            # Native host process exit and UI detach do not own transfer lifetime.
            jobs = []
            for index in range(4):
                token = f"parallel-{index}"
                response = native(config, "prepare", request_id=token, url=base + f"/gated/browser-{index}.zip")
                jobs.append(response["job_id"])
                assert native(config, "commit", request_id=token)["handoff"] == "committed"
                assert native(config, "commit", request_id=token)["job_id"] == response["job_id"]
            wait(lambda: history(data)["active"] == "3", "three active browser jobs")
            rows = history(data)["records"]
            assert next(r for r in rows if r["id"] == manual["job_id"])["status"] == "0", "Manual job was auto-started"
            assert sum(r["status"] == "1" for r in rows) == 3
            server.release_all()
            # The fourth job's gate may be created after the first release.
            def completed():
                server.release_all()
                snapshot = history(data)
                return snapshot if sum(r["status"] == "3" for r in snapshot["records"]) == 4 else None
            completed_snapshot = wait(completed, "all browser jobs completed")
            assert completed_snapshot["queue_running"] == "0"
            for r in completed_snapshot["records"]:
                if r["id"] in jobs:
                    assert Path(r["destination"]).read_bytes() == DATA[1]
            for greeting in (first, second):
                notice = rpc(data, "notice", cursor=greeting["notice_cursor"])
                assert notice["ok"] and notice["available"], notice
            # A normal client sees the shared history and exits without stopping it.
            viewed = subprocess.run(args, input=b"2\n5\n", capture_output=True, timeout=15)
            assert viewed.returncode == 0 and b"completed" in viewed.stdout
            assert native(config, "lookup", request_id="parallel-0")["status"] == "completed"
            for token, url in (("redirect", base + "/short-zip"), ("signed", base + "/normal/signed.zip?token=a%2Bb&expires=9999999999")):
                prepared_link = native(config, "prepare", request_id=token, url=url)
                assert prepared_link["handoff"] == "prepared"
                assert native(config, "commit", request_id=token)["handoff"] == "committed"
                wait(lambda: native(config, "lookup", request_id=token)["status"] == "completed", token + " download")
            # Oversized and truncated native frames are rejected without stdout noise.
            for frame in (struct.pack("=I", 1024*1024+1), struct.pack("=I", 40) + b"{}", b"\x01"):
                bad = subprocess.run([HOST, ORIGIN, "--config", str(config)], input=frame, capture_output=True, timeout=10)
                assert bad.returncode != 0 and not bad.stdout
            for payload in (b'{"version":1,"op":"ping","op":"stop"}', b'{"version":1,"op":"ping"} trailing', b'{"op":"ping","version":2}', b'{"op":"ping","version":1,"x":"\\u0000"}'):
                bad = subprocess.run([HOST, ORIGIN, "--config", str(config)], input=struct.pack("=I",len(payload))+payload, capture_output=True, timeout=10)
                response = json.loads(bad.stdout[4:])
                assert not response["ok"], response
            denied = subprocess.run([HOST, "chrome-extension://"+"b"*32+"/", "--config", str(config)], input=struct.pack("=I",len(b'{"version":1,"op":"ping"}'))+b'{"version":1,"op":"ping"}', capture_output=True, timeout=10)
            assert not json.loads(denied.stdout[4:])["ok"]
            selected = rpc(data, "add", url=base + "/normal/selected.zip")["job_id"]
            assert native(config, "browser_pause", job_id=selected)["ok"]
            assert not native(config, "browser_pause", job_id=selected)["ok"]
            assert next(r for r in history(data)["records"] if r["id"] == selected)["status"] == "2"
            assert native(config, "browser_resume", job_id=selected)["ok"]
            wait(lambda: next(r for r in history(data)["records"] if r["id"] == selected)["status"] == "3", "selected job resume over IPC")
            snapshot = history(data)
            assert snapshot["queue_running"] == "0"
            assert next(r for r in snapshot["records"] if r["id"] == manual["job_id"])["status"] == "0"
            assert not rpc(data, "toggle_pause", job_id=selected)["ok"], "Completed job was restarted"
            extra = rpc(data, "add", url=base + "/normal/extra.zip")["job_id"]
            assert native(config, "browser_cancel", job_id=extra)["ok"]
            jobs = native(config, "browser_queue", view="all", offset="0")["jobs"]
            assert any(j["id"] == extra and j["status"] == "canceled" for j in jobs)
            # Console cancellation travels through the client facade and stops
            # in-flight HTTP requests without waiting for the server's gate.
            canceled = rpc(data, "add", url=base + "/gated/ipc-cancel.zip")["job_id"]
            assert rpc(data, "toggle_pause", job_id=canceled)["paused"] is True
            assert rpc(data, "toggle_pause", job_id=canceled)["paused"] is False
            wait(lambda: server.held["/gated/ipc-cancel.zip"] == 10, "active transfer before console cancel")
            cancellation = subprocess.run(args, input=f"x\n{canceled}\n5\n".encode(), capture_output=True, timeout=10)
            assert cancellation.returncode == 0 and b"Download canceled" in cancellation.stdout, (cancellation.stdout, cancellation.stderr)
            wait(lambda: history(data)["active"] == "0", "HTTP requests stopped after console cancel", timeout=5)
            saved = next(r for r in history(data)["records"] if r["id"] == canceled)
            assert saved["status"] == "6" and not Path(saved["destination"]).exists(), saved
            server.gate("/gated/ipc-cancel.zip").set()
            assert not rpc(data, "cancel", job_id=selected)["ok"], "Completed file was canceled"
            assert stop(data).returncode == 0
            # Abrupt service death releases ownership but preserves held work.
            owner = subprocess.Popen([BLITZ, "--service", "--data-dir", str(data), "--downloads-dir", str(downloads)], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            try:
                wait(lambda: ready(data), "explicit service startup")
                before_crash = native(config, "prepare", request_id="crash-held", url=base + "/normal/crash-held.zip")
                owner.kill()
                owner.wait(timeout=10)
                recovered = native(config, "lookup", request_id="crash-held")
                assert recovered["handoff"] == "prepared" and recovered["job_id"] == before_crash["job_id"]
                assert native(config, "commit", request_id="crash-held")["handoff"] == "committed"
                wait(lambda: native(config, "lookup", request_id="crash-held")["status"] == "completed", "download after owner crash")
            finally:
                if owner.poll() is None:
                    owner.kill()
                    owner.wait(timeout=10)
                owner.stderr.close()
        finally:
            server.release_all()
            stop(data)


# Start with a valid generated row, then remove only later schema columns.
# This isolates migration behavior from mistakes in a hand-written legacy fixture.
def migration(root):
    for version, columns in ((1,16),(2,27)):
        data = root / f"migration-{version}"
        data.mkdir()
        # Generate a valid current history through the real standalone CLI.
        subprocess.run([BLITZ, "--standalone", "--console", "--data-dir", str(data), "--downloads-dir", str(root / "migration-downloads")], input=b"1\nhttps://example.invalid/old.zip\n5\n", capture_output=True, check=True, timeout=10)
        csv_path = data / "downloads.csv"
        rows = list(csv.reader(io.StringIO(csv_path.read_text(encoding="utf-8"))))
        rows = [row[:columns] for row in rows]
        rows[1][0] = str(version)
        with csv_path.open("w",newline="",encoding="utf-8") as stream:
            csv.writer(stream).writerows(rows)
        original = csv_path.read_bytes()
        subprocess.run([BLITZ, "--standalone", "--console", "--data-dir", str(data)], input=b"5\n",capture_output=True,check=True,timeout=10)
        assert (data / f"downloads.csv.v{version}.bak").read_bytes() == original
        current = list(csv.reader(io.StringIO(csv_path.read_text(encoding="utf-8"))))
        assert current[1][0] == "3" and current[1][-3:] == ["","0","0"]


with tempfile.TemporaryDirectory(prefix="blitz-browser-") as directory:
    root = Path(directory).resolve()
    run(root)
    migration(root)
print("Browser bridge, shared service, real downloads, framing, and migration checks passed.")
