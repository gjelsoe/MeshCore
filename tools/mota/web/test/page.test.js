// End-to-end browser test of mota_push.html with a simulated node behind a fake Web Serial port.
//   node tools/mota/web/test/page.test.js <fixture-dir>
// The fake node speaks the device side of MotaSeederProto.h (COUNT, DESCRIBE, READ ...) after it sees
// `ota folder on`, and answers `ota nudge` like OtaCli.cpp. Checks: the page's download is byte-identical to
// motatool's .mota, every seeder reply is correct, the nudge line is well-formed and confirmed. A second page checks
// what can go wrong around it: packages nobody can install or serve, a new package or key while serving, a node that
// refuses to serve. Make the fixture dir with test/make_fixtures.py.
'use strict';
const path = require('path'), fs = require('fs'), assert = require('assert');
const { chromium } = require('playwright');
const D = process.argv[2], PAGE = 'file://' + path.join(__dirname, '..', 'mota_push.html');

const FAKE_SERIAL = () => {
  const cfg = window.__cfg = { garble: true, loseFirst: true, fetchAt: 3, refuse: false };   // changed by the second page
  const sim = window.__sim = { rx: [], lines: [], replies: [], problems: [], nudges: [], requests: 0 };
  sim.say = (t) => sendText(t);                              // a console line from the node
  let ctrl; const readable = new ReadableStream({ start(c) { ctrl = c; } });
  const send = (bytes) => ctrl.enqueue(Uint8Array.from(bytes));
  const sendText = (t) => send(new TextEncoder().encode(t));
  let text = '', pending = null, buf = [];
  const queue = [];
  function request(op, args, expectLen) {
    return new Promise((resolve) => queue.push({ op, args, expectLen, resolve }));
  }
  function pump() {
    if (pending || !queue.length) return;
    pending = queue.shift(); sim.requests++;
    let x = pending.op; for (const a of pending.args) x ^= a;
    send([0x4d, 0x53, pending.op, ...pending.args, x]);
  }
  setInterval(pump, 5);
  // background seeder traffic like a busy node (answering QUERYs, re-reading the catalogue)
  // Bursts of 4 reads with ~25 ms between them (USB latency + mesh loop); any console byte that lands
  // inside a burst is drained by the firmware's txn(), so the busy window covers the whole burst.
  let busyUntil = 0;
  setInterval(async () => {
    if (!sim.ready || pending || queue.length) return;
    sim.background = (sim.background || 0) + 1;
    busyUntil = performance.now() + 4 * 25 + 30;
    for (let i = 0; i < 4; i++) { await request(1, [], 1); await new Promise((r) => setTimeout(r, 25)); }
  }, 1200);
  function onBytes(bytes) {
    for (const b of bytes) {
      if (pending) {
        buf.push(b);
        if (buf.length >= 2 && (buf[0] !== 0x6d || buf[1] !== 0x73)) {
          // the firmware (MotaSourceSerial::txn) drains/skips these bytes: a console line sent now is lost
          sim.problems.push('console bytes arrived during a seeder request (firmware would drop them): ' + String.fromCharCode(...buf.slice(0, 2)));
          buf = []; continue; }
        const need = 5 + (buf[3] === 0 ? pending.expectLen : 0);
        if (buf.length >= 4 && buf.length === need) {
          let x = 0; for (let i = 0; i < need - 1; i++) x ^= buf[i];
          if (x !== buf[need - 1] || buf[2] !== pending.op) sim.problems.push('bad reply frame op ' + pending.op);
          const p = pending; pending = null; const payload = buf.slice(4, need - 1); buf = [];
          sim.replies.push({ op: p.op, status: p.status, len: payload.length });
          p.resolve({ status: buf[3], payload: Uint8Array.from(payload) });
        }
        continue;
      }
      if (performance.now() < busyUntil) {
        sim.problems.push('console byte arrived during a seeder burst (firmware would drop it): ' + String.fromCharCode(b));
        continue;
      }
      text += String.fromCharCode(b);
      if (b === 10) { const line = text.trim(); text = ''; if (line) onLine(line); }
    }
  }
  const u32 = (v) => [v & 255, (v >> 8) & 255, (v >> 16) & 255, (v >>> 24) & 255];
  async function serveSession() {
    const c = await request(1, [], 1);
    sim.count = c.payload[0];
    const d = (await request(2, [0], 38)).payload;
    const rd = (o) => d[o] | (d[o + 1] << 8) | (d[o + 2] << 16) | (d[o + 3] << 24);
    sim.desc = { mid: Array.from(d.slice(0, 4)), total: rd(14), leavesOff: rd(18), blocks: rd(22), payloadOff: rd(26), payloadSize: rd(30) };
    const chunks = [];
    const get = async (off, len) => { const r = await request(3, [0, ...u32(off), len & 255, len >> 8], len); chunks.push({ off, data: Array.from(r.payload) }); };
    await get(0, 8 + 233);                                        // header + manifest
    await get(sim.desc.leavesOff, Math.min(160, sim.desc.blocks * 8));
    sim.readsBeforeFetch = chunks.length;
    sim.chunks = chunks;
    sim.ready = true;
  }
  async function fetchBlocks(n) {
    for (let b = 0; b < n; b++) {
      const off = sim.desc.payloadOff + b * 1024, len = Math.min(171, sim.desc.payloadSize - b * 1024);
      const r = await request(3, [0, ...u32(off), len & 255, len >> 8], len);
      sim.chunks.push({ off, data: Array.from(r.payload) });
    }
    sim.fetched = true;
  }
  // `ota host <mid>`: the node copies the whole .mota from the page (sequential READs), then serves it itself
  async function hostCopy() {
    const chunks = []; sim.hostState = 'importing';
    for (let off = 0; off < sim.desc.total; off += 512) {
      const len = Math.min(512, sim.desc.total - off);
      const r = await request(3, [0, ...u32(off), len & 255, len >> 8], len);
      chunks.push(...r.payload); sim.hostCopied = off + len;
    }
    sim.hostCopy = chunks; sim.hostState = 'serving';
  }
  function onLine(line) {
    sim.lines.push(line);
    const mid = () => sim.desc.mid.map((b) => b.toString(16).padStart(2, '0')).join('').toUpperCase();
    let h;
    if ((h = /^ota host ([0-9A-F]{8})$/.exec(line))) {
      if (!sim.hostLost) { sim.hostLost = true; return; }          // the first one gets lost: the page must send it again
      sim.hostCmd = h[1];
      sendText(`  -> OK importing mid=${h[1]} (${sim.desc.total} B) from the folder; \`ota host\` shows progress\r\n`);
      setTimeout(hostCopy, 20); return;
    }
    if (line === 'ota host') {
      sim.hostPolls = (sim.hostPolls || 0) + 1;
      sendText(!sim.hostState ? '  -> host: not hosting. `ota host <mid8>` keeps a .mota from the folder\r\n'      // the command was lost
        : sim.hostState === 'serving' ? `  -> host: serving mid=${mid()} (${sim.desc.blocks} blocks)\r\n`
        : `  -> host: importing mid=${mid()} ${sim.hostCopied || 0}/${sim.desc.total} B from the folder — keep it connected\r\n`);
      return;
    }
    if ((h = /^ota host nudge ([0-9A-F]{12})( fetch)?$/.exec(line))) {
      (sim.hostNudges = sim.hostNudges || []).push(h[1]);
      sendText(`  -> OK this node nudges ${h[1]} (${h[2] ? 'fetch' : 'fetch+install'}) up to 5 times, 120s apart, once it is hosting\r\n`);
      return;
    }
    if (line === 'ota folder off') { sim.ready = false; sim.folderOff = (sim.folderOff || 0) + 1;
      if (!cfg.muteOff) sendText('ota folder off\r\n  -> OK folder detached (still serving own fw)\r\n'); return; }
    if (line === 'ota folder on' && cfg.refuse) { sim.refused = (sim.refused || 0) + 1; sendText('ota folder on\r\n  -> Unknown command\r\n'); return; }
    if (line === 'ota folder on' && cfg.garble && !sim.garbledOnce) {          // stray bytes in the node's input garble the first one
      sim.garbledOnce = true; sim.folderOn = (sim.folderOn || 0) + 1;
      sendText('\u0007ota folder on\r\n  -> Unknown command\r\n'); return;
    }
    if (line === 'ota folder on') { sim.folderOn = (sim.folderOn || 0) + 1; sendText('  -> OK folder attached\r\n'); serveSession(); }
    const m = /^ota nudge ([0-9A-F]{12}) ([0-9A-F]{8})( fetch)?$/.exec(line);
    if (m) {
      sim.nudges.push(line);
      // the first nudge gets "lost" (no echo) to exercise the confirmation retry; later ones are confirmed
      if (sim.nudges.length > 1 || !cfg.loseFirst) sendText(`  -> OK nudged ${m[1]} -> mid=${m[2]} (${m[3] ? 'fetch' : 'fetch+install'}). It acts only if ...\r\n`);
      if (sim.nudges.length === cfg.fetchAt) setTimeout(() => fetchBlocks(3), 200);   // the target starts fetching
    }
  }
  const writable = new WritableStream({ write(chunk) { sim.rx.push(...chunk); onBytes(chunk); } });
  const port = { readable, writable, open: async () => {}, close: async () => {}, getInfo: () => ({}) };
  Object.defineProperty(navigator, 'serial', { value: { requestPort: async () => port, addEventListener() {} } });
};

async function secondPage(ctx) {
  const page = await ctx.newPage(), errors = [];
  page.on('pageerror', (e) => errors.push(e.message));
  await page.addInitScript(FAKE_SERIAL);
  await page.goto(PAGE);
  await page.evaluate(() => { Object.assign(window.__cfg, { garble: false, loseFirst: false, fetchAt: 1, refuse: true }); });
  const key = fs.readFileSync(path.join(D, 'key.hex'), 'utf8').trim(), key2 = '22'.repeat(32);
  const choose = async (fw, base) => {
    await page.setInputFiles('#fw', path.join(D, fw));
    await page.setInputFiles('#base', base ? path.join(D, base) : []);
  };
  const build = async () => {
    await page.click('#build');
    await page.waitForFunction(() => !document.querySelector('#fw').disabled && !document.querySelector('#buildmsg').hidden, null, { timeout: 120000 });
    return page.textContent('#buildmsg');
  };
  const disabled = (id) => page.isDisabled(id);
  await page.click('#connect');
  await page.fill('#key', key);

  // packages nobody can use
  for (const fw of ['nrf_new.hex', 'nrf_new.bin', 'mt_nrf_full.mota']) {
    await choose(fw); assert(/only a delta/.test(await build()), fw); assert(await disabled('#dl'), fw);
  }
  await choose('nrf_new.bin', 'nrf_role.bin');
  assert(/another build target \(0x00003333, the new one is 0x00002222\)/.test(await build()));
  assert(/in-place/.test(await page.textContent('#summary')), 'an nRF52 .bin gives an in-place delta');
  await choose('esp_big.bin');
  assert(/at most 512 blocks/.test(await build())); assert(await disabled('#serve')); assert(!await disabled('#dl'));
  console.log('ok    refused or warned: nRF52 full image, other build target, more than 512 blocks');

  // the build reads the form: it is locked meanwhile, and a changed key drops the package
  await choose('esp_new.bin', 'esp_old.bin');
  const locked = await page.evaluate(() => { document.querySelector('#build').click();
    return ['fw', 'base', 'ptype', 'compress', 'key'].every((id) => document.querySelector('#' + id).disabled); });
  assert(locked, 'inputs locked during the build');
  await page.waitForFunction(() => !document.querySelector('#dl').disabled);
  const signer = await page.textContent('#signerhint');
  await page.fill('#key', key2);
  assert(await disabled('#dl'), 'a package signed with the old key is gone');
  await page.waitForFunction((s) => document.querySelector('#signerhint').textContent !== s, signer);
  await page.fill('#key', key2.slice(2)); assert(/key is not valid/.test(await build()));
  await page.evaluate(([a, b]) => { const k = document.querySelector('#key');          // two quick changes: the last one counts
    for (const v of [a, b]) { k.value = v; k.dispatchEvent(new Event('input')); } }, [key2, key]);
  await page.waitForFunction((s) => document.querySelector('#signerhint').textContent === s, signer);
  await page.waitForTimeout(200); assert.strictEqual(await page.textContent('#pub code'), signer);
  console.log('ok    inputs locked while building; a new key needs a new package');

  // the node refuses `ota folder on` three times: Start serving can be clicked again
  await build(); await page.click('#serve');
  await page.waitForFunction(() => window.__sim.refused === 3 && !document.querySelector('#serve').disabled, null, { timeout: 20000 });
  assert(await disabled('#nudge'));
  await page.evaluate(() => { window.__cfg.refuse = false; });
  await page.click('#serve'); await page.waitForFunction(() => window.__sim.ready, null, { timeout: 15000 });
  assert(await disabled('#serve')); assert(!await disabled('#nudge'));
  console.log('ok    Start serving works again after the node refused it');

  // a new package while serving: nothing is requested until the node serves it
  const mid = () => page.evaluate(() => window.__sim.desc.mid.map((b) => b.toString(16).padStart(2, '0')).join('').toUpperCase());
  const first = await mid();
  await page.selectOption('#compress', 'crle');
  assert(await disabled('#nudge')); assert(/still serves/.test(await page.textContent('#servenote')));
  await build();
  assert(await disabled('#nudge')); assert(await disabled('#handover'));
  assert.strictEqual(await page.textContent('#serve'), 'Serve the new package');
  await page.evaluate(() => { window.__sim.ready = false; });
  await page.click('#serve'); await page.waitForFunction(() => window.__sim.ready, null, { timeout: 15000 });
  const second = await mid(); assert.notStrictEqual(second, first);
  assert(await page.isHidden('#servenote'));
  // busy link right after a switch: no hand-over or request may overtake `ota folder on`
  await page.selectOption('#compress', 'auto'); await build();
  await page.click('#serve');
  assert(await disabled('#nudge') && await disabled('#handover'), 'waits for the node to confirm the new package');
  await page.waitForSelector('#nudge:not([disabled])', { timeout: 15000 }); assert.strictEqual(await mid(), first);
  await page.selectOption('#compress', 'crle'); await build(); await page.click('#serve');
  await page.waitForSelector('#nudge:not([disabled])', { timeout: 15000 });
  // the served package loaded as a ready .mota and built again: a new key still drops it
  await choose('mt_seq.mota'); await build(); assert(!await disabled('#nudge'), 'the same package');
  await choose('esp_new.bin', 'esp_old.bin'); await build(); assert(!await disabled('#nudge'));
  await page.fill('#key', key2); assert(await disabled('#dl') && await disabled('#nudge'));
  assert(/same package again/.test(await page.textContent('#servenote')));
  await page.fill('#key', key); await build();
  await page.evaluate(() => { window.__sim.chunks = []; });
  await page.fill('#targets', '693FAE0783D1'); await page.click('#nudge');
  await page.waitForFunction(() => window.__sim.nudges.length === 1);
  // building another one while requests run does not touch them
  await page.selectOption('#compress', 'auto'); await build();
  assert(await disabled('#serve') || await disabled('#stopnudge'), 'no switch while requests are being sent');
  await page.waitForFunction(() => document.querySelector('#stopnudge').disabled, null, { timeout: 15000 });
  assert(/Fetching/.test(await page.textContent('#ttable')), 'the only target: its fetch ends the requests');
  const sim = await page.evaluate(() => window.__sim);
  assert.deepStrictEqual(sim.nudges, ['ota nudge 693FAE0783D1 ' + second]);
  assert.deepStrictEqual(sim.problems, []);
  const want = fs.readFileSync(path.join(D, 'mt_seq.mota'));
  for (const c of sim.chunks) assert(Buffer.from(c.data).equals(want.subarray(c.off, c.off + c.data.length)), 'READ at ' + c.off);
  assert(/1 of 1 blocks/.test(await page.textContent('#progtext')), 'progress counts the served package');
  // asked again after the fetch: it keeps the setup hint, says the node may have it already
  await page.evaluate(() => { window.__cfg.fetchAt = -1; });
  await page.click('details summary'); await page.fill('#retry', '10'); await page.fill('#tries', '1');
  await page.selectOption('#compress', 'crle'); await build(); await page.click('#nudge');
  await page.waitForFunction(() => document.querySelector('#stopnudge').disabled, null, { timeout: 20000 });
  assert(/ota key \/ ota config push\)\. Blocks were read earlier/.test(await page.textContent('#log')));
  assert(/No response/.test(await page.textContent('#ttable')));
  console.log('ok    a new package while serving: switched with one click, requests name the served one');
  assert.deepStrictEqual(errors, []);
}

// Stop serving (while requests run, unconfirmed, typed by hand, during a hand-over) and the command history.
async function thirdPage(ctx) {
  const page = await ctx.newPage(), errors = [];
  page.on('pageerror', (e) => errors.push(e.message));
  await page.addInitScript(FAKE_SERIAL);
  await page.goto(PAGE);
  await page.evaluate(() => { Object.assign(window.__cfg, { garble: false, loseFirst: false, fetchAt: 1 }); });
  await page.setInputFiles('#fw', path.join(D, 'mt_seq.mota')); await page.click('#build');
  await page.click('#connect'); await page.waitForSelector('#serve:not([disabled])');
  const off = (id) => page.isDisabled(id), text = (id) => page.textContent(id);
  const start = async () => { await page.click('#serve'); await page.waitForFunction(() => window.__sim.ready, null, { timeout: 15000 });
    await page.waitForSelector('#nudge:not([disabled])'); };
  const isStopped = () => page.waitForSelector('#serve:not([disabled])', { timeout: 30000 });
  assert(await off('#stopserve'), 'nothing to stop yet');

  // a download runs and requests are still repeated (two targets)
  await start(); assert(!await off('#stopserve'));
  await page.fill('#targets', '693FAE0783D1\nAABBCCDDEEFF'); await page.click('#nudge');
  await page.waitForFunction(() => window.__sim.fetched, null, { timeout: 15000 });
  await page.click('#stopserve');
  assert(await off('#stopnudge') && await off('#stopserve') && await off('#nudge') && await off('#serve'), 'locked while stopping');
  const nudges = await page.evaluate(() => window.__sim.nudges.length);
  await isStopped();
  assert(await off('#stopserve') && await off('#nudge') && await off('#handover') && !await off('#cmd') && !await off('#disconnect'));
  assert(/^Stopped; 1 of 1 blocks/.test(await text('#progtext')));
  await page.waitForTimeout(2500);
  assert.strictEqual(await page.evaluate(() => window.__sim.nudges.length), nudges, 'no request after the stop');
  await start();
  assert.strictEqual(await page.evaluate(() => document.querySelector('#progress').style.width), '100%', 'goes on counting');
  console.log('ok    Stop serving ends requests and transfer, keeps the connection; Start serving goes on');

  // typed by hand: the page notices
  await page.fill('#cmd', 'ota folder off'); await page.press('#cmd', 'Enter'); await isStopped();
  // the node never confirms: sent three times, then reported
  await start(); await page.evaluate(() => { window.__cfg.muteOff = true; window.__sim.folderOff = 0; });
  await page.click('#stopserve'); await isStopped();
  assert.strictEqual(await page.evaluate(() => window.__sim.folderOff), 3);
  assert(/did not confirm `ota folder off`/.test(await text('#log')));
  await page.evaluate(() => { window.__cfg.muteOff = false; });
  // the node reads without a pause, so the link is never quiet: the page stops answering
  await start();
  await page.evaluate(() => { const s = window.__sim; s.ready = false;
    window.__busy = setInterval(() => s.say(new TextDecoder().decode(Uint8Array.from([0x4d, 0x53, 1, 1]))), 100); });
  await page.click('#stopserve'); await page.waitForTimeout(3500);
  const n = await page.evaluate(() => window.__sim.rx.length); await page.waitForTimeout(500);
  assert.strictEqual(await page.evaluate(() => window.__sim.rx.length), n, 'no more replies');
  await page.evaluate(() => { clearInterval(window.__busy); window.__sim.say('  -> OTA folder detached: the host stopped answering\r\n'); });
  await isStopped(); assert(!/attaching again/.test(await text('#log')), 'not attached again');
  console.log('ok    stopped by a typed `ota folder off`, without a confirmation, and on a busy link');

  // hand-over: stopped halfway, and after the node has its own copy
  await start(); await page.click('#handover'); await page.click('#stopserve'); await isStopped();
  assert(/not handed over/.test(await text('#hostmsg')));
  await start(); await page.click('#handover');
  await page.waitForFunction(() => /disconnect this computer now/.test(document.querySelector('#hostmsg').textContent), null, { timeout: 60000 });
  await page.click('#stopserve'); await isStopped(); assert(/ota host drop/.test(await text('#progtext')));
  console.log('ok    Stop serving during and after a hand-over');

  // command history
  const val = () => page.inputValue('#cmd'), key = (k) => page.press('#cmd', k);
  for (const c of ['ota status', 'ota ls', 'ota ls']) { await page.fill('#cmd', c); await key('Enter'); }
  await page.fill('#cmd', 'half');
  await key('ArrowUp'); assert.strictEqual(await val(), 'ota ls');
  await key('ArrowUp'); assert.strictEqual(await val(), 'ota status', 'the same command twice is kept once');
  await key('ArrowUp'); await key('ArrowUp'); assert.strictEqual(await val(), 'ota folder off', 'stays at the oldest');
  for (let i = 0; i < 5; i++) await key('ArrowDown');
  assert.strictEqual(await val(), 'half', 'back at the line being typed');
  console.log('ok    arrow up / down in the command field');
  assert.deepStrictEqual(errors, []);
}

(async () => {
  const browser = await chromium.launch();
  const ctx = await browser.newContext({ acceptDownloads: true });
  const page = await ctx.newPage();
  const errors = [];
  page.on('pageerror', (e) => errors.push(e.message));
  page.on('console', (m) => { if (m.type() === 'error') errors.push(m.text()); });
  await page.addInitScript(FAKE_SERIAL);
  await page.goto(PAGE);
  assert.strictEqual(await page.locator('#env').isHidden(), true, 'environment warning shown: ' + await page.locator('#env').textContent());

  await page.setInputFiles('#fw', path.join(D, 'esp_new.bin'));
  await page.setInputFiles('#base', path.join(D, 'esp_old.bin'));
  await page.fill('#key', fs.readFileSync(path.join(D, 'key.hex'), 'utf8').trim());
  await page.waitForSelector('#pub:not([hidden])');
  // automatic compression first: an LZMA-wrapped (codec 3) package, labelled and warned about
  await page.click('#build');
  await page.waitForSelector('#summary:not([hidden])', { timeout: 120000 });
  assert(/sequential \+ LZMA/.test(await page.textContent('#summary')), 'LZMA label');
  assert(/LZMA support/.test(await page.textContent('#buildmsg')), 'LZMA warning');
  const [dlz] = await Promise.all([page.waitForEvent('download'), page.click('#dl')]);
  fs.copyFileSync(await dlz.path(), path.join(D, 'page_lzma.mota'));
  console.log('ok    automatic compression built', dlz.suggestedFilename());
  await page.selectOption('#compress', 'crle');           // then plain CRLE: byte-identical to motatool
  const t0 = Date.now();
  await page.click('#build');
  await page.waitForSelector('#summary:not([hidden])', { timeout: 120000 });
  console.log('build in browser:', Date.now() - t0, 'ms;', (await page.textContent('#buildmsg')).trim());
  const [dl] = await Promise.all([page.waitForEvent('download'), page.click('#dl')]);
  const got = fs.readFileSync(await dl.path()), want = fs.readFileSync(path.join(D, 'mt_seq.mota'));
  assert(got.equals(want), 'downloaded .mota differs from motatool');
  console.log('ok    downloaded package is byte-identical to motatool:', dl.suggestedFilename());

  await page.click('#connect');
  await page.waitForSelector('#serve:not([disabled])');
  await page.click('#serve');
  await page.waitForFunction(() => window.__sim.ready, null, { timeout: 15000 });
  const sim1 = await page.evaluate(() => window.__sim);
  assert.strictEqual(sim1.folderOn, 2, 'a garbled `ota folder on` is sent again');
  const sent = new TextDecoder().decode(Uint8Array.from(sim1.rx));
  assert(sent.startsWith('ota folder on\r\n'), 'the first try is sent as before (no leading CR)');
  assert(/\rota folder on\r\n/.test(sent.slice(15)), 'the re-send flushes the line buffer with a leading CR');
  assert(/did not take the command/.test(await page.textContent('#log')), 'the retry is logged');
  console.log('ok    a garbled `ota folder on` ("Unknown command") is sent again');
  assert.strictEqual(sim1.count, 1);
  assert.deepStrictEqual(sim1.desc.mid, Array.from(want.subarray(28, 32)), 'mid');
  assert.strictEqual(sim1.desc.total, want.length);
  for (const c of sim1.chunks) assert(Buffer.from(c.data).equals(want.subarray(c.off, c.off + c.data.length)), 'READ at ' + c.off);
  console.log('ok    COUNT/DESCRIBE/READ replies match the file');

  // the node detaches the folder when it got no reply for a while: the page (still there) attaches again
  await page.evaluate(() => window.__sim.say('  -> OTA folder detached: the host stopped answering (`ota folder on` re-attaches)\r\n'));
  await page.waitForFunction(() => window.__sim.lines.filter((l) => l === 'ota folder on').length >= 3, null, { timeout: 10000 });
  assert(/attaching again/.test(await page.textContent('#log')), 're-attach logged');
  console.log('ok    page re-attaches after the node detached the folder');

  await page.fill('#targets', '693FAE0783D124C39624A5C8513F7EDD172BF7660AC5E3F9087D2C3D6DCAEB6E\nAABBCCDDEEFF');
  await page.click('details summary');
  await page.fill('#retry', '10'); await page.fill('#tries', '1');
  await page.click('#nudge');
  await page.waitForFunction(() => window.__sim.fetched, null, { timeout: 30000 });
  assert.strictEqual(await page.isDisabled('#stopnudge'), false, 'one node fetches: the others still get their time');
  await page.waitForFunction(() => document.querySelector('#stopnudge').disabled, null, { timeout: 20000 });
  assert(/All requests sent/.test(await page.textContent('#ttable')), 'no "Fetching" for a node we cannot tell');
  const sim = await page.evaluate(() => window.__sim);
  const mid = want.subarray(28, 32).toString('hex').toUpperCase();
  assert(sim.nudges.every((l) => l.endsWith(mid)), sim.nudges.join(' | '));
  assert(sim.nudges.some((l) => l.includes('693FAE0783D1')) && sim.nudges.some((l) => l.includes('AABBCCDDEEFF')));
  assert.strictEqual(sim.nudges.filter((l) => l.includes('693FAE0783D1')).length, 2, 'lost first nudge was re-sent once');
  assert.deepStrictEqual(sim.problems, [], 'wire problems: ' + sim.problems.join('; '));
  assert(sim.background >= 3, 'background traffic ran');
  for (const c of sim.chunks) assert(Buffer.from(c.data).equals(want.subarray(c.off, c.off + c.data.length)));
  const log = await page.textContent('#log');
  assert(/fetching blocks of this update/.test(log), 'fetch detection logged');
  const prog = await page.textContent('#progtext');
  console.log('ok    nudges:', sim.nudges.length, '| background seeder requests:', sim.background, '| progress:', prog.split('.')[0]);

  // hand the package over to the USB node: it copies the whole .mota, then takes over the nudges
  await page.click('#handover');
  await page.waitForFunction(() => /disconnect this computer now/.test(document.querySelector('#hostmsg').textContent), null, { timeout: 60000 });
  const sim2 = await page.evaluate(() => window.__sim);
  assert.strictEqual(sim2.hostCmd, mid, 'ota host <mid>');
  assert(Buffer.from(sim2.hostCopy).equals(want), 'the node copied the exact package');
  assert.deepStrictEqual(sim2.hostNudges.slice().sort(), ['693FAE0783D1', 'AABBCCDDEEFF'], 'host nudges: ' + sim2.hostNudges);
  assert.deepStrictEqual(sim2.problems, [], 'wire problems during hand-over: ' + sim2.problems.join('; '));
  assert(/2 of 2 node/.test(await page.textContent('#hostmsg')));
  console.log('ok    handed over: node copied', sim2.hostCopy.length, 'B, polls', sim2.hostPolls, '| node nudges', sim2.hostNudges.length);

  // the computer slept (the clock jumps between two ticks): the folder is attached again without being asked
  const awake = await page.evaluate(() => { const n = window.__sim.rx.length, now = Date.now; Date.now = () => now() + 300000; return n; });
  await page.waitForFunction((n) => new TextDecoder().decode(Uint8Array.from(window.__sim.rx.slice(n))).includes('ota folder on'), awake, { timeout: 5000 });
  console.log('ok    folder attached again after the computer slept');

  // closing the page tells the node to detach (dispatched here: a really closed page could not be inspected)
  const before = await page.evaluate(() => window.__sim.rx.length);
  await page.evaluate(() => window.dispatchEvent(new Event('pagehide')));
  await page.waitForFunction((n) => new TextDecoder().decode(Uint8Array.from(window.__sim.rx.slice(n))).includes('\rota folder off\r\n'), before, { timeout: 2000 });
  console.log('ok    `ota folder off` sent when the page closes');

  await page.click('#disconnect');
  await page.waitForFunction(() => /ota folder off\r\n$/.test(new TextDecoder().decode(Uint8Array.from(window.__sim.rx.slice(-40)))), null, { timeout: 8000 });
  const last = (await page.evaluate(() => new TextDecoder().decode(Uint8Array.from(window.__sim.rx.slice(-40)))));
  assert(/ota folder off\r\n$/.test(last), 'folder off sent on disconnect');
  console.log('ok    `ota folder off` sent on disconnect');
  await page.setViewportSize({ width: 390, height: 900 });
  const overflow = await page.evaluate(() => document.documentElement.scrollWidth > window.innerWidth);
  assert(!overflow, 'horizontal scroll at phone width');
  await page.screenshot({ path: path.join(D, 'page.png'), fullPage: true });
  assert.deepStrictEqual(errors, [], 'page errors: ' + errors.join('; '));
  await Promise.all([secondPage(ctx), thirdPage(await browser.newContext())]);
  console.log('\nall passed');
  await browser.close();
})().catch((e) => { console.error('FAIL', e.message); process.exit(1); });
