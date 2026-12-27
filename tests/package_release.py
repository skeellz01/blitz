"""Archive the staged install and exercise the extracted release layout."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


def main():
    platform, build, stage, dist = sys.argv[1:]
    build, stage, dist = (Path(path).resolve() for path in (build, stage, dist))
    windows = platform == "windows-x64"
    suffix = ".exe" if windows else ""
    shutil.copyfile("RELEASE_NOTES.md", stage / "RELEASE_NOTES.md")
    dist.mkdir(parents=True, exist_ok=True)

    version = subprocess.check_output(
        [stage / "bin" / f"blitz{suffix}", "--version"], text=True
    ).strip()
    match = re.fullmatch(r"Blitz (\d+\.\d+\.\d+)", version)
    if not match:
        raise RuntimeError(f"Unexpected version output: {version!r}")
    name = f"blitz-{match[1]}-{platform}"
    if not (stage / "bin" / f"blitz-updater-{match[1]}{suffix}").is_file():
        raise RuntimeError("Release missing the versioned updater")
    (stage / ".blitz-package").write_bytes(f"v{match[1]}\n".encode("ascii"))
    with tempfile.TemporaryDirectory() as packaging:
        shutil.copytree(stage, Path(packaging) / name)
        archive = shutil.make_archive(
            str(dist / name), "zip" if windows else "gztar", packaging, name
        )

    # Exercise the actual update decoder and staged version probe on this OS.
    subprocess.run(["go", "test", "-run", "^TestPackagedRelease$", "-count=1", "."],
                   cwd="updater", check=True, timeout=180,
                   env=dict(os.environ, BLITZ_TEST_ARCHIVE=archive, BLITZ_TEST_TAG=f"v{match[1]}"))

    # Use a short path for Unix-domain sockets and isolate the registration state.
    with tempfile.TemporaryDirectory(prefix="bz-", dir="/tmp" if not windows else None) as tmp:
        root = Path(tmp)
        shutil.unpack_archive(archive, root)
        install = root / name
        blitz = install / "bin" / f"blitz{suffix}"
        host = install / "bin" / f"blitz-native-host{suffix}"
        env = os.environ.copy()
        if windows:
            # Keep build-tree or vcpkg DLLs from masking an incomplete package.
            env["PATH"] = str(Path(env["SYSTEMROOT"]) / "System32")
        else:
            for key in ("LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH", "DYLD_FALLBACK_LIBRARY_PATH"):
                env.pop(key, None)
        installed_version = subprocess.check_output([blitz, "--version"], text=True, env=env)
        if installed_version.strip() != version:
            raise RuntimeError(f"Unexpected installed version: {installed_version!r}")
        subprocess.run([host], input=b"", check=True, env=env, timeout=10)
        subprocess.run([sys.executable, "tests/release_terminal.py", blitz, root / "terminal"],
                       check=True, env=env, timeout=45)
        setup_test = build / ("Release" if windows else "") / f"browser_setup_tests{suffix}"
        # This fixture uses fake launch and registry services.
        subprocess.run([setup_test, root / "setup", blitz], check=True, timeout=30)
        if os.environ.get("BLITZ_PLAYWRIGHT_MODULE"):
            extension = install / "share" / "blitz" / "browser-extension"
            subprocess.run(
                ["node", "tests/browser_smoke.mjs", blitz, host, extension],
                check=True, timeout=180,
            )
        if platform.startswith("ubuntu"):
            for binary in (blitz, host):
                libraries = subprocess.check_output(["ldd", binary], text=True, env=env)
                if "not found" in libraries:
                    raise RuntimeError(libraries)


if __name__ == "__main__":
    main()
