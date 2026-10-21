// The journal records ownership, not just progress: before confirmed browser
// cancellation fallback is safe; after it, uncertain commits must be reconciled.
export const HOST = "com.blitz.downloads";
const SAFE = new Set(["safe", "deepScannedSafe"]);
// Unresolved ownership records must survive recent-history pruning, regardless
// of age. Terminal records can be trimmed without losing a pending handoff.
const ACTIVE = new Set(["pausing", "preparing", "returning", "cancelling", "committing", "pending"]);
const publicURL = value => {
  try { const u = new URL(value); return ["http:", "https:"].includes(u.protocol) && !u.username && !u.password; }
  catch { return false; }
};
const message = error => error?.message || String(error);

export function createController(chrome, {now = Date.now, uuid = () => crypto.randomUUID(), timeoutMs = 10000} = {}) {
  let writes = Promise.resolve();
  const running = new Map();
  // Native calls can overlap, but read/modify/write cycles on local storage
  // cannot: serializing them prevents one download from overwriting another's journal.
  const mutate = fn => {
    const job = writes.then(async () => {
      const {handoffs = {}} = await chrome.storage.local.get("handoffs");
      const value = await fn(handoffs);
      // Retain unresolved transfers even when there are many recent entries.
      const terminal = Object.values(handoffs).filter(h => !ACTIVE.has(h.stage)).sort((a, b) => b.created - a.created);
      for (const h of terminal.slice(50)) delete handoffs[h.id];
      await chrome.storage.local.set({handoffs});
      return value;
    });
    writes = job.catch(() => {});
    return job;
  };
  const patch = (id, change) => mutate(all => { if (all[id]) Object.assign(all[id], change); return all[id]; });
  const get = async id => { await writes; return (await chrome.storage.local.get("handoffs")).handoffs?.[id]; };
  // Deduplicate work in this worker instance. The durable request token handles
  // the separate case where the worker dies and loses this in-memory map.
  const exclusive = (id, fn) => {
    if (running.has(id)) return running.get(id);
    const job = fn().finally(() => running.delete(id)); running.set(id, job); return job;
  };
  async function native(op, fields = {}, late) {
    // Timing out does not cancel a native process or its network probe. Keep
    // observing a late result so a preparation can still be explicitly aborted.
    const raw = chrome.runtime.sendNativeMessage(HOST, {version: 1, op, ...fields}).then(reply => {
      if (reply?.version !== 1 || reply.ok !== true) throw new Error(reply?.error || "Invalid Blitz response.");
      return reply;
    });
    let timer, expired = false;
    const deadline = new Promise((_, reject) => { timer = setTimeout(() => { expired = true; reject(new Error("Blitz did not respond within 10 seconds.")); }, timeoutMs); });
    if (late) raw.then(reply => { if (expired) return late(reply); }).catch(() => {});
    try { return await Promise.race([raw, deadline]); } finally { clearTimeout(timer); }
  }
  async function item(id) {
    if (id == null) return null;
    return (await chrome.downloads.search({id}))[0] || null;
  }
  const cancelled = value => value?.state === "interrupted" && value.error === "USER_CANCELED";
  async function abort(h) { await native("abort", {request_id: h.id}); }
  async function returnToBrowser(h, error) {
    // Persist before resuming: a late preparation can only be aborted, never committed.
    await patch(h.id, {stage: "returning", error});
    if (h.downloadId != null) {
      const current = await item(h.downloadId);
      if (current?.state === "in_progress" && current.paused) await chrome.downloads.resume(h.downloadId);
    }
    try { await abort(h); } catch { /* Startup/alarm reconciliation will retry the abort. */ return; }
    await patch(h.id, {stage: h.downloadId == null ? "manual_failed" : "browser", status: h.downloadId == null ? "failed" : "browser", error});
  }
  // At this boundary the browser copy is cancelled (or no browser copy existed
  // for a manual submission). A missing reply must never trigger automatic fallback.
  async function accept(h) {
    await patch(h.id, {stage: "committing", browserCancelled: true});
    try {
      const reply = await native("commit", {request_id: h.id});
      if (!reply.found || reply.handoff !== "committed") throw new Error("Blitz has not confirmed ownership yet.");
      await patch(h.id, {stage: "accepted", jobId: reply.job_id, status: reply.status, error: reply.transfer_error || ""});
    } catch (error) {
      await patch(h.id, {stage: "pending", browserCancelled: true, error: message(error)});
    }
  }
  async function prepare(h) {
    await patch(h.id, {stage: "preparing"});
    try {
      const reply = await native("prepare", {request_id: h.id, url: h.url}, async () => {
        const current = await get(h.id);
        if (current && ["returning", "browser", "manual_failed"].includes(current.stage)) {
          try { await abort(current); await patch(h.id, {stage: current.downloadId == null ? "manual_failed" : "browser", status: current.downloadId == null ? "failed" : "browser"}); } catch { /* Journal remains recoverable. */ }
        }
      });
      if (!reply.found || reply.handoff !== "prepared") throw new Error("Blitz could not prepare this handoff.");
      await patch(h.id, {jobId: reply.job_id});
      if (h.downloadId == null) { await accept(h); return; }
      const current = await item(h.downloadId);
      if (current?.state !== "in_progress" || !current.paused || !SAFE.has(current.danger)) {
        await returnToBrowser(h, "The browser download changed before handoff."); return;
      }
      await patch(h.id, {stage: "cancelling"});
      // Never interpret cancel() resolving as proof: Chromium also resolves it
      // for completed, already interrupted, or missing downloads.
      try { await chrome.downloads.cancel(h.downloadId); } catch { /* Inspect the actual resulting state. */ }
      const result = await item(h.downloadId);
      if (!cancelled(result)) { await returnToBrowser(h, "The browser did not confirm cancellation."); return; }
      await accept(h);
    } catch (error) {
      await returnToBrowser(h, message(error));
    }
  }
  async function rememberRequest(details) {
    if (details.incognito || details.tabId < 0 || !publicURL(details.url)) return;
    // Only method, URLs, and timing are observed. No headers, cookies, or body.
    const {requests = {}} = await chrome.storage.session.get("requests");
    const old = requests[details.requestId];
    requests[details.requestId] = {urls: [...new Set([...(old?.urls || []), details.url])],
      // Redirects retain their request ID. Once any hop was non-GET, a later
      // GET must not make the original POST/body-dependent request eligible.
      get: details.method === "GET" && old?.get !== false, time: now()};
    const entries = Object.entries(requests).filter(([, r]) => now() - r.time < 30000).slice(-256);
    await chrome.storage.session.set({requests: Object.fromEntries(entries)});
  }
  // Request events can arrive together; serialize session writes independently
  // of slower native handoffs so redirects retain the original method.
  let requestWrites = Promise.resolve();
  const observeRequest = details => {
    requestWrites = requestWrites.then(() => rememberRequest(details)).catch(() => {});
    return requestWrites;
  };
  async function captureDownload(download) {
    const {enabled = true} = await chrome.storage.local.get("enabled");
    if (!enabled || download.incognito || download.byExtensionId || download.paused || download.state !== "in_progress" ||
        !SAFE.has(download.danger) || !publicURL(download.url) || !publicURL(download.finalUrl || download.url)) return false;
    // DownloadItem has no request ID. Require one recent URL match rather than
    // guessing which of several requests supplied a download, then consume it once.
    const match = requestWrites.then(async () => {
      const {requests = {}} = await chrome.storage.session.get("requests");
      const matches = Object.entries(requests).filter(([, r]) => now() - r.time < 15000 &&
        (r.urls.includes(download.url) || r.urls.includes(download.finalUrl)));
      if (matches.length !== 1 || !matches[0][1].get) return false;
      delete requests[matches[0][0]];
      await chrome.storage.session.set({requests});
      return true;
    });
    requestWrites = match.catch(() => {});
    if (!await match) return false;
    const {handoffs = {}} = await chrome.storage.local.get("handoffs");
    if (Object.values(handoffs).some(h => h.downloadId === download.id)) return false;
    const h = {id: uuid(), url: download.finalUrl || download.url, downloadId: download.id,
      name: (download.filename || "").split(/[\\/]/).pop() || "Browser download", created: now(), stage: "pausing"};
    await mutate(all => { all[h.id] = h; });
    await exclusive(h.id, async () => {
      try { await chrome.downloads.pause(download.id); await prepare(h); }
      catch (error) { await returnToBrowser(h, message(error)); }
    });
    return true;
  }
  async function manual(url) {
    if (!publicURL(url)) throw new Error("Choose a public HTTP/HTTPS link.");
    const h = {id: uuid(), url, downloadId: null, name: new URL(url).pathname.split("/").pop() || "Link download", created: now(), stage: "preparing"};
    await mutate(all => { all[h.id] = h; });
    await exclusive(h.id, () => prepare(h)); return get(h.id);
  }
  // Resume/abort interrupted preparations while the browser still owns the
  // transfer. Commit only with cancellation evidence; missing history stays pending.
  async function reconcileOne(h) {
    if (h.stage === "browser" || h.stage === "manual_failed" || h.stage === "retrying") return;
    if (h.stage === "returning" || (h.downloadId != null && ["pausing", "preparing"].includes(h.stage))) {
      await returnToBrowser(h, h.error || "Interrupted handoff returned to the browser."); return;
    }
    try {
      const reply = await native("lookup", {request_id: h.id});
      if (h.stage === "accepted") {
        if (reply.found) await patch(h.id, {status: reply.status, error: reply.transfer_error || ""});
        return;
      }
      if (h.downloadId == null && !reply.found) { await prepare(h); return; }
      if (h.browserCancelled || h.downloadId == null || cancelled(await item(h.downloadId))) {
        if (reply.found && reply.handoff === "committed") {
          await patch(h.id, {stage: "accepted", browserCancelled: true, jobId: reply.job_id, status: reply.status, error: reply.transfer_error || ""});
        } else if (reply.found && reply.handoff === "prepared") await accept(h);
        else await patch(h.id, {stage: "pending", error: "Blitz has not confirmed this cancelled download. Check the bridge and retry connection."});
      } else {
        const current = await item(h.downloadId);
        if (current) await returnToBrowser(h, "The browser retained this download.");
        else await patch(h.id, {stage: "pending", error: "Browser history is missing; ownership cannot be confirmed."});
      }
    } catch (error) { await patch(h.id, {error: message(error)}); }
  }
  async function reconcile() {
    const {handoffs = {}} = await chrome.storage.local.get("handoffs");
    await Promise.all(Object.values(handoffs).map(h => exclusive(h.id, () => reconcileOne(h))));
  }
  async function retryBrowser(id) {
    return exclusive(id, async () => {
      const h = await get(id);
      if (!h || h.stage !== "accepted" || !["failed", "needs_attention", "canceled"].includes(h.status)) throw new Error("Only failed Blitz transfers can be retried in the browser.");
      // Refresh status to avoid duplicating a job retried from the terminal.
      const r = await native("lookup", {request_id: h.id});
      if (!r.found || !["failed", "needs_attention", "canceled"].includes(r.status)) throw new Error("This Blitz job is no longer failed.");
      await patch(id, {stage: "retrying", status: "browser", error: ""});
      try {
        // byExtensionId excludes this download before onCreated can capture it.
        const browserId = await chrome.downloads.download({url: h.url});
        await patch(id, {stage: "browser", retryDownloadId: browserId, status: "browser"});
      } catch (error) { await patch(id, {stage: "accepted", status: r.status, error: message(error)}); throw error; }
    });
  }
  const capture = download => exclusive(`browser:${download.id}`, () => captureDownload(download));
  return {capture, manual, observeRequest, reconcile, retryBrowser, ping: () => native("ping"),
    async state() { await writes; const {enabled = true, handoffs = {}} = await chrome.storage.local.get(["enabled", "handoffs"]);
      return {enabled, handoffs: Object.values(handoffs).sort((a, b) => b.created - a.created)}; },
    async setEnabled(enabled) { await chrome.storage.local.set({enabled: !!enabled}); }};
}
