// Deterministic Chromium UI test. The companion browser_smoke test uses a real native host.
import assert from "node:assert/strict";
import {fileURLToPath} from "node:url";
const {chromium} = await import(process.env.BLITZ_PLAYWRIGHT_MODULE || "playwright");
const browser = await chromium.launch({executablePath:process.env.BLITZ_CHROMIUM_EXECUTABLE});
try {
  const page = await browser.newPage({viewport:{width:380,height:600}});
  page.setDefaultTimeout(6000);
  await page.route("https://popup.test/*", async route => {
    const name = new URL(route.request().url()).pathname.slice(1);
    if (!["popup.html","popup.js","popup.css","handoff.js","blitz-32.png","blitz-64.png"].includes(name)) return route.abort();
    await route.fulfill({path:fileURLToPath(new URL("../browser-extension/"+name,import.meta.url))});
  });
  await page.addInitScript(() => {
    let ms = 0, status = "ongoing", disconnected;
    const event = {addListener() {}};
    window.commands = [];
    window.chrome = {
      storage:{onChanged:event}, action:{setBadgeText() {}},
      runtime:{
        async sendMessage() {return {ok:true,value:{enabled:true,handoffs:[]}};},
        connectNative() {
          let receive;
          return {
            onDisconnect:{addListener(fn) {disconnected = fn;}},
            onMessage:{addListener(fn) {receive = fn;}},
            disconnect() {},
            postMessage({op}) {
              if (op !== "browser_queue") {
                window.commands.push(op);
                status = {browser_pause:"paused",browser_resume:"ongoing",browser_cancel:"canceled"}[op];
                return setTimeout(() => receive({ok:true}),250);
              }
              ms += 1000;
              const jobs = [{id:"1",name:"Studio Sessions.zip",status,total:"1073741824",saved:"671088640"},
                {id:"2",name:"Blitz Desktop.dmg",status:"ongoing",total:"314572800",saved:"0"},
                {id:"3",name:"Sample Library.zip",status:"paused",total:"536870912",saved:"268435456"}];
              const samples = jobs.filter(j => j.status === "ongoing").map(j => ({
                id:j.id,attempt:"1",ms,received:ms*(j.id==="1"?19000:7000),
                live:j.id==="1"?671088640:104857600,phase:"Downloading"
              }));
              setTimeout(() => receive({ok:true,jobs,samples,count:"3",desktopUpdate:"v1.2.1"}),20);
            }
          };
        }
      }
    };
    window.dropConnection = () => disconnected();
  });
  await page.goto("https://popup.test/popup.html");
  assert.equal(await page.locator(".logo").evaluate(img => img.naturalWidth),64);
  await page.getByText("24.8 MB/s").waitFor();
  await page.getByText("Blitz v1.2.1 available.", {exact:false}).waitFor();
  await page.locator("body").screenshot({path:"build/blitz-active-preview.png"});
  const row = page.locator("#jobs li").first();
  await row.getByTitle("Pause").click();
  await row.getByText("Pausing…").waitFor();
  await row.getByTitle("Resume").click();
  await row.getByText("Resuming…").waitFor();
  await row.getByTitle("Cancel download").click();
  await row.getByText("Keep").click();
  await row.getByTitle("Cancel download").click();
  await row.getByRole("button",{name:"Cancel download",exact:true}).click();
  await row.getByText("Canceled",{exact:true}).waitFor();
  assert.deepEqual(await page.evaluate(() => window.commands),["browser_pause","browser_resume","browser_cancel"]);
  await page.evaluate(() => window.dropConnection());
  assert.equal(await page.locator("#jobs li").count(),0);
  await page.getByText("● Blitz connected").waitFor();
  console.log("Popup controls and reconnect passed");
} finally { await browser.close(); }
