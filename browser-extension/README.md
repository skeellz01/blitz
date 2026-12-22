<img src="blitz-128.png" alt="" width="72" height="72">

# Blitz browser extension

Blitz v1 targets Chromium 120 or later with guided unpacked installation, a native host, and a shared background downloader. Setup also recognizes Chrome, Brave, and Edge. These browsers are outside the verified v1 scope.

## Build and connect

From the Blitz repository:

```sh
cmake -S . -B build
cmake --build build --parallel
cmake --build build --target browser_extension_package
```

1. Run Blitz, press **b** in the dashboard or choose **Browser integration** in the console, and select your installed browser.
2. Choose **Add extension**. Blitz registers its native host for the current user and opens the selected browser. Python and administrator access are unnecessary.
3. For local builds, enable **Developer mode**, choose **Load unpacked**, and select the bundled `browser-extension` folder Blitz opens. The public manifest key keeps its ID stable across folders, so no ID copying is required. For a release with a store listing, approve installation on the store page instead.
4. Open the Blitz popup and select **Reconnect**. Success shows **Blitz connected**.

The setup screen reports **Bridge configured** after registration; opening a browser alone does not prove the extension is connected. **Open browser** retries a failed launch. If another queue is already configured, **Use this queue** explicitly switches browser downloads to the current Blitz data directory. Other registered origins are retained.

The normal build bundles extension assets beside Blitz; `cmake --install build --prefix YOUR_PREFIX` installs them under `share/blitz/browser-extension` with both executables in `bin`. Keep the installed extension folder available after loading it. Moving a previously loaded unpacked folder requires loading it again and repeating setup.

### Advanced developer registration

The original Python installer remains available for custom profiles, nonstandard browser locations, and explicit IDs. Load the source extension or an extracted `build/blitz-browser-extension.zip`, copy its ID from the extensions page, then run:

```sh
python3 browser-extension/install.py install \
  --browser chrome \
  --extension-id YOUR_32_CHARACTER_EXTENSION_ID \
  --blitz /absolute/path/to/blitz/build/blitz \
  --host /absolute/path/to/blitz/build/blitz-native-host
```

Use `--browser chromium`, `--browser brave`, or `--browser edge` for another browser. Repeat `--browser` and `--extension-id` to register multiple browsers or store-specific IDs. Paths must identify real executables; on Windows use `python` and the built `.exe` files, typically in `build/Debug`. Keep their libcurl/OpenSSL DLLs available beside the executables or on `PATH`.

Optional installer arguments:

- `--data-dir /absolute/path`: use a separate Blitz history directory.
- `--downloads-dir /absolute/path`: set the background service's session directory override. Stop an existing service before changing its override.
- `--browser-config-dir /absolute/path`: register in a custom browser user-data/config directory on macOS/Linux. Specify one browser per invocation. For nonstandard browser channels, use the channel's actual native-host lookup location.

Setup writes per-user native-host manifests and a shared `browser-bridge.json` in Blitz's platform-default data directory. Windows registration uses HKCU; administrator access is unnecessary. Only explicit extension origins are allowed. Custom extensions without the bundled public key may change ID when moved; register their new IDs before testing again.

Open the extension popup and select **Reconnect**. A successful connection starts Blitz automatically. Right-click a public download link and choose **Download with Blitz**, or initiate a normal browser download with automatic capture enabled.

## Background downloads

```sh
./build/blitz                         # attach the TUI/console to the shared queue
./build/blitz --stop-service          # finish current requests, checkpoint, and stop
./build/blitz --standalone            # original pause-on-exit, exclusive process mode
```

Pass the same `--data-dir` when viewing or stopping a custom service. Closing the terminal or browser does not stop the service. Startup is on demand; no login item, system service, or scheduled task is installed. An automatically launched service writes failures to `service.log` in its data directory. `--service` also allows a foreground service for diagnostics.

Captured jobs start automatically, subject to Blitz's three-download limit. Older manually queued and paused downloads continue waiting until you choose **Start queue**. A held browser handoff stays unscheduled even if the manual queue starts. After an orderly service shutdown, in-flight jobs are paused; after a crash they are marked failed, preserving checkpoints for explicit resume. Already committed browser jobs still waiting in the queue remain eligible after service restart.

The terminal and browser use the same history, download destination rules, checkpoints, integrity checks, and collision-safe publication. Detaching a terminal retains service state, including an explicitly enabled completion-action countdown. A new browser submission cancels a pending shutdown/restart authorization, as other new work does.

## Capture and recovery

Automatic capture requires a uniquely observed HTTP/HTTPS GET request, an active unpaused download, and a browser safety state of `safe` or `deepScannedSafe`. Ambiguous requests, POSTs, unknown methods, incognito downloads, extension-generated downloads, and `blob:`/`data:` files stay with the browser. Site access restrictions may prevent request observation; in that case capture is skipped. The extension does not scan pages or enumerate links.

Blitz uses its own credential-free HTTP request. It does not import cookies, Authorization headers, POST bodies, referrers, or browser user-agent overrides. Direct and signed public links work; login-dependent or browser-bound links may fail validation or transfer. A server returning a successful HTML login page cannot always be recognized as an authentication failure. Turn capture off for sites that require browser context.

The extension pauses the browser transfer while Blitz validates and durably saves a held job. Preparation has a ten-second extension deadline and an eight-second network-probe timeout. Before cancellation, a failure resumes the browser. After Chromium confirms cancellation, the extension commits the held job. Stable request identifiers prevent duplicate jobs when acknowledgements are lost. Abort tombstones prevent late preparations from taking ownership after fallback.

The extension journals each ownership transition in local extension storage and reconciles on worker activation, browser startup, once per minute, and when reconnecting. An uncertain commit remains visible as **Waiting for Blitz confirmation**. If transfer fails after acceptance, the popup offers **Retry in browser**; fallback is explicit and the extension does not recapture it. Later terminal retries and browser retries should not be initiated simultaneously.

The popup refreshes the shared queue once per second while open. All connected profiles can see filenames and control jobs from the desktop or other browsers, even with capture off. Active includes queued and paused jobs. All includes failures and cancellations. Each page shows up to 30 jobs. Pause waits for outstanding requests. Resume can wait for a slot. Confirming cancellation keeps saved checkpoints and history. Controls disappear during final publication. As in the desktop app, pause, resume and cancel disable pending completion actions.

The popup estimates speed from received bytes over roughly three seconds. Unknown sizes show transferred bytes without an ETA or percentage. Queue snapshots omit URLs and local paths and stay in memory. Update both native executables and reload the extension together. Restart the service if an older version is running. Blitz owns transfer progress and finished files; the original browser entry is cancelled rather than reporting native download progress in the browser's downloads shelf. No browser-history entries or user files are deleted. Download URLs (which can include signed tokens) are stored locally in Blitz history and the extension journal, never in synchronized extension storage.

## Uninstall the bridge

```sh
python3 browser-extension/install.py uninstall --browser chrome
```

Repeat for each registered browser and pass the same `--browser-config-dir` if one was used. This removes the selected manifests/registry entries. It retains shared bridge configuration, downloads, and Blitz history. Stop the service separately if desired, and remove the extension from the browser's extensions page.

## Protocol and tests

The native host is `com.blitz.downloads`. Messages are UTF-8 JSON with a native-endian unsigned 32-bit byte length. Native messages are limited to 1 MiB; private IPC messages are limited to 16 MiB. Version 1 browser operations are `ping`, `prepare`, `lookup`, `commit`, `abort`, `browser_queue`, `browser_pause`, `browser_resume`, and `browser_cancel`. The native host blocks raw history, service administration and power controls. IDs and 64-bit values use decimal strings. Responses distinguish `prepared`, `committed`, and `aborted` ownership from transfer status.

Private IPC uses an owner-only Unix socket directory or a Windows named pipe with a current-user DACL and remote clients rejected. Canonical data directories identify service instances. Client notification cursors are independent; up to 512 recent notices are retained, with overflow signaled to clients. History upgrades back up version 1/2 CSVs before writing version 3; malformed or unknown histories are preserved.

```sh
node --test tests/extension_test.mjs
ctest --test-dir build --output-on-failure
```

The suite exercises actual framed native messages, startup races, shared terminal history, public downloads, redirect/signed links, scheduling limits, orderly restart/crash recovery, malformed frames, and history migration. JavaScript mocks cover browser cancellation races, preparation deadlines, worker restarts, unknown commit outcomes, explicit fallback, and excluded downloads. The installer tests use isolated temporary homes/configurations. No test installs into the user's browser profile.

An optional real-browser check is available as `node tests/browser_smoke.mjs build/blitz build/blitz-native-host`. It requires Playwright and a compatible Chromium test build; set `BLITZ_PLAYWRIGHT_MODULE` to the Playwright module and `BLITZ_CHROMIUM_EXECUTABLE` to the browser binary when they are outside the normal package/cache locations. The test uses a temporary home/profile, verifies a real native handoff and downloaded bytes, and saves `build/blitz-extension-popup.png`. This has been run successfully with Chromium on macOS; Chrome, Brave, Edge, Linux, and Windows still need their own real-browser checks.

CI builds and runs tests on macOS, Linux, and Windows. The v1 release gate is a real Chromium installation and download smoke check on each packaged OS. Enterprise policy deployment and Snap/Flatpak browser confinement remain outside this version.

### Store releases

Release builds can set `-DBLITZ_CHROME_EXTENSION_ID=YOUR_PUBLISHED_ID` and/or `-DBLITZ_EDGE_EXTENSION_ID=YOUR_PUBLISHED_ID`. IDs must contain exactly 32 letters a–p and identify published, verified listings. Chrome, Chromium, and Brave use the Chrome Web Store ID; Edge uses its own Add-ons ID. Empty IDs retain local setup. Blitz constructs the official listing URL, registers its explicit origin, and leaves installation approval to the browser. Publishing and store review happen separately; this repository does not contain live listing IDs.

The service greeting advertises supported terminal operations without changing protocol version 1. Legacy services remain readable, but Blitz offers a checkpointed restart before enabling unsupported pause/resume or cancel controls. Terminal cancellation uses `cancel` with a decimal-string `job_id`; browser/native-host callers cannot invoke it. Optional `cancel_requested` telemetry distinguishes stopping transfers from finished cancellation. Browser `ping` and handoff framing remain compatible.
