# Blitz v1.1.0

Manage the full Blitz queue from the browser, including downloads started in the desktop app or another connected browser.

- Track live speed, progress, bytes transferred and estimated time remaining when available.
- Pause and resume individual downloads. Cancel with inline confirmation and keep saved checkpoints.
- Switch between Active, Completed and All in the redesigned popup. Blitz now uses the blue Bolt B icon.

## Upgrading from v1.0.0

Stop the old service with `blitz --stop-service` before replacing the desktop files. Install the new desktop archive and reload the updated unpacked extension. If the install location changed, use **Browser integration → Add extension** to register the new native host.

Every browser profile connected to the same queue can see filenames and control downloads, even when automatic capture is off. The popup keeps live queue data in memory. Pausing, resuming or canceling disables pending completion actions, just as in the desktop app.

## Downloads

Desktop console archives target Windows 11 x64, Ubuntu 24.04 x64, and macOS 15 or later on Apple Silicon. Keep the extracted directory intact and follow the runtime prerequisites in the README. The Notcurses dashboard is available in source builds.

The bundled Chromium extension uses guided unpacked installation and can hand public downloads to Blitz. Chrome, Brave, and Edge are outside the verified v1 browser scope. Downloads that need cookies, credentials, or browser session state should stay in the browser.

Use `SHA256SUMS.txt` to check the downloaded archives. The standalone extension ZIP requires a compatible Blitz desktop install and native host registration.
