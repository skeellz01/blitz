const $ = id => document.getElementById(id);
const send = async (op, fields = {}) => {
  const reply = await chrome.runtime.sendMessage({op, ...fields});
  if (!reply?.ok) throw new Error(reply?.error || "Blitz extension is unavailable.");
  return reply.value;
};
function showError(error) { $("error").textContent = error.message; $("error").hidden = false; }
// Render persisted worker state instead of maintaining a second handoff model
// in the popup, whose page disappears whenever the browser closes it.
async function render() {
  const state = await send("state"); $("enabled").checked = state.enabled;
  $("recent").replaceChildren(); $("empty").hidden = state.handoffs.length > 0;
  for (const h of state.handoffs.slice(0, 12)) {
    const li = document.createElement("li"), name = document.createElement("span"), status = document.createElement("span");
    // Names and server errors are untrusted strings. textContent keeps them as
    // display text rather than interpreting them as extension-page HTML.
    name.className = "name"; name.textContent = h.name; status.className = "status";
    status.textContent = h.stage === "accepted" ? `Blitz #${h.jobId} · ${h.status}` : h.stage === "pending" ? "Waiting for Blitz confirmation" : h.stage === "browser" ? "Kept in browser" : h.stage === "manual_failed" ? "Could not send link to Blitz" : "Handing over to Blitz…";
    li.append(name, status);
    if (h.error) { const detail = document.createElement("p"); detail.className = "detail"; detail.textContent = h.error; li.append(detail); }
    if (h.stage === "accepted" && ["failed", "needs_attention", "canceled"].includes(h.status)) {
      const retry = document.createElement("button"); retry.textContent = "Retry in browser";
      retry.addEventListener("click", async () => { retry.disabled = true; try { await send("retry", {id: h.id}); await render(); } catch (error) { showError(error); retry.disabled = false; } }); li.append(retry);
    }
    $("recent").append(li);
  }
}
// A healthy transport alone does not resolve uncertain ownership. Reconcile
// the journal before showing the latest job status and clearing the error badge.
async function connect() {
  $("connect").disabled = true; $("error").hidden = true;
  try { await send("ping"); $("connection").textContent = "● Blitz connected"; await send("reconcile"); await render(); await chrome.action.setBadgeText({text: ""}); }
  catch (error) { $("connection").textContent = "Blitz is unavailable"; showError(error); }
  finally { $("connect").disabled = false; }
}
$("enabled").addEventListener("change", () => send("toggle", {enabled: $("enabled").checked}).catch(showError));
$("connect").addEventListener("click", connect);
chrome.storage.onChanged.addListener((changes, area) => { if (area === "local" && (changes.handoffs || changes.enabled)) render().catch(showError); });
render().catch(showError); connect();
