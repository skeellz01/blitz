"""Run the C network tests against a disposable loopback HTTP server."""

import http.server
import os
import re
import socket
import subprocess
import sys
import threading


DATA = bytes(range(256)) * 32


# Routes deliberately return ignored ranges, malformed metadata, and truncated
# bodies. These are protocol fixtures, not examples of production HTTP handling.
class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def reply(self, status, headers, body=b""):
        self.send_response(status)
        for name, value in headers:
            self.send_header(name, str(value))
        self.send_header("Connection", "close")
        self.end_headers()
        self.close_connection = True
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            # Probe requests and invalid responses intentionally stop at headers.
            pass

    def do_GET(self):
        path = self.path
        if path in ("/redirect", "/redirect-loop", "/redirect-file"):
            location = {
                "/redirect": "/file",
                "/redirect-loop": "/redirect-loop",
                "/redirect-file": "file:///not-an-http-download",
            }[path]
            self.reply(302, [("Location", location), ("Content-Length", 4),
                             ("Content-Range", "deliberately ignored")], b"junk")
            return
        if path == "/error":
            self.reply(404, [("Content-Length", 9)], b"not found")
            return
        if path == "/interim":
            self.wfile.write(b"HTTP/1.1 103 Early Hints\r\n"
                             b"Content-Length: 777\r\n\r\n")
        if path == "/empty":
            if self.headers.get("Range"):
                self.reply(416, [("Content-Range", "bytes */0"), ("Content-Length", 0)])
            else:
                self.reply(200, [("Content-Length", 0)])
            return
        if path in ("/ignore", "/unknown"):
            headers = [] if path == "/unknown" else [("Content-Length", len(DATA))]
            self.reply(200, headers, DATA)
            return

        match = re.fullmatch(r"bytes=(\d+)-(\d+)", self.headers.get("Range", ""))
        if path == "/unsolicited-range":
            start, end = 0, 9
        elif match:
            start, end = map(int, match.groups())
        else:
            self.reply(200, [("Content-Length", len(DATA))], DATA)
            return
        if start >= len(DATA):
            self.reply(416, [("Content-Range", f"bytes */{len(DATA)}"),
                             ("Content-Length", 0)])
            return
        end = min(end, len(DATA) - 1)
        body = DATA[start:end + 1]
        total = "*" if path == "/unknown-total" else str(len(DATA))
        content_range = f"bytes {start}-{end}/{total}"
        if path == "/wrong-range":
            content_range = f"bytes {start + 1}-{end + 1}/{len(DATA)}"
        elif path == "/invalid-total":
            content_range = f"bytes {start}-{end}/{end}"
        elif path == "/malformed-range":
            content_range = "bytes this-is-not-a-range"
        elif path == "/overflow-range":
            content_range = f"bytes {start}-{end}/9223372036854775808"

        # Mixed case also exercises portable, case-insensitive header parsing.
        headers = [("cOnTeNt-RaNgE", content_range)]
        if path == "/missing-range":
            headers = []
        if path == "/duplicate-range":
            headers.append(("Content-Range", content_range))
        if path == "/encoded":
            headers.append(("Content-Encoding", "gzip"))
        if path not in ("/oversized", "/no-length", "/trailers"):
            length = len(body) + 1 if path == "/wrong-length" else len(body)
            headers.append(("cOnTeNt-LeNgTh", length))
        if path == "/truncated":
            body = body[:-1]
        if path == "/oversized":
            body += b"extra bytes"
        if path == "/trailers":
            headers.append(("Transfer-Encoding", "chunked"))
            body = (f"{len(body):x}\r\n".encode() + body +
                    b"\r\n0\r\nContent-Range: bytes 99-100/999\r\n\r\n")
        self.reply(206, headers, body)


def main():
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    server.daemon_threads = True
    serving = threading.Thread(target=server.serve_forever, daemon=True)
    serving.start()
    try:
        # Keep a port bound without listening so the failure test cannot race
        # another process acquiring the port between discovery and connection.
        with socket.socket() as refused:
            refused.bind(("127.0.0.1", 0))
            base = f"http://127.0.0.1:{server.server_port}"
            unavailable = f"http://127.0.0.1:{refused.getsockname()[1]}/file"
            environment = os.environ.copy()
            environment["NO_PROXY"] = "127.0.0.1,localhost"
            environment["no_proxy"] = "127.0.0.1,localhost"
            result = subprocess.run([sys.argv[1], base, unavailable],
                                    env=environment, timeout=35)
            return result.returncode
    finally:
        server.shutdown()
        server.server_close()
        serving.join()


if __name__ == "__main__":
    sys.exit(main())
