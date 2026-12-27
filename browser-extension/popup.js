import {HOST} from "./handoff.js";

const $ = id => document.getElementById(id);
const send = async (op, fields = {}) => {
  const reply = await chrome.runtime.sendMessage({op, ...fields});
  if (!reply?.ok) throw new Error(reply?.error || "Blitz extension is unavailable.");
  return reply.value;
};
function showError(error) {
  $("error").textContent = error.message;
  $("error").hidden = false;
}

// Keep handoff recovery separate. Only this profile's journal has retry tokens.
async function journal() {
  const state = await send("state");
  $("enabled").checked = state.enabled;
  $("enabled").disabled = false;
  const items = [];
  for (const h of state.handoffs) {
    const retryable = h.stage === "accepted" && ["failed", "needs_attention", "canceled"].includes(h.status);
    if (h.stage === "accepted" && !retryable) continue;
    const li = document.createElement("li");
    const status = {pending:"Waiting for Blitz confirmation", browser:"Kept in browser",
      manual_failed:"Could not send link to Blitz", accepted:h.status}[h.stage] || "Handing over to Blitz…";
    li.textContent = [h.name, status, h.error].filter(Boolean).join(" · ");
    if (retryable) {
      const button = document.createElement("button");
      button.textContent = "Retry in browser";
      button.onclick = async () => {
        button.disabled = true;
        try { await send("retry", {id:h.id}); }
        catch (error) { showError(error); button.disabled = false; }
      };
      li.append(button);
    }
    items.push(li);
  }
  $("handoffs").replaceChildren(...items);
  $("journal").hidden = !items.length;
}
function reconcile() {
  send("reconcile").then(() => chrome.action.setBadgeText({text:""})).catch(showError);
}
$("enabled").onchange = () => send("toggle", {enabled:$("enabled").checked})
  .catch(error => { showError(error); journal().catch(showError); });
chrome.storage.onChanged.addListener((changes, area) => {
  if (area === "local" && (changes.handoffs || changes.enabled)) journal().catch(showError);
});
journal().catch(showError);

function bytes(n) {
  const i = Math.min(5, Math.floor(Math.log(Math.max(1,n)) / Math.log(1024)));
  return (n / 1024 ** i).toFixed(i ? 1 : 0) + " " + ["B","KB","MB","GB","TB","PB"][i];
}
function eta(seconds) {
  const n = Math.ceil(seconds);
  return n >= 3600 ? Math.floor(n/3600)+"h "+Math.floor(n%3600/60)+"m" :
    n >= 60 ? Math.floor(n/60)+"m "+n%60+"s" : n+"s";
}
// Use network bytes, excluding checkpoints recovered on resume.
const history = new Map();
function speed(sample) {
  const key = sample.id + "/" + sample.attempt;
  const points = history.get(key) || [];
  const ms = Number(sample.ms), received = Number(sample.received);
  if (ms <= points.at(-1)?.ms || received < points.at(-1)?.received) points.length = 0;
  points.push({ms, received});
  while (points.length > 1 && points[0].ms < ms - 3100) points.shift();
  history.set(key, points);
  return points.length < 2 ? null : (received-points[0].received)*1000/(ms-points[0].ms);
}

let view = "active", offset = 0, confirming = null, pending = null;
const rows = new Map();
function updateRow(row, job, sample) {
  const find = selector => row.querySelector(selector);
  const toggle = find(".toggle"), cancel = find(".cancel"), bar = find("progress");
  const paused = job.status === "paused", done = job.status === "completed";
  const busy = (pending?.id === job.id && pending.label) ||
    (sample?.canceling && "Canceling…") || (sample?.pausing && "Pausing…");
  const manageable = ["queued","paused","ongoing"].includes(job.status) && sample?.phase !== "Publishing";
  const total = Number(job.total), live = Math.max(0,Number(sample?.live ?? job.saved));
  const percent = total > 0 ? Math.min(100,100*live/total) : null;
  const rate = sample?.rate;
  row.classList.toggle("paused",paused);
  find("b").textContent = find("b").title = job.name;
  bar.hidden = done || percent === null;
  bar.value = percent ?? 0;
  bar.setAttribute("aria-label",job.name);
  find(".size").textContent = done ? bytes(total > 0 ? total : live) :
    percent === null ? bytes(live) : Math.floor(percent)+"% · "+bytes(live)+" / "+bytes(total);
  const status = {queued:"Queued", paused:"Paused", completed:"Completed", failed:"Failed",
    needs_attention:"Needs attention", canceled:"Canceled", ongoing:"Starting…"}[job.status];
  const moving = sample?.phase === "Downloading" && rate != null;
  find(".rate").textContent = busy || (moving ? bytes(rate)+"/s"+
    (rate > 0 && total > live ? " · "+eta((total-live)/rate) : "") : sample?.phase || status);
  if (confirming === job.id && (!manageable || busy)) confirming = null;
  find(".confirm").hidden = confirming !== job.id;
  find(".controls").hidden = !manageable || confirming === job.id;
  toggle.disabled = cancel.disabled = !!busy || !!pending;
  toggle.textContent = paused ? "▶" : "Ⅱ";
  toggle.title = paused ? "Resume" : "Pause";
  toggle.setAttribute("aria-label",toggle.title+" "+job.name);
  cancel.setAttribute("aria-label","Cancel "+job.name);
  toggle.onclick = () => control(job.id,paused ? "resume" : "pause");
  cancel.onclick = () => { confirming = job.id; render(); find(".keep").focus(); };
  find(".keep").onclick = () => { confirming = null; render(); cancel.focus(); };
  find(".stop").onclick = () => control(job.id,"cancel");
}

let snapshot;
function render() {
  if (!snapshot) return;
  const {jobs, samples, count} = snapshot;
  $("running").textContent = samples.length;
  $("speed").textContent = samples.length && samples.every(s => s.rate == null) ? "—" :
    bytes(samples.reduce((sum,s) => sum + (s.rate || 0),0))+"/s";
  // Patch existing nodes so a refresh cannot steal keyboard focus or clicks.
  for (const [id,row] of rows) if (!jobs.some(j => j.id === id)) {
    row.remove(); rows.delete(id);
    if (confirming === id) confirming = null;
  }
  jobs.forEach((job,index) => {
    const row = rows.get(job.id) || $("row").content.firstElementChild.cloneNode(true);
    rows.set(job.id,row);
    updateRow(row,job,samples.find(s => s.id === job.id));
    const current = $("jobs").children[index];
    if (row !== current) $("jobs").insertBefore(row,current || null);
  });
  $("empty").hidden = jobs.length > 0;
  $("empty").textContent = {active:"No active downloads", completed:"No completed downloads", all:"No downloads yet"}[view];
  $("pages").hidden = Number(count) <= 30;
  $("range").textContent = (offset+1)+"–"+(offset+jobs.length)+" of "+count;
  $("prev").disabled = offset === 0;
  $("next").disabled = offset+jobs.length >= Number(count);
}

// One port pins the native host to the same configured queue until disconnect.
// Its replies are ordered. Never replay a mutation after a transport failure.
let port, timer, inFlight, deadline;
function disconnect(message) {
  clearTimeout(timer); clearTimeout(deadline);
  port?.disconnect(); port = inFlight = pending = snapshot = confirming = null;
  rows.clear(); history.clear(); $("jobs").replaceChildren();
  $("update").hidden = true;
  $("connection").className = "";
  $("connection").textContent = "Reconnecting…";
  $("running").textContent = $("speed").textContent = "—";
  $("empty").hidden = false; $("empty").textContent = "Waiting for Blitz";
  $("pages").hidden = true;
  showError(new Error(message));
  timer = setTimeout(refresh,3000);
}
function refresh() {
  clearTimeout(timer);
  if (inFlight) return;
  try {
    if (!port) {
      const connection = port = chrome.runtime.connectNative(HOST);
      connection.onDisconnect.addListener(() => {
        const error = chrome.runtime.lastError;
        if (port === connection) disconnect(error?.message || "Blitz disconnected.");
      });
      connection.onMessage.addListener(reply => { if (port === connection) receive(reply); });
    }
    inFlight = pending && !pending.sent ? {op:"browser_"+pending.action,job_id:pending.id} :
      {op:"browser_queue",view,offset:String(offset)};
    if (pending) pending.sent = true;
    port.postMessage({version:1,...inFlight});
    deadline = setTimeout(() => disconnect("Blitz did not respond."),10000);
  } catch (error) { disconnect(error.message); }
}
function receive(reply) {
  clearTimeout(deadline);
  const request = inFlight;
  inFlight = null;
  if (request.op !== "browser_queue") {
    if (!reply.ok) showError(new Error(reply.error));
    else if (pending.action === "cancel") reconcile();
    refresh(); return;
  }
  if (!reply.ok || !Array.isArray(reply.jobs)) {
    disconnect((reply.error || "Queue unavailable.")+" Check that Blitz and its service are up to date.");
    return;
  }
  if (pending && !pending.sent) return refresh();
  pending = null;
  if (request.view !== view || Number(request.offset) !== offset) return refresh();
  if (offset && !reply.jobs.length) { offset = 0; return refresh(); }
  if (!$("connection").className) {
    $("connection").className = "online";
    $("connection").textContent = "● Blitz connected";
    $("error").hidden = true; reconcile();
  }
  for (const key of history.keys())
    if (!reply.samples.some(s => s.id+"/"+s.attempt === key)) history.delete(key);
  for (const s of reply.samples) s.rate = speed(s);
  $("update").hidden = !reply.desktopUpdate;
  if (reply.desktopUpdate) $("update").textContent =
    `Blitz ${reply.desktopUpdate} available. Press u in the desktop app to review.`;
  snapshot = reply; render();
  timer = setTimeout(refresh,1000);
}
function control(id,action) {
  if (pending || !port) return;
  $("error").hidden = true;
  confirming = null;
  pending = {id,action,label:{pause:"Pausing…",resume:"Resuming…",cancel:"Canceling…"}[action]};
  render(); refresh();
}
function select(filter,start) {
  view = filter; offset = start; confirming = snapshot = null;
  rows.clear(); $("jobs").replaceChildren(); $("pages").hidden = true;
  $("empty").hidden = false; $("empty").textContent = "Loading…";
  document.querySelector(".list").scrollTop = 0;
  for (const tab of document.querySelectorAll("nav button")) tab.setAttribute("aria-pressed",tab.value === view);
  refresh();
}
for (const tab of document.querySelectorAll("nav button")) tab.onclick = () => select(tab.value,0);
$("prev").onclick = () => select(view,offset-30);
$("next").onclick = () => select(view,offset+30);
$("connect").onclick = () => { if (!pending) { disconnect("Connecting…"); refresh(); } };
refresh();
