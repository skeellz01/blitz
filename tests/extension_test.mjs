import test from 'node:test';
import assert from 'node:assert/strict';
import {createController} from '../browser-extension/handoff.js';

const deferred = () => { let resolve, reject; const promise = new Promise((a,b) => {resolve=a;reject=b;}); return {promise,resolve,reject}; };
// Model browser state and native ownership separately so races can change one
// side without pretending that a successful API callback proves the other side changed.
function fixture(options = {}) {
  const local = {}, session = {}, downloads = new Map(), jobs = new Map(), calls = [];
  let serial = 0;
  const storage = data => ({
    async get(keys) { const result = {}; for (const key of Array.isArray(keys) ? keys : [keys]) if (key in data) result[key] = structuredClone(data[key]); return result; },
    async set(values) { Object.assign(data, structuredClone(values)); }
  });
  const chrome = {storage: {local: storage(local),session: storage(session)},
    runtime: {async sendNativeMessage(host, req) {
      calls.push(req.op); assert.equal(host, 'com.blitz.downloads');
      if (options.native) { const custom = await options.native(req, jobs); if (custom) return custom; }
      let j = jobs.get(req.request_id);
      if (req.op === 'prepare') {
        if (!j) { j={job_id:String(jobs.size+1), handoff:'prepared',status:'queued'}; jobs.set(req.request_id,j); }
      } else if (req.op === 'commit' && j?.handoff === 'prepared') {j.handoff='committed';j.status='ongoing';}
      else if (req.op === 'abort' && j?.handoff === 'prepared') j.handoff='aborted';
      return {version:1,ok:true,found:!!j,...j};
    }},
    downloads: {
      async search({id}) {return downloads.has(id) ? [structuredClone(downloads.get(id))] : [];},
      async pause(id) {calls.push('pause');if (options.pauseError) throw Error('Cannot pause');downloads.get(id).paused=true;},
      async resume(id) {calls.push('resume');downloads.get(id).paused=false;},
      async cancel(id) {calls.push('cancel'); if (options.cancelError) throw Error('Cannot cancel');
        Object.assign(downloads.get(id), options.completeRace ? {state:'complete'} : {state:'interrupted',error:'USER_CANCELED'});},
      async download({url}) {calls.push('browser-retry');const id=++serial+100;
        downloads.set(id,{id,url,finalUrl:url,state:'in_progress',danger:'safe',byExtensionId:'blitz'});return id;}
    }};
  let counter=0;
  const controller = createController(chrome,{now:()=>100000,uuid:()=>`request-${++counter}`,timeoutMs:options.timeoutMs||100});
  const add = (overrides = {}) => {
    const item={id:++serial,url:'https://example.test/file.zip',finalUrl:'https://example.test/file.zip',filename:'/Downloads/file.zip',state:'in_progress',danger:'safe',paused:false,...overrides};
    downloads.set(item.id,item);return structuredClone(item);
  };
  const observe = (item, method='GET', requestId='network-1') => controller.observeRequest({requestId,url:item.url,method,tabId:1,incognito:false});
  return {controller,local,session,downloads,jobs,calls,add,observe,chrome};
}
const last = f => Object.values(f.local.handoffs || {}).at(-1);

test('GET handoff prepares, confirms browser cancellation, then commits exactly once', async () => {
  const f=fixture(), item=f.add();await f.observe(item);assert.equal(await f.controller.capture(item),true);
  assert.deepEqual(f.calls,['pause','prepare','cancel','commit']);assert.equal(last(f).stage,'accepted');assert.equal(f.jobs.size,1);
  await f.controller.reconcile();await f.controller.capture(item);assert.equal(f.jobs.size,1);
});
test('all capture exclusions leave the browser unchanged',async () => {
  for (const override of [{url:'blob:https://example.test/123'},{incognito:true},{byExtensionId:'other'},{danger:'dangerous'},{danger:'accepted'},{paused:true},{state:'complete'}]) {
    const f=fixture(), item=f.add(override);await f.observe(item);assert.equal(await f.controller.capture(item),false);assert.deepEqual(f.calls,[]);
  }
  for (const method of ['POST','HEAD']) {const f=fixture(),i=f.add();await f.observe(i,method);assert.equal(await f.controller.capture(i),false);}
  const f=fixture(),i=f.add();assert.equal(await f.controller.capture(i),false);
});
test('disabled capture, ambiguous requests, and credentials stay in browser',async () => {
  let f=fixture(),i=f.add();await f.observe(i);await f.controller.setEnabled(false);assert.equal(await f.controller.capture(i),false);
  f=fixture();i=f.add();await f.observe(i,'GET','a');await f.observe(i,'GET','b');assert.equal(await f.controller.capture(i),false);
  f=fixture();i=f.add({url:'https://user:password@example.test/file'});await f.observe(i);assert.equal(await f.controller.capture(i),false);
});
test('redirect chain remembers a non-GET original method',async () => {
  const f=fixture(),i=f.add();await f.observe(i,'POST','redirect');
  await f.controller.observeRequest({requestId:'redirect',url:i.finalUrl,method:'GET',tabId:1});
  assert.equal(await f.controller.capture(i),false);
});
test('preparation failure resumes browser without cancelling it',async () => {
  const f=fixture({native:req=>req.op==='prepare'?{version:1,ok:false,error:'401 login required'}:null}),i=f.add();await f.observe(i);await f.controller.capture(i);
  assert(f.calls.includes('resume'));assert(!f.calls.includes('cancel'));assert.equal(last(f).stage,'browser');
});
test('pause failure cannot take ownership',async () => {
  const f=fixture({pauseError:true}),i=f.add();await f.observe(i);await f.controller.capture(i);
  assert(!f.calls.includes('prepare'));assert(!f.calls.includes('cancel'));
});
test('browser completion race aborts held job and never commits',async () => {
  const f=fixture({completeRace:true}),i=f.add();await f.observe(i);await f.controller.capture(i);
  assert(!f.calls.includes('commit'));assert.equal([...f.jobs.values()][0].handoff,'aborted');
});
test('cancellation rejection resumes browser and aborts held job',async () => {
  const f=fixture({cancelError:true}),i=f.add();await f.observe(i);await f.controller.capture(i);
  assert(f.calls.includes('resume'));assert(!f.calls.includes('commit'));assert.equal(last(f).stage,'browser');
});
test('timeout resumes browser; late preparation is aborted',async () => {
  const d=deferred();const f=fixture({timeoutMs:10,native:async req=>{if(req.op==='prepare')await d.promise;}}),i=f.add();
  await f.observe(i);await f.controller.capture(i);assert(f.calls.includes('resume'));assert(!f.calls.includes('cancel'));
  d.resolve();await new Promise(r=>setTimeout(r,20));assert.equal([...f.jobs.values()][0].handoff,'aborted');
});
test('lost commit acknowledgement is reconciled without restarting browser',async () => {
  let fail=true;
  const f=fixture({native:(req,jobs)=>{if(req.op==='commit'&&fail){fail=false;jobs.get(req.request_id).handoff='committed';throw Error('port closed');}}}),i=f.add();
  await f.observe(i);await f.controller.capture(i);assert.equal(last(f).stage,'pending');assert(!f.calls.includes('resume'));
  await f.controller.reconcile();assert.equal(last(f).stage,'accepted');assert.equal(f.jobs.size,1);
});
test('worker restart after cancelled browser download commits held job',async () => {
  const f=fixture();const i=f.add({state:'interrupted',error:'USER_CANCELED'});
  f.local.handoffs={saved:{id:'saved',url:i.url,downloadId:i.id,created:1,stage:'cancelling'}};
  f.jobs.set('saved',{handoff:'prepared',job_id:'42',status:'queued'});
  await f.controller.reconcile();assert.equal(f.local.handoffs.saved.stage,'accepted');assert.equal(f.local.handoffs.saved.jobId,'42');
});
test('worker restart during preparation resumes and aborts, with no commit',async () => {
  const f=fixture(),i=f.add({paused:true});
  f.local.handoffs={saved:{id:'saved',url:i.url,downloadId:i.id,created:1,stage:'preparing'}};
  f.jobs.set('saved',{handoff:'prepared',job_id:'42',status:'queued'});
  await f.controller.reconcile();assert(f.calls.includes('resume'));assert(!f.calls.includes('commit'));assert.equal(f.jobs.get('saved').handoff,'aborted');
});
test('unknown ownership remains pending and never recreates a cancelled job',async () => {
  const f=fixture();f.local.handoffs={saved:{id:'saved',url:'https://example.test/a',downloadId:1,browserCancelled:true,created:1,stage:'pending'}};
  await f.controller.reconcile();assert.equal(f.local.handoffs.saved.stage,'pending');assert.equal(f.jobs.size,0);
});
test('manual submission prepares and commits without browser interception',async () => {
  const f=fixture();await f.controller.manual('https://example.test/direct.zip');assert.deepEqual(f.calls,['prepare','commit']);assert.equal(last(f).stage,'accepted');
});
test('explicit browser retry is excluded from recapture and refreshes Blitz status',async () => {
  const f=fixture();await f.controller.manual('https://example.test/direct.zip');const h=last(f);f.jobs.get(h.id).status='failed';
  await f.controller.reconcile();await f.controller.retryBrowser(h.id);assert.equal(last(f).stage,'browser');
  const i=[...f.downloads.values()][0];await f.observe(i);assert.equal(await f.controller.capture(i),false);
});
test('concurrent downloads and duplicate events keep independent journals',async () => {
  const f=fixture(),a=f.add(),b=f.add({url:'https://example.test/b',finalUrl:'https://example.test/b'});
  await Promise.all([f.observe(a,'GET','a'),f.observe(b,'GET','b')]);
  await Promise.all([f.controller.capture(a),f.controller.capture(a),f.controller.capture(b)]);
  assert.equal(f.jobs.size,2);assert.equal(Object.keys(f.local.handoffs).length,2);assert(Object.values(f.local.handoffs).every(h=>h.stage==='accepted'));
});
