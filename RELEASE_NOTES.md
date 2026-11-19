# Blitz v1.0.0

Blitz downloads public HTTP and HTTPS files through a shared background service. Eligible downloads use parallel ranges and retain verified checkpoints so interrupted jobs can resume. The console can queue, pause, resume, and cancel downloads.

## Downloads

Desktop console archives target Windows 11 x64, Ubuntu 24.04 x64, and macOS 15 or later on Apple Silicon. Keep the extracted directory intact and follow the runtime prerequisites in the README. The Notcurses dashboard is available in source builds.

The bundled Chromium extension uses guided unpacked installation and can hand public downloads to Blitz. Chrome, Brave, and Edge are outside the verified v1 browser scope. Downloads that need cookies, credentials, or browser session state should stay in the browser.

Use `SHA256SUMS.txt` to check the downloaded archives. The standalone extension ZIP requires a compatible Blitz desktop install and native host registration.
