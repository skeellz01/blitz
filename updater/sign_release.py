"""Sign the assembled release checksums locally with OpenSSL 3 or newer."""
import argparse
import hashlib
from pathlib import Path
import re
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("directory", type=Path)
    parser.add_argument("--key", type=Path, default=Path.home() / ".config/blitz-release/ed25519.pem")
    args = parser.parse_args()
    if not re.fullmatch(r"v(?:0|[1-9][0-9]*)(?:\.(?:0|[1-9][0-9]*)){2}", args.tag):
        parser.error("Expected a stable tag such as v1.2.0")
    expected = {"blitz-browser-extension.zip"}
    for platform in ("windows-x64.zip", "ubuntu-24.04-x64.tar.gz", "macos-arm64.tar.gz"):
        expected.add(f"blitz-{args.tag[1:]}-{platform}")
    manifest = args.directory / "SHA256SUMS.txt"
    content = manifest.read_bytes()
    for line in content.decode("ascii").splitlines():
        digest, _, name = line.partition("  ")
        if name not in expected:
            parser.error(f"Unexpected or duplicate asset {name!r}")
        expected.remove(name)
        if hashlib.sha256((args.directory / name).read_bytes()).hexdigest() != digest:
            parser.error(f"Checksum mismatch for {name}")
    if expected:
        parser.error(f"Missing entries for {sorted(expected)}")
    public = Path(__file__).with_name("release.pub")
    with tempfile.TemporaryDirectory() as tmp:
        checked = Path(tmp) / "checksums"
        checked.write_bytes(content)
        sig = Path(tmp) / "signature"
        common = ["openssl", "pkeyutl", "-rawin", "-in", checked]
        subprocess.run(common + ["-sign", "-inkey", args.key, "-out", sig], check=True)
        subprocess.run(common + ["-verify", "-pubin", "-inkey", public, "-sigfile", sig], check=True)
        (args.directory / "SHA256SUMS.txt.sig").write_bytes(sig.read_bytes())


if __name__ == "__main__":
    main()
