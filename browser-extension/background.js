import {createController} from "./handoff.js";
const controller = createController(chrome);
const report = error => chrome.action.setBadgeText({text: "!"}).catch(() => {});
// Register listeners synchronously so a cold service worker cannot miss events.
chrome.webRequest.onBeforeRequest.addListener(details => { controller.observeRequest(details); }, {urls: ["http://*/*", "https://*/*"]});
chrome.downloads.onCreated.addListener(item => { controller.capture(item).catch(report); });
chrome.contextMenus.onClicked.addListener(info => {
  if (info.menuItemId === "blitz-download") controller.manual(info.linkUrl).catch(report);
});
async function setup() {
  await chrome.contextMenus.removeAll();
  chrome.contextMenus.create({id: "blitz-download", title: "Download with Blitz", contexts: ["link"], targetUrlPatterns: ["http://*/*", "https://*/*"]});
  await chrome.alarms.create("blitz-reconcile", {periodInMinutes: 1});
  await controller.reconcile();
}
chrome.runtime.onInstalled.addListener(() => { setup().catch(report); });
chrome.runtime.onStartup.addListener(() => { setup().catch(report); });
chrome.alarms.onAlarm.addListener(alarm => { if (alarm.name === "blitz-reconcile") controller.reconcile().catch(report); });
// The popup sends a small command set to this worker. Web pages cannot use
// this handler to forward arbitrary operations to the native application.
chrome.runtime.onMessage.addListener((request, sender, respond) => {
  if (sender.id !== chrome.runtime.id) return false;
  const tasks = {
    state: () => controller.state(), ping: () => controller.ping(), reconcile: () => controller.reconcile(),
    toggle: () => controller.setEnabled(request.enabled), retry: () => controller.retryBrowser(request.id)
  };
  if (!Object.hasOwn(tasks, request.op)) return false;
  tasks[request.op]().then(value => respond({ok: true, value}), error => respond({ok: false, error: error.message}));
  // Keep the response channel open until the asynchronous command has settled.
  return true;
});
// Reconcile on every worker activation, including unexpected worker termination.
controller.reconcile().catch(report);
