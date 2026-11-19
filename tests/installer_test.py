"""Installer registrations are tested only in an isolated temporary home."""
import contextlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import types
import unittest
from unittest.mock import patch

SOURCE = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("blitz_installer", SOURCE / "browser-extension/install.py")
installer = importlib.util.module_from_spec(spec)
spec.loader.exec_module(installer)


class InstallerTests(unittest.TestCase):
    def test_platform_locations(self):
        self.assertTrue(installer.browser_root("brave", "darwin").as_posix().endswith("BraveSoftware/Brave-Browser"))
        self.assertTrue(str(installer.browser_root("edge", "linux")).endswith("microsoft-edge"))
        self.assertEqual(installer.registry_key("edge"), r"Software\Microsoft\Edge\NativeMessagingHosts\com.blitz.downloads")
        self.assertEqual(installer.registry_key("chrome"), r"Software\Google\Chrome\NativeMessagingHosts\com.blitz.downloads")

    # Simulate winreg on every platform; registrations must never alter the
    # developer's actual browser lookup keys while testing install/uninstall.
    def test_windows_registration_without_touching_registry(self):
        registry = {}
        @contextlib.contextmanager
        def create(root, key, *args):
            registry.setdefault(key, None)
            yield key
        @contextlib.contextmanager
        def open_key(root, key):
            if key not in registry:
                raise FileNotFoundError(key)
            yield key
        fake = types.SimpleNamespace(
            HKEY_CURRENT_USER=1, KEY_SET_VALUE=2, REG_SZ=1,
            CreateKeyEx=create, OpenKey=open_key,
            SetValueEx=lambda key, name, reserved, kind, value: registry.__setitem__(key, value),
            QueryValueEx=lambda key, name: (registry[key], 1),
            DeleteKey=lambda root, key: registry.pop(key),
        )
        with tempfile.TemporaryDirectory(prefix="blitz-win-installer-") as directory:
            root = Path(directory)
            host, blitz = root / "host.exe", root / "blitz.exe"
            for path in (host, blitz):
                path.write_text("fixture",encoding="utf-8")
                path.chmod(0o700)
            with patch.object(installer, "data_root", return_value=root/"data"), patch.object(sys, "platform", "win32"), patch.dict(sys.modules, {"winreg": fake}):
                installer.main(["install", "--browser", "chrome", "--browser", "edge", "--extension-id", "a"*32, "--blitz", str(blitz), "--host", str(host)])
                for browser in ("chrome", "edge"):
                    manifest = Path(registry[installer.registry_key(browser)])
                    self.assertEqual(json.loads(manifest.read_text(encoding="utf-8"))["type"], "stdio")
                installer.main(["uninstall", "--browser", "edge"])
                self.assertNotIn(installer.registry_key("edge"), registry)
                self.assertIn(installer.registry_key("chrome"), registry)

    @unittest.skipIf(os.name == "nt", "POSIX manifest path test; Windows registry behavior has a separate isolated test")
    def test_install_uninstall_and_custom_directory(self):
        with tempfile.TemporaryDirectory(prefix="blitz-installer-") as directory:
            root = Path(directory)
            host, blitz = root / "host-文件", root / "blitz-文件"
            for path in (host, blitz):
                path.write_text("#!/bin/sh\nexit 0\n",encoding="utf-8")
                path.chmod(0o700)
            with patch.object(installer, "data_root", return_value=root/"data"), patch.object(installer, "browser_root", side_effect=lambda b:root/b):
                installer.main(["install", "--browser", "chrome", "--browser", "edge", "--extension-id", "a"*32, "--blitz", str(blitz), "--host", str(host)])
                for browser in ("chrome", "edge"):
                    path = root/browser/"NativeMessagingHosts/com.blitz.downloads.json"
                    manifest = json.loads(path.read_text(encoding="utf-8"))
                    self.assertEqual(manifest["path"], str(host.resolve()))
                    self.assertEqual(manifest["allowed_origins"], ["chrome-extension://"+"a"*32+"/"])
                installer.main(["uninstall", "--browser", "chrome"])
                self.assertFalse((root/"chrome/NativeMessagingHosts/com.blitz.downloads.json").exists())
                self.assertTrue((root/"edge/NativeMessagingHosts/com.blitz.downloads.json").exists())
                self.assertTrue((root/"data/browser-bridge.json").exists())
                custom = root/"custom-文件"
                installer.main(["install", "--browser", "chromium", "--browser-config-dir", str(custom), "--extension-id", "b"*32, "--blitz", str(blitz), "--host", str(host)])
                config = json.loads((root/"data/browser-bridge.json").read_text(encoding="utf-8"))
                self.assertEqual(len(config["allowed_origins"]),2)
                self.assertTrue((custom/"NativeMessagingHosts/com.blitz.downloads.json").exists())
                with self.assertRaises(SystemExit):
                    installer.main(["install", "--browser", "chrome", "--extension-id", "*", "--blitz", str(blitz), "--host", str(host)])


if __name__ == "__main__":
    unittest.main()
