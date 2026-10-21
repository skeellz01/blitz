#!/usr/bin/env python3
"""Register/unregister Blitz's native host for the current user (stdlib only)."""
import argparse
import json
import os
from pathlib import Path
import re
import sys
import tempfile

HOST = "com.blitz.downloads"
BROWSERS = ("chrome", "chromium", "brave", "edge")


# Shared bridge configuration stays at the platform default even when the
# downloader history uses --data-dir; the browser launches the host without custom flags.
def data_root(platform=sys.platform):
    if platform == "win32":
        return Path(os.environ["LOCALAPPDATA"]) / "Blitz"
    if platform == "darwin":
        return Path.home() / "Library/Application Support/Blitz"
    return Path(os.environ.get("XDG_DATA_HOME", str(Path.home() / ".local/share"))) / "blitz"


def browser_root(browser, platform=sys.platform):
    if platform == "darwin":
        suffix = {"chrome": "Google/Chrome", "chromium": "Chromium", "brave": "BraveSoftware/Brave-Browser", "edge": "Microsoft Edge"}[browser]
        return Path.home() / "Library/Application Support" / suffix
    suffix = {"chrome": "google-chrome", "chromium": "chromium", "brave": "BraveSoftware/Brave-Browser", "edge": "microsoft-edge"}[browser]
    return Path(os.environ.get("XDG_CONFIG_HOME", str(Path.home() / ".config"))) / suffix


def registry_key(browser):
    product = {"chrome": r"Google\Chrome", "chromium": "Chromium", "brave": r"BraveSoftware\Brave-Browser", "edge": r"Microsoft\Edge"}[browser]
    return rf"Software\{product}\NativeMessagingHosts\{HOST}"


# Replace each manifest/config as a complete file so a browser cannot read a
# half-written registration. The temporary is beside its target for atomic replacement.
def atomic_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=path.parent, delete=False) as stream:
            temporary = Path(stream.name)
            json.dump(value, stream, ensure_ascii=False, indent=2)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
        if os.name != "nt":
            path.chmod(0o600)
    finally:
        if temporary and temporary.exists():
            temporary.unlink()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("install", "uninstall"))
    parser.add_argument("--browser", action="append", choices=BROWSERS, required=True)
    parser.add_argument("--extension-id", action="append", default=[])
    parser.add_argument("--blitz", type=Path)
    parser.add_argument("--host", type=Path)
    parser.add_argument("--data-dir", type=Path, help="Blitz service history directory")
    parser.add_argument("--downloads-dir", type=Path)
    parser.add_argument("--browser-config-dir", type=Path, help="Custom browser user-data/config directory (one browser only)")
    args = parser.parse_args(argv)
    browsers = list(dict.fromkeys(args.browser))
    if args.browser_config_dir and (len(browsers) != 1 or sys.platform == "win32"):
        parser.error("--browser-config-dir requires one macOS/Linux browser")
    root = data_root().resolve()
    config_path = root / "browser-bridge.json"
    config = json.loads(config_path.read_text(encoding="utf-8")) if config_path.exists() else {}
    manifests = [root / f"{HOST}.{browser}.json" if sys.platform == "win32" else
                 (args.browser_config_dir or browser_root(browser)).expanduser().resolve() / "NativeMessagingHosts" / f"{HOST}.json"
                 for browser in browsers]
    if args.action == "install":
        if not args.extension_id or any(not re.fullmatch("[a-p]{32}", value) for value in args.extension_id):
            parser.error("provide at least one explicit 32-character extension ID (letters a–p)")
        if not args.blitz or not args.host:
            parser.error("--blitz and --host are required for install")
        blitz, host = args.blitz.expanduser().resolve(), args.host.expanduser().resolve()
        if not blitz.is_file() or not host.is_file():
            parser.error("both executable paths must exist")
        if os.name != "nt" and (not os.access(blitz, os.X_OK) or not os.access(host, os.X_OK)):
            parser.error("Blitz and its host must be executable")
        # Keep earlier browser/store IDs when adding another registration; all
        # installed copies still contact the same per-user bridge configuration.
        origins = sorted(set(config.get("allowed_origins", [])) | {f"chrome-extension://{value}/" for value in args.extension_id})
        # A registration must never introduce wildcard origins through an old config.
        if any(not re.fullmatch(r"chrome-extension://[a-p]{32}/", value) for value in origins):
            parser.error("existing bridge configuration contains invalid allowed origins")
        config.update(version=1, blitz_executable=str(blitz), data_directory=str((args.data_dir or Path(config.get("data_directory", str(root)))).expanduser().resolve()), allowed_origins=origins)
        if args.downloads_dir:
            config["downloads_directory"] = str(args.downloads_dir.expanduser().resolve())
        manifest = {"name": HOST, "description": "Blitz browser download bridge", "path": str(host), "type": "stdio", "allowed_origins": origins}
        # Refuse to silently replace a different application using this host name.
        for path in manifests:
            if path.exists() and json.loads(path.read_text(encoding="utf-8")).get("name") != HOST:
                parser.error(f"unrecognized native-host manifest: {path}")
        atomic_json(config_path, config)
        for browser, path in zip(browsers, manifests):
            atomic_json(path, manifest)
            if sys.platform == "win32":
                import winreg
                with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, registry_key(browser), 0, winreg.KEY_SET_VALUE) as key:
                    winreg.SetValueEx(key, "", 0, winreg.REG_SZ, str(path))
            print(f"Registered {browser}: {path}")
        print(f"Bridge configuration: {config_path}")
    else:
        for browser, path in zip(browsers, manifests):
            if path.exists():
                manifest = json.loads(path.read_text(encoding="utf-8"))
                if manifest.get("name") != HOST:
                    parser.error(f"refusing to remove unrecognized manifest: {path}")
            # A later installation may have taken over this registry key. Remove
            # it only if it still identifies the manifest selected by this invocation.
            if sys.platform == "win32":
                import winreg
                try:
                    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, registry_key(browser)) as key:
                        current = winreg.QueryValueEx(key, "")[0]
                    if Path(current).resolve() != path.resolve():
                        parser.error("registry entry points to another installation")
                    winreg.DeleteKey(winreg.HKEY_CURRENT_USER, registry_key(browser))
                except FileNotFoundError:
                    pass
            path.unlink(missing_ok=True)
            print(f"Unregistered {browser}")
        print("Blitz history, downloads, and shared bridge configuration were retained.")


if __name__ == "__main__":
    main()
