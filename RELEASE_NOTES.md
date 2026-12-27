# Blitz v1.2.0

Blitz now checks GitHub Releases for updates and shows a notice in the dashboard, console and browser popup. Press **u** in Blitz or run `blitz --update` to read the release notes. You can install, skip that version or decide later.

Blitz downloads the update only after you confirm the exact version. It verifies the signed checksums, saves progress, pauses active transfers and restarts. Resume downloads when you’re ready.

Run `blitz --disable-update-checks` to turn off automatic checks. Manual checks remain available.

## Upgrading from v1.1.x

Install v1.2.0 manually to enable future in-app updates. Run `blitz --stop-service` before replacing the desktop files. Extract the complete archive into a writable folder. If you moved Blitz, open **Browser integration → Add extension** to update the native host registration.

Desktop downloads support Windows 11 x64, Ubuntu 24.04 x64 and macOS 15 or later on Apple Silicon. See the [installation requirements](https://github.com/skeellz01/blitz/blob/v1.2.0/README.md#install-blitz-v1). The standalone Chromium extension requires Blitz and its native host.
