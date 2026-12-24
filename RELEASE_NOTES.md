# Blitz v1.1.1

Launch Blitz in an interactive terminal on Windows, macOS or Linux to open the full dashboard by default. The desktop downloads include everything needed to render the dashboard without installing Notcurses.

- Use the keyboard or mouse to manage downloads. Press `?` for shortcuts and `b` for browser integration.
- Give the dashboard at least 80 columns and 24 rows. Widen the window to 110 columns to see the inspector.
- Run `blitz --console` for the text menu. Blitz also uses the console when input or output is redirected or the dashboard cannot initialize.

## Upgrading

Run `blitz --stop-service` before replacing the desktop files. Keep the extracted folder together. If you moved Blitz, open **Browser integration → Add extension** to update the native host registration.

Desktop downloads support Windows 11 x64, Ubuntu 24.04 x64 and macOS 15 or later on Apple Silicon. See the [installation requirements](https://github.com/skeellz01/blitz/blob/v1.1.1/README.md#install-blitz-v1). The standalone Chromium extension requires Blitz and its native host. Use `SHA256SUMS.txt` to verify the archives.
