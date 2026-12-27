<img src="browser-extension/blitz-128.png" alt="" width="72" height="72">

# Blitz

Blitz is a cross-platform HTTP and HTTPS downloader written in C. It splits eligible files into chunks, downloads them concurrently, and assembles them locally. A shared background service handles jobs from the terminal or the bundled Chromium extension.

## Install Blitz v1

Download and extract the archive for your platform from [GitHub Releases](https://github.com/skeellz01/blitz/releases). Keep the extracted directory together so Blitz can find its native host and browser assets.

| Archive | Requirements | Start |
| --- | --- | --- |
| Windows x64 | Windows 11 x64 and Microsoft Visual C++ 2015–2022 x64 Redistributable | `bin\blitz.exe` |
| Ubuntu x64 | Ubuntu 24.04 x64 with `libcurl4t64` and `libssl3t64` | `./bin/blitz` |
| macOS Apple Silicon | macOS 15 or later with Homebrew `openssl@3` installed | `./bin/blitz` |

Run `blitz --version` to check the installed version. Run Blitz in an interactive terminal to open the dashboard. Use `blitz --console` for the text menu. See the [v1 release notes](RELEASE_NOTES.md) and [browser setup](browser-extension/README.md).

## Updating Blitz

Starting in v1.2.0, the dashboard, console and browser popup share a daily check for the latest stable release on GitHub. The check sends no download history or account credentials. Run `blitz --disable-update-checks` to opt out or `blitz --enable-update-checks` to turn checks back on.

Press **u** in the dashboard or console, or run `blitz --update`, to check manually and review the release notes. Press Enter to defer, type `skip` to hide that version’s notice, or type the exact confirmation shown, such as `install v1.2.1`. The browser popup can only notify you. Each installation requires fresh approval in a terminal.

Blitz fetches the matching desktop archive directly from GitHub Releases after approval. It checks the Ed25519 signature on the checksum list and verifies the archive before stopping the service. Active jobs are paused for restart. Resume them in Blitz. Keep the entire extracted release in a folder you can write to, including the hidden `.blitz-package` file. For protected installations or versions before v1.2.0, stop the service and upgrade manually. Reload a bundled unpacked extension in your browser after an update. Separately installed extensions must be updated separately.

## Downloads

There are three active download slots. Each parallel download uses up to ten workers with equal contiguous shares: a 1024 MB file gives each worker about 102.4 MB. Shares differ by at most one byte when rounding is needed. Each worker requests its share in pieces of up to 4 MiB, saving completed pieces as recovery checkpoints. Three active downloads can therefore use up to thirty transfer workers.

Parallel transfers require a known size, range support, and a strong ETag so that pieces from different versions cannot be mixed. Other servers use one full-file request. Partial single-stream transfers restart from the beginning.

## Built with

- C (C17)
- Go 1.23 or newer for the [release updater](updater/README.md). Use `-DBLITZ_UPDATER=ON` to require it or `OFF` to omit it. Only complete release archives support in-place installation.
- CMake (currently requires 4.2 or newer)
- libcurl 7.85 or newer, built with HTTP and HTTPS support
- OpenSSL 3.0 or newer Crypto library for SHA-256 (independent of libcurl’s TLS backend)
- Optional on Unix builds with automatic renderer selection: Notcurses 3 and pkg-config
- Python 3 for the local-server network tests

## Building

On macOS, CMake can use the libcurl supplied with the Xcode Command Line Tools or Xcode SDK. If it cannot find a suitable version, install one with `brew install curl` and configure with `-DCURL_ROOT="$(brew --prefix curl)"`.

Install OpenSSL’s development package as well: `brew install openssl@3` on macOS, `sudo apt install libssl-dev` on Debian/Ubuntu, or `sudo dnf install openssl-devel` on Fedora. CMake requires OpenSSL 3.0 or newer and links only its Crypto component; use `-DOPENSSL_ROOT_DIR=/absolute/prefix` for a custom installation.

On Debian/Ubuntu, install the curl development package with `sudo apt install libcurl4-openssl-dev`. On Fedora, use `sudo dnf install libcurl-devel`. Check that your distribution provides libcurl 7.85 or newer; older releases may require an upgrade or a separate libcurl installation.

On Windows, use a libcurl build matching your compiler and architecture, including its HTTPS backend. For example, with vcpkg and 64-bit MSVC, install `curl:x64-windows` and `openssl:x64-windows` and pass `-DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake` to CMake, adjusting the path to your vcpkg checkout. In CLion, put this option in your CMake profile and reload the project. Keep any required runtime DLLs available when running Blitz.

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

The `thread_tests`, `storage_tests`, `settings_tests`, `net_tests`, and `downloader_tests` targets can also be built independently. Run server-based tests through CTest so their Python runners manage temporary HTTP servers on `127.0.0.1`. Tests use temporary directories and local fixture data, including child-process termination and recovery; they do not use your history, Downloads folder, or public internet access.

To build just the application without Python or test targets, configure with `-DBUILD_TESTING=OFF`. To keep thread tests but skip network tests, use `-DBLITZ_NETWORK_TESTS=OFF` instead.

## Running Blitz

Run `blitz` in Windows Terminal or an interactive macOS or Linux terminal to open the dashboard. The desktop archives include the renderer. Use at least **80 columns × 24 rows**. At **110 columns** the inspector appears beside the list. Smaller windows show a resize notice while downloads continue.

Use `--console` for the text menu or `--tui` to require the dashboard. Redirected input or output, a dumb terminal, or a terminal that fails initialization selects the console automatically. Both modes support `--data-dir` and `--downloads-dir`.

To build the same dashboard as the desktop archives, run

```sh
cmake -S . -B build -DBLITZ_TUI=ON
cmake --build build
./build/blitz
```

The default source setting, `BLITZ_TUI=AUTO`, prefers Notcurses 3 on Unix when detected by pkg-config and otherwise uses the built-in renderer. Choose `OFF` for a console-only build.

| Key | Action |
| --- | --- |
| ↑ / ↓ or j / k | Select a download |
| Tab / Shift-Tab | Change filter |
| Enter | Open / close scrollable download details |
| Space | Pause / resume the highlighted queued, active, or paused download |
| x | Cancel the highlighted running, queued, or paused download; keep checkpoints |
| b | Browser integration: register the bridge and open extension installation |
| Esc | Close the current dialog, including download details |
| n | Add a URL |
| s | Start the queue |
| r | Retry/resume the selected paused, failed, or canceled job |
| c | Clear completed entries from the queue list; keep downloaded files |
| , | Edit settings |
| a | Enable on-complete action for this queue run |
| F8 | Disable on-complete actions, including inside dialogs |
| ? | Show help |
| q | Quit, confirming checkpointed exit when downloads are active |

Click filters, rows, footer shortcuts, or dialog buttons; the mouse wheel moves through downloads or scrolls open details. In forms, Tab selects fields/buttons, Enter activates, and Esc cancels. Enter in the URL field adds to the queue; Ctrl-S or **Add & Start** also starts all eligible waiting jobs. Adding to a running queue lets the scheduler dispatch the new job normally. A new service starts with the manual queue stopped; captured browser jobs can start independently. Reopening the interface attaches to the current service state.

Space pauses the highlighted download after its current requests finish and checkpoints are saved. A second press resumes that job when a slot is available, even with the manual queue stopped; other waiting jobs keep waiting. Paused downloads stay paused until explicitly resumed or the whole queue is started with `s`. Use `r` for failures and file-change recovery. Space still types spaces in form fields.

Press `x` to cancel the selected download, or choose `x` in the console and enter its ID. Cancel aborts active HTTP requests, including metadata and full-file requests, and stops further dispatch for that job. The dashboard shows **Canceling** while requests stop, then **Canceled**. History and completed checkpoints remain available; press `r` (console: Retry/resume by ID) to explicitly retry, then start the queue if it is stopped. Starting the queue alone does not restart canceled jobs. Cancellation disables on-complete actions and does not affect other downloads. A file whose final publication has already begun finishes normally and cannot be canceled. The shortcut stays inactive while typing in dialogs.

An older background service can remain running after rebuilding Blitz. Blitz detects missing pause support and offers **Restart service**, also available in Settings and as console option `9`. Restart finishes current requests and saves checkpoints before launching the current executable with the same queue and directory override. Active jobs stay paused until explicitly resumed; declining keeps the existing service running. Other attached clients may disconnect during replacement.

Press `c` on the dashboard (or enter `c` at the console menu) to clear completed entries across all filters. Queued, active, paused, failed, and canceled downloads stay in the list. Downloaded files remain on disk, and cleared entries stay hidden after reopening. Retained `cleared` records reserve their job IDs so future downloads cannot reuse old checkpoint folders. Clearing also disables any on-complete action. The shortcut does not run while typing in a dialog; Ctrl-C still quits.

The All, Active, Waiting, Completed, and Failed filters preserve selection by job ID. Waiting includes queued and paused jobs in FIFO order. Live bytes include in-flight writes and may exceed saved checkpoint bytes; only durable checkpoints are used for recovery. Speed uses newly received bytes over a rolling three-second window, excluding recovered bytes. Unknown sizes show no percentage/ETA. Checking, downloading, assembling, and publishing are distinct phases; a completed status requires durable publication. On-complete countdowns remain visible above dialogs.

Optional POSIX terminal integration tests require `pyte` (`python3 -m pip install pyte`) and can be enabled with `-DBLITZ_TUI_TERMINAL_TESTS=ON`. They run the configured dashboard renderer in a PTY at wide/compact sizes, resize forms, exercise Unicode input and mouse events, and use **fake OS actions only**. To save rendered text snapshots, set `BLITZ_TUI_SNAPSHOTS=/absolute/output/path`; installing Pillow additionally enables PNG snapshots. The normal test suite does not require either Python package.

### Console interface

Run the built `blitz` executable and choose:

1. **New download**: enter a URL. Blitz saves a job ID and reserves a filename in Downloads.
2. **History/queue**: view statuses, queue positions, saved bytes, paths, and errors.
3. **Retry/resume by ID**: put a failed, paused, or canceled job at the queue's tail, keeping its ID.
4. **Start queue**: allow up to three queued/paused jobs to run. Additional jobs wait in FIFO order.
5. **Exit**: detach from the background service. In `--standalone` mode, confirm whether to pause active jobs before exiting.
6. **Settings**: view/change the default download directory, reset it to the platform default, or choose an on-complete action.
7. **Enable on-complete action for this queue run**: explicitly authorize the saved Shutdown/Restart preference for this run.
8. **Disable on-complete action**: disable the action and cancel its countdown. You can also enter `:cancel` at any input prompt.

The manual queue starts stopped when a new service starts. Reopening Blitz attaches to the existing service; captured browser jobs can run independently of the manual queue. Once started, it keeps filling available slots as jobs finish or fail. Menu input remains responsive while transfers run. Progress is checkpointed in history; the console prints notices without repainting the download list.

In standalone mode, confirmed exit stops new requests and waits for requests already in progress to finish. Completed pieces are saved and unfinished jobs become `paused`. A full-file request or publication already in progress finishes before exit. Standalone EOF also requests a checkpointed exit; ordinary EOF detaches from the service. After a forced termination, jobs left `ongoing` become `failed` with an interruption message; select Retry/resume to recover them.

## Persistent history and files

Blitz keeps `downloads.csv`, `settings.ini`, `history.lock`, and `partials/<id>/<generation>/` in:

| Platform | Application data |
| --- | --- |
| Windows | The user's LocalAppData folder, under `Blitz` |
| macOS | `~/Library/Application Support/Blitz` |
| Linux | `$XDG_DATA_HOME/blitz`, or `~/.local/share/blitz` |

Finished files go to the platform's Downloads folder (including Linux XDG configuration and Windows redirected Known Folders). Explicit URL extensions are preserved. For extensionless short links, Blitz uses the redirected filename when it supplies an extension. Filenames are sanitized and numbered when necessary, and existing files are never overwritten during publication.

For isolated profiles or development, override the directories explicitly:

```sh
./build/blitz --data-dir /absolute/path/to/history --downloads-dir /absolute/path/to/output
```

The CSV stores job IDs, queue order, URLs, destinations, statuses (`queued`, `ongoing`, `paused`, `completed`, `failed`, `needs_attention`, `canceled`), sizes, partition settings, generations, validators, errors, and timestamps. Fields support commas, quotes, and embedded newlines. Unknown schemas or malformed history cause an error and are preserved. A session lock prevents another downloader process from using the same history simultaneously. Terminal clients and the native browser bridge share one background service rather than opening competing histories. Browser handoff identifiers and ownership states are included in version 3; valid earlier histories receive a backup before migration.

Each successful CSV update replaces an entire synced snapshot atomically. Workers have separate files and send progress to the scheduler; only the scheduler updates history. A storage failure stops dispatch and requests a checkpointed shutdown.

On resume, Blitz rechecks the effective URL, size, strong ETag, and any server-supplied whole-file SHA-256. Matching jobs reuse verified checkpoints, even if CSV progress lagged when the process was killed. Unfinished temporary pieces are downloaded again. A changed or unverifiable source now becomes **Needs attention**; Blitz preserves the original identity and parts instead of silently restarting. Jobs needing attention and canceled jobs stay out of automatic scheduling. Other downloads keep running.

### Changed links and recovery

Press `r` on an affected TUI download, or choose **Retry/resume by ID** in the console, to review the original and current source information:

- **Provide replacement link:** supply a link to the original version. Parts can be reused when it resolves to the original resource with the same strong ETag and size, or when both servers supply the same whole-file SHA-256 and size. Guarded range support is required. Matching filenames, sizes, or ETags at unrelated URLs are not sufficient proof. Failed replacement URLs remain saved for another attempt.
- **Restart current:** explicitly accept a fresh download of the displayed current source. Blitz rechecks it immediately before restarting; another detectable change requires a new decision. It retains the job ID and folder, reserves the newly resolved filename without overwriting existing files, durably commits a new generation, and only then removes superseded parts.
- **Cancel download:** retain history and parts but remove the job from automatic scheduling. Press `r` later to revisit its recovery choices.
- **Keep for later / Esc:** defer the decision. This is the default TUI action.

The TUI’s **Attention** filter includes pending recoveries and retained cancellations. Notices do not interrupt another text-entry dialog, and F8 still cancels on-complete actions everywhere. Source changes during a transfer follow the same recovery flow after active workers settle. Every issue disables the current queue run’s on-complete action.

### Checksums and history upgrades

Each completed checkpoint has a synced SHA-256 sidecar bound to its byte range and generation directory. Blitz verifies it before reuse and verifies the exact bytes copied during assembly. Missing or damaged pieces are repaired using guarded requests to the confirmed version. A checkpoint is not acknowledged in history until both its data and checksum have been saved.

Blitz requests and accepts SHA-256 from the HTTP **Repr-Digest** field, including full-response trailers. This describes the whole representation. A range response’s **Content-Digest** is not treated as a whole-file checksum. Weak ETags and unsupported hash algorithms do not provide whole-file proof; malformed or conflicting SHA-256 fields produce a metadata error. There is no manual checksum field.

Before publication, Blitz hashes the ready file and checks any expected server digest. A mismatch becomes **Needs attention** and prevents publication, on-complete actions, and on-complete countdowns. Without an expected server digest, the calculated SHA-256 is recorded but is not presented as independent verification of the original file. ETags remain HTTP version identifiers; they are not assumed to be cryptographic hashes.

CSV history uses schema version 3. Version 1 and 2 histories are fully validated, backed up, then atomically upgraded. Invalid histories are preserved. Existing pieces without historical sidecars must first match guarded remote ranges before Blitz creates sidecars; hashing the current local data alone would not detect earlier corruption. This one-time verification can transfer the retained bytes again. Legacy ready files without a historical checksum are revalidated through the normal recovery path.

Assembly uses a bounded buffer and retains a complete ready file until final publication and the `completed` CSV update succeed. This also lets a retry recover after a crash between publication and the final history update.


## Settings and on-complete actions

Settings are global preferences stored beside history, protected by the same session lock. Missing settings use the platform Downloads directory and **Do nothing**. The versioned UTF-8 INI file quotes directory values and escapes backslashes, quotes, newlines, carriage returns, and tabs. Unsupported or malformed settings stop startup with an error and are preserved. Settings saves use a synced atomic replacement; failed validation or saving leaves the previous preferences active.

The effective directory is the explicit `--downloads-dir` override, then the saved directory, then the platform default. Settings displays any active override. A custom directory must be absolute; Blitz creates it and checks that it can write there before saving. Changes apply to newly added jobs. Existing jobs keep their saved folder through redirects, retries, resuming, and filename collisions.

The on-complete action is **Do nothing**, **Open file**, **Shut down**, or **Restart**. Action changes affect future completion events, including currently running jobs. Open file runs once after the final file is published and its completed history record is saved, using the final numbered path. Failed or paused jobs and historical completed records do not open files. Action errors appear separately in the console; they do not change a completed download into a failed download.

Saving an on-complete preference **does not enable it**. Add work, select **Enable on-complete action for this queue run**, and start the queue. You can also enable the action while jobs are active. You cannot enable an on-complete action for an empty queue. A queue run lasts from its first dispatch until all active and eligible waiting jobs have drained. A 60-second countdown starts only if at least one job completed and every job attempted during that run succeeded. Historical failures do not prevent a later successful run.

Countdown notices update even while console input is idle. Use **Disable on-complete action** or type `:cancel` and press Enter, including at a nested settings prompt. New downloads/retries, settings updates, failures, storage errors, and stopping the service (or closing standalone Blitz) disable the action and cancel a pending countdown. Jobs added during a running period join that period, but require renewed explicit enabling. Every new downloader/service starts disabled; detaching a terminal retains service state. At expiry Blitz rechecks the queue, stops dispatch, uses the approval, and issues one request. A queued request remains cancellable until the action worker claims it for the OS. OS rejection is reported without automatic retry. After issuance, the OS controls the request.

Native integrations use argument arrays, without shell interpolation, `sudo`, or forced application closure:

- **Windows:** ShellExecuteExW opens the file with its association. Power requests use ExitWindowsEx and require the account's shutdown privilege; unavailable privileges or rejected requests are reported. See [Microsoft's ExitWindowsEx documentation](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-exitwindowsex).
- **macOS:** `/usr/bin/open` opens files. Fixed System Events scripts run through `/usr/bin/osascript` for shutdown/restart. macOS may prompt for Automation access to System Events; denying permission produces an action error.
- **Linux:** opening requires `xdg-open` and a working desktop association. Power requests use `systemctl --no-ask-password poweroff` or `reboot`; systemd and appropriate authorization are required. Blitz does not request interactive privilege elevation. See [systemctl documentation](https://www.freedesktop.org/software/systemd/man/latest/systemctl.html).

Launch and permission handling run on a separate action worker. Launcher exit statuses are monitored without blocking downloads or menu input. Closing Blitz does not wait for opened applications to close and suppresses actions that have not started.

The settings suite covers defaults, escaped/Unicode paths, corruption, failed atomic saves, fake action execution, and monotonic timed waits. Downloader scenarios cover CLI precedence, saved-folder retention, durable completion ordering, action errors, queue-run success/failure, explicit enabling, cancellation, pause/reopen, and idle expiry using an injected clock. A separate `blitz_console_tests` executable always uses fake OS calls and a controllable clock to test idle console notices and cancellation. All automated action tests use fakes; they never open files or perform real power operations. Windows and Linux native backends still require validation on those platforms.



## Why I'm building it

I wanted to build my own downloader and understand what goes on behind it: making network requests, working with threads, and writing the downloaded data to disk. This is me putting those pieces together in one project.


### Browser integration and background lifecycle

See [browser-extension/README.md](browser-extension/README.md) for Chrome, Chromium, Brave, and Edge setup, per-user native-host registration, permissions, and recovery behavior.

Press `b` in the dashboard or choose **Browser integration** in the console, select a browser, and choose **Add extension**. Blitz registers its native host without Python or administrator access. Current builds open guided local setup: enable Developer mode, choose Load unpacked, and select the bundled folder Blitz opens. v1 uses the bundled unpacked extension. The extension popup's **Reconnect** action verifies the connection.

Ordinary `blitz` startup now attaches to or starts the background service. Exiting its TUI/console detaches while downloads continue. Use `blitz --stop-service` to checkpoint and stop, or `blitz --standalone` for the original exclusive pause-on-exit lifecycle. Custom instances use the same `--data-dir` for startup, viewing, and shutdown. Do not run a standalone owner against an active service's history.

The browser extension captures public HTTP/HTTPS GET downloads by default and provides a capture toggle and **Download with Blitz** context-menu action. Captured jobs start without releasing older manual or paused jobs. Login cookies, POST bodies, browser-generated files, incognito downloads, and unsafe/ambiguous downloads are excluded. Build a loadable ZIP with `cmake --build build --target browser_extension_package`.

The new browser test suites cover the native-host/service integration and mocked Chromium handoff races. GitHub Actions includes macOS, Linux, and Windows builds; browser-specific manual smoke validation remains necessary before release. The bridge vendors MIT-licensed [cJSON 1.7.19](vendor/cjson/LICENSE).
