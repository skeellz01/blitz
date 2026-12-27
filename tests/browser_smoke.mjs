// Optional real Chromium smoke check. Installs only into a temporary profile.
// BLITZ_PLAYWRIGHT_MODULE may identify playwright/index.mjs; BLITZ_CHROMIUM_EXECUTABLE
// may identify an installed Chromium/Chrome for Testing binary.
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import {createServer} from 'node:http';
import {mkdtemp, mkdir, writeFile, readFile, rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import path from 'node:path';
import {pathToFileURL, fileURLToPath} from 'node:url';
import {execFile} from 'node:child_process';
import {promisify} from 'node:util';
const execute = promisify(execFile);
const moduleName = process.env.BLITZ_PLAYWRIGHT_MODULE || 'playwright';
const {chromium} = await import(path.isAbsolute(moduleName) ? pathToFileURL(moduleName).href : moduleName);
const windows = process.platform === 'win32';
if (windows && process.env.GITHUB_ACTIONS !== 'true') {
  throw new Error('Run the Windows smoke test on a disposable GitHub Actions runner.');
}
const root = await mkdtemp(path.join(windows ? tmpdir() : '/tmp', 'bz-'));
console.log(`Isolated profile root: ${root}`);
const source = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const blitz = path.resolve(process.argv[2] || 'build/blitz'), host = path.resolve(process.argv[3] || 'build/blitz-native-host');
const extensionDirectory = path.resolve(process.argv[4] || path.join(path.dirname(blitz), 'browser-extension'));
const home = path.join(root, 'home'), profile = path.join(root, 'profile'), data = path.join(root, 'data'), downloads = path.join(root, 'downloads');
// A deterministic body permits byte-for-byte verification after the extension
// cancels Chromium's copy and Blitz fetches its own transfer.
const bytes = Buffer.alloc(1024 * 1024, 83);
let context, windowsConfig;
const windowsKeys = [];
const server = createServer((req, res) => {
  if (req.url === '/') {res.writeHead(200, {'Content-Type':'text/html'});res.end('<!doctype html><a href="/browser.zip">Download fixture</a>');return;}
  const match = /^bytes=(\d+)-(\d*)$/.exec(req.headers.range || '');
  const start = match ? Number(match[1]) : 0, end = match?.[2] ? Number(match[2]) : bytes.length - 1;
  const headers = {'Content-Type':'application/zip', 'Content-Disposition':'attachment; filename="browser.zip"', 'Content-Length':end-start+1, 'Accept-Ranges':'bytes', 'ETag':'"smoke-1"'};
  if (match) headers['Content-Range'] = `bytes ${start}-${end}/${bytes.length}`;
  res.writeHead(match ? 206 : 200, headers);
  if (match) {res.end(bytes.subarray(start,end+1));return;}
  let offset = 0;
  const timer = setInterval(() => {if (offset >= bytes.length) {clearInterval(timer);res.end();return;}res.write(bytes.subarray(offset,offset+8192));offset += 8192;}, 20);
  res.on('close', () => clearInterval(timer));
});
await new Promise(resolve => server.listen(0,'127.0.0.1',resolve));
const sleep = ms => new Promise(resolve => setTimeout(resolve,ms));
try {
  await mkdir(home,{recursive:true});
  await mkdir(data,{recursive:true});
  await writeFile(path.join(data,'update-preference'),'off');
  context = await chromium.launchPersistentContext(profile, {headless:true, channel:'chromium',
    executablePath:process.env.BLITZ_CHROMIUM_EXECUTABLE,
    env:{...process.env,HOME:home,XDG_DATA_HOME:path.join(home,'.local/share'),XDG_CONFIG_HOME:path.join(home,'.config')},
    args:[`--disable-extensions-except=${extensionDirectory}`,`--load-extension=${extensionDirectory}`]});
  console.log("Chromium launched in isolated profile.");
  const worker = context.serviceWorkers()[0] || await context.waitForEvent('serviceworker', {timeout:30000});
  const id = new URL(worker.url()).host, origin = `chrome-extension://${id}/`;
  const extensionManifest = JSON.parse(await readFile(path.join(extensionDirectory, 'manifest.json'), 'utf8'));
  const expectedId = createHash('sha256').update(Buffer.from(extensionManifest.key, 'base64')).digest('hex').slice(0, 32).replace(/[0-9a-f]/g, digit => String.fromCharCode(97 + parseInt(digit, 16)));
  assert.equal(id, expectedId, 'Bundled extension must keep the ID derived from its public key');
  const config = {version:1,blitz_executable:blitz,data_directory:data,downloads_directory:downloads,allowed_origins:[origin]};
  const manifest = {name:'com.blitz.downloads',description:'Isolated Blitz smoke test',path:host,type:'stdio',allowed_origins:[origin]};
  if (windows) {
    const defaultData = path.join(process.env.LOCALAPPDATA, 'Blitz');
    await mkdir(defaultData, {recursive:true});
    const configPath = path.join(defaultData, 'browser-bridge.json');
    await writeFile(configPath, JSON.stringify(config), {flag:'wx'});
    windowsConfig = configPath;
    const manifestPath = path.join(root, 'com.blitz.downloads.json');
    await writeFile(manifestPath, JSON.stringify(manifest));
    for (const product of ['Google/Chrome', 'Google/ChromeForTesting', 'Chromium']) {
      const key = ['HKCU', 'Software', ...product.split('/'), 'NativeMessagingHosts', manifest.name].join(String.fromCharCode(92));
      const exists = await execute('reg.exe', ['query', key]).then(() => true, error => {
        if (error.code === 1) return false;
        throw error;
      });
      assert(!exists, 'A native host registration already exists in the runner account.');
      await execute('reg.exe', ['add', key, '/ve', '/t', 'REG_SZ', '/d', manifestPath, '/f']);
      windowsKeys.push(key);
    }
  } else {
    const defaultData = process.platform === 'darwin' ? path.join(home,'Library/Application Support/Blitz') : path.join(home,'.local/share/blitz');
    await mkdir(defaultData,{recursive:true});
    await writeFile(path.join(defaultData,'browser-bridge.json'),JSON.stringify(config));
    const roots = [profile, ...[
      'Library/Application Support/Google/ChromeForTesting',
      'Library/Application Support/Google/Chrome',
      'Library/Application Support/Chromium',
      '.config/google-chrome-for-testing', '.config/google-chrome', '.config/chromium'
    ].map(dir => path.join(home,dir))];
    for (const base of roots) {
      const dir = path.join(base,'NativeMessagingHosts');
      await mkdir(dir,{recursive:true});
      await writeFile(path.join(dir,'com.blitz.downloads.json'),JSON.stringify(manifest));
    }
  }
  // Use an extension page for runtime APIs, independent of worker suspension.
  const setup = await context.newPage();
  await setup.goto(origin + 'setup.html');
  assert.equal(await setup.locator('.logo').evaluate(img => img.naturalWidth),128);
  for (const [size, file] of Object.entries(extensionManifest.icons)) {
    const png = await readFile(path.join(extensionDirectory, file));
    assert.equal(png.readUInt32BE(16),Number(size));
    assert.equal(png.readUInt32BE(20),Number(size));
    assert.equal(extensionManifest.action.default_icon[size],file);
  }
  const ping = await setup.evaluate(() => chrome.runtime.sendNativeMessage('com.blitz.downloads',{version:1,op:'ping'}));
  assert.equal(ping.ok,true,JSON.stringify(ping)); console.log('Native host connected.');
  const page = await context.newPage();await page.goto(`http://127.0.0.1:${server.address().port}/`);
  await page.getByRole('link',{name:'Download fixture'}).click();
  let state;
  for (let count=0;count<120;count++) {
    state = await setup.evaluate(() => chrome.storage.local.get('handoffs'));
    if (Object.values(state.handoffs||{}).some(h=>h.stage==='accepted')) break;
    await sleep(100);
  }
  const h = Object.values(state.handoffs||{}).find(h=>h.stage==='accepted');
  assert(h,`Browser did not hand off: ${JSON.stringify(state)}`);
  console.log('Browser capture accepted by Blitz.');
  const popup = await context.newPage();await popup.setViewportSize({width:380,height:480});await popup.goto(`chrome-extension://${id}/popup.html`);
  await popup.getByText('● Blitz connected').waitFor({timeout:15000}); console.log('Popup connected.');
  for (let count=0;count<100;count++) {
    await popup.evaluate(() => chrome.runtime.sendMessage({op:'reconcile'}));
    state = await setup.evaluate(() => chrome.storage.local.get('handoffs'));
    if (state.handoffs[h.id].status==='completed')break;
    await sleep(100);
  }
  assert.equal(state.handoffs[h.id].status,'completed',JSON.stringify(state));
  assert.deepEqual(await readFile(path.join(downloads,'browser.zip')),bytes);
  await mkdir(path.join(source, 'build'), {recursive:true});
  await popup.getByRole('button',{name:'Completed',exact:true}).click();
  await popup.locator('#jobs b').filter({hasText:'browser.zip'}).waitFor({timeout:5000});
  await popup.screenshot({path:path.join(source,'build/blitz-extension-popup.png')});
  console.log(`Real Chromium smoke passed: extension ${id}; native handoff and downloaded bytes verified.`);
} finally {
  console.log('Closing isolated browser and stopping test service.');
  // Start browser shutdown first. Driver cleanup must not depend on DevTools
  // observing a download cancelled through the extension API.
  const closing = context ? context.close({reason:'Blitz smoke test complete'}) : Promise.resolve();
  try {await execute(blitz,['--stop-service','--data-dir',data],{timeout:90000});} catch {}
  await closing;
  server.closeAllConnections();
  await new Promise(resolve=>server.close(resolve));
  for (const key of windowsKeys) await execute('reg.exe', ['delete', key, '/f']);
  if (windowsConfig) await rm(windowsConfig, {force:true});
  await rm(root,{recursive:true,force:true});
}
