// Node test of src/mota_core.js against motatool/motalib-built references.
//   node tools/mota/web/test/core.test.js <fixture-dir>
// Make the fixture dir with test/make_fixtures.py. Writes js_*.mota there for the Python/C++ cross-checks.
'use strict';
const fs = require('fs'), path = require('path'), vm = require('vm'), assert = require('assert');
const W = path.join(__dirname, '..');
vm.runInThisContext(fs.readFileSync(path.join(W, 'dist', 'noble-ed25519.global.js'), 'utf8'));
const C = require(path.join(W, 'src', 'mota_core.js')).init({
  bsdiff: require(path.join(W, 'vendor/detools-js/bsdiff.js')),
  pack: require(path.join(W, 'vendor/detools-js/pack-size.js')),
  crle: require(path.join(W, 'vendor/detools-js/crle.js')),
  ed: globalThis.nobleEd25519, subtle: globalThis.crypto.subtle,
  lzma: require(path.join(W, 'vendor/lzma-js/lzma-c.js')),
});
const D = process.argv[2];
const rd = (n) => new Uint8Array(fs.readFileSync(path.join(D, n)));
const eq = (a, b) => a.length === b.length && a.every((v, i) => v === b[i]);
let fails = 0;
async function t(name, fn) {
  try { await fn(); console.log('ok   ', name); } catch (e) { fails++; console.log('FAIL ', name, '\n     ', e.message); }
}

(async () => {
  const seed = C.parseSeed(fs.readFileSync(path.join(D, 'key.hex'), 'utf8'));

  await t('full signed .mota is byte-identical to motatool', async () => {
    const { bytes } = await C.buildMota({ image: rd('esp_new.bin'), seed });
    fs.writeFileSync(path.join(D, 'js_full.mota'), bytes);
    assert(eq(bytes, rd('mt_full.mota')), 'differs from mt_full.mota');
  });
  await t('sequential delta (ESP32) is byte-identical to motatool', async () => {
    const { bytes, manifest: m } = await C.buildMota({ image: rd('esp_new.bin'), base: rd('esp_old.bin'), patchType: 'sequential', seed, compress: 'crle' });
    fs.writeFileSync(path.join(D, 'js_seq.mota'), bytes);
    const r = C.parseMota(rd('mt_seq.mota'));
    for (const k of ['codec', 'targetId', 'fwVersion', 'imageSize', 'hwId', 'flags']) assert.strictEqual(m[k], r[k], k);
    assert(eq(m.baseHash, r.baseHash), 'base_hash');
    assert(eq(bytes, rd('mt_seq.mota')), 'sequential delta differs from motatool');
  });
  await t('in-place delta (nRF52) is byte-identical to motatool', async () => {
    const t0 = Date.now();
    const { bytes, manifest: m } = await C.buildMota({ image: rd('nrf_new.bin'), base: rd('nrf_old.bin'), patchType: 'in-place', seed, compress: 'crle' });
    fs.writeFileSync(path.join(D, 'js_ip.mota'), bytes);
    const r = C.parseMota(rd('mt_ip.mota'));
    for (const k of ['codec', 'targetId', 'fwVersion', 'imageSize', 'hwId', 'flags']) assert.strictEqual(m[k], r[k], k);
    assert(eq(bytes, rd('mt_ip.mota')), 'in-place delta differs from motatool');
    console.log(`      in-place encode ${Date.now() - t0} ms`);
  });
  await t('auto compression: LZMA-wrapped codec 3 when smaller (unwrap checked in python + device C)', async () => {
    const { bytes, manifest: m } = await C.buildMota({ image: rd('esp_new.bin'), base: rd('esp_old.bin'), patchType: 'sequential', seed });
    fs.writeFileSync(path.join(D, 'js_seq_lzma.mota'), bytes);
    assert.strictEqual(m.codec, C.CODEC.SEQUENTIAL_LZMA);
    const crle = C.parseMota(rd('mt_seq.mota'));
    assert(m.payloadSize < crle.payloadSize, `LZMA ${m.payloadSize} vs CRLE ${crle.payloadSize}`);
    const p = bytes.subarray(m.payloadOff, m.payloadOff + m.payloadSize);
    assert.strictEqual(p[0], 0);                                                   // lc0 lp0 pb0
    assert.strictEqual(p[1] | p[2] << 8 | p[3] << 16 | p[4] << 24, 4096);          // 4 KB dictionary
    assert.strictEqual(p[5] | p[6] << 8 | p[7] << 16 | p[8] << 24, crle.payloadSize); // real size
    assert.deepStrictEqual(await C.verifyMota(bytes), []);
    assert(/seqlzdelta/.test(C.suggestedName(m)));
    const ip = await C.buildMota({ image: rd('nrf_new.bin'), base: rd('nrf_old.bin'), patchType: 'in-place', seed });
    assert.strictEqual(ip.manifest.codec, C.CODEC.INPLACE_LZMA);                    // in-place: codec 4
    assert(ip.manifest.payloadSize < C.parseMota(rd('mt_ip.mota')).payloadSize);
    assert.deepStrictEqual(await C.verifyMota(ip.bytes), []);
  });
  await t('verifyMota accepts our output and motatool output, rejects tampering', async () => {
    for (const n of ['js_full.mota', 'js_seq.mota', 'js_ip.mota', 'mt_seq.mota']) assert.deepStrictEqual(await C.verifyMota(rd(n)), [], n);
    const bad = rd('js_seq.mota'); bad[bad.length - 100] ^= 1;
    assert((await C.verifyMota(bad)).length > 0, 'payload flip not detected');
    const bad2 = rd('js_seq.mota'); bad2[8 + 3] ^= 1;   // target_id inside the signed region
    assert((await C.verifyMota(bad2)).some((p) => /signature/.test(p)), 'signed-field flip not detected');
  });
  await t('identity / safety checks', async () => {
    await assert.rejects(C.buildMota({ image: rd('esp_new.bin').slice(0, -1) }), /EndF/);
    await assert.rejects(C.buildMota({ image: rd('esp_new.bin'), base: rd('nrf_old.bin') }), /RAK4631/);
    await assert.rejects(C.buildMota({ image: rd('esp_new.bin'), base: rd('esp_new.bin') }), /identical/);
    const v2 = rd('js_full.mota'); v2[8] = 2;
    assert.throws(() => C.parseMota(v2), /format v2/);
  });
  await t('Intel HEX flattening (gaps 0xFF, extended linear address)', async () => {
    const hex = [':020000040002F8', ':04000000DEADBEEFC4', ':02000800AABB91', ':00000001FF'].join('\n');
    const img = C.parseIntelHex(hex);
    assert(eq(img, Uint8Array.of(0xde, 0xad, 0xbe, 0xef, 0xff, 0xff, 0xff, 0xff, 0xaa, 0xbb)), C.toHex(img));
    assert.throws(() => C.parseIntelHex(':04000000DEADBEEFC5\n:00000001FF'), /checksum/);
  });
  await t('nRF52 full image refused (file type, vector table, ready .mota); another target is reported', async () => {
    assert.strictEqual(C.imageFamily(rd('nrf_new.bin')), 'nrf52'); assert.strictEqual(C.imageFamily(rd('esp_new.bin')), 'esp32');
    await assert.rejects(C.buildMota({ image: rd('nrf_new.bin'), seed }), /only a delta/);
    const plain = rd('esp_new.bin');
    await assert.rejects(C.buildMota({ image: plain, seed, family: 'nrf52' }), /only a delta/);
    assert((await C.verifyMota(rd('mt_nrf_full.mota'))).some((p) => /only a delta/.test(p)));
    const r = await C.buildMota({ image: rd('nrf_new.bin'), base: rd('nrf_role.bin'), patchType: 'in-place', seed });
    assert.strictEqual(r.baseIdent.targetId, 0x3333); assert.strictEqual(r.ident.targetId, 0x2222);
  });
  await t('firmware files: kind and app start address; staging limits', async () => {
    const f = await C.readFirmwareFile(rd('nrf_new.hex'), 'firmware.HEX');
    assert(eq(f.image, rd('nrf_new.bin'))); assert.strictEqual(f.family, 'nrf52'); assert.strictEqual(f.appBase, 0x26000);
    const b = await C.readFirmwareFile(rd('nrf_new.bin'), 'firmware.bin');
    assert.strictEqual(b.family, 'nrf52'); assert.strictEqual(b.appBase, 0);
    assert.strictEqual((await C.readFirmwareFile(rd('esp_new.bin'), 'firmware.bin')).family, 'esp32');
    assert((await C.readFirmwareFile(rd('mt_seq.mota'), 'x.mota')).mota);
    assert.deepStrictEqual(C.nrf52Limits(0x26000), { low: 86016, high: 188416 });
    assert.deepStrictEqual(C.nrf52Limits(0x27000), { low: 81920, high: 184320 });
    assert.deepStrictEqual(C.nrf52Limits(0), { low: 81920, high: 184320 });         // unknown: the smaller one
  });
  await t('seeder: COUNT / DESCRIBE / READ / storage refused', async () => {
    const mota = rd('js_seq.mota'), m = C.parseMota(mota), core = new C.SeederCore([mota]), S = C.SEEDER;
    assert.deepStrictEqual(Array.from(core.handle(S.OP_COUNT, new Uint8Array(0))[1]), [1]);
    assert.strictEqual(core.handle(S.OP_READ, Uint8Array.of(0, 0, 0, 0, 0, 8, 0))[0], S.ERR, 'no READ before a DESCRIBE');
    const [st, d] = core.handle(S.OP_DESCRIBE, Uint8Array.of(0));
    assert.strictEqual(st, S.OK); assert.strictEqual(d.length, 38);
    assert(eq(d.subarray(0, 4), m.mid));
    const u32 = (o) => d[o] | (d[o + 1] << 8) | (d[o + 2] << 16) | (d[o + 3] << 24);
    assert.strictEqual(u32(14), mota.length); assert.strictEqual(u32(18), m.leavesOff);
    assert.strictEqual(u32(22), m.blockCount); assert.strictEqual(u32(26), m.payloadOff); assert.strictEqual(u32(30), m.payloadSize);
    assert.strictEqual(core.handle(S.OP_DESCRIBE, Uint8Array.of(1))[0], S.ERR);
    const rq = Uint8Array.of(0, 0x10, 0, 0, 0, 0x40, 0);           // idx0 off 16 len 64
    assert(eq(core.handle(S.OP_READ, rq)[1], mota.subarray(16, 80)));
    const past = Uint8Array.of(0, ...[mota.length & 255, (mota.length >> 8) & 255, (mota.length >> 16) & 255, 0], 1, 0);
    assert.strictEqual(core.handle(S.OP_READ, past)[0], S.ERR);
    assert.strictEqual(core.handle(S.OP_BEGIN, new Uint8Array(8))[0], S.ERR);
    assert.strictEqual(core.handle(0x55, new Uint8Array(0)), null);
  });
  await t('wire parser: frames between console text, bad xsum, split chunks', async () => {
    const enc = (s) => new TextEncoder().encode(s);
    const p = new C.WireParser();
    const req = Uint8Array.of(0x4d, 0x53, 3, 0, 1, 2, 3, 4, 5, 6, 3 ^ 0 ^ 1 ^ 2 ^ 3 ^ 4 ^ 5 ^ 6);
    const all = [...enc('  -> OK folder on\r\n'), ...req, ...enc('Mesh hello\r\n'), 0x4d, 0x53, 1, 0x00 /*bad*/, ...enc('x\n')];
    const ev = [];
    for (let i = 0; i < all.length; i += 3) ev.push(...p.feed(Uint8Array.from(all.slice(i, i + 3))));
    assert.deepStrictEqual(ev.filter((e) => e.type === 'line').map((e) => e.text), ['  -> OK folder on', 'Mesh hello', 'x']);   // the last line too (old parser held it back)
    const r = ev.find((e) => e.type === 'req');
    assert.strictEqual(r.op, 3); assert.deepStrictEqual(Array.from(r.args), [0, 1, 2, 3, 4, 5, 6]);
    assert(ev.some((e) => e.type === 'bad'));
    // a reply line is emitted as soon as its newline arrives — no extra byte needed (hardware bug report)
    const p2 = new C.WireParser();
    assert.deepStrictEqual(p2.feed(enc('  -> OTA | this fw 39316808\r\n')).map((e) => e.text), ['  -> OTA | this fw 39316808']);
    assert.deepStrictEqual(p2.feed(enc('More text\n')).map((e) => e.text), ['More text']);   // 'M' at line start
    assert.deepStrictEqual(p2.feed(enc('M')), []);                                            // held: may start "MS"
    assert.deepStrictEqual(p2.feed(enc('x\n')).map((e) => e.text), ['Mx']);
    const p3 = new C.WireParser();                                                            // "MS" in text, UTF-8
    assert.deepStrictEqual(p3.feed(enc('RMS 5 MSMS\nÆbleø — ok\nMS\nnext\n')).map((e) => [e.type, e.text]),
      [['line', 'RMS 5 MSMS'], ['line', 'Æbleø — ok'], ['line', 'MS'], ['line', 'next']]);
    const mms = p3.feed(Uint8Array.of(0x4d, 0x53, 0x4d, 0x53, 1, 1, 10));                       // text "MS", then a request
    assert.deepStrictEqual(mms.map((e) => e.type), ['req', 'line']); assert.strictEqual(mms[1].text, 'MS');
    const f = C.encodeResponse(1, 0, Uint8Array.of(1));
    assert.deepStrictEqual(Array.from(f), [0x6d, 0x73, 1, 0, 1, 0x6d ^ 0x73 ^ 1 ^ 0 ^ 1]);
  });
  await t('nudger: waits for catalogue, needs console confirmation, retries; one node\'s fetch does not stop the others', async () => {
    const mota = rd('js_seq.mota'), m = C.parseMota(mota), S = C.SEEDER;
    const n = new C.Nudger({ prefixes: C.parseTargets('693FAE0783D124C3 aabbccddeeff'), mid: m.mid, payloadOff: m.payloadOff,
      retryMs: 60000, maxTries: 2, confirmMs: 5000, gapMs: 2000, now: 0 });
    assert.strictEqual(n.poll(0), null);                                      // node hasn't read the catalogue yet
    n.onRequest(S.OP_DESCRIBE, Uint8Array.of(0));
    assert.strictEqual(n.poll(0), `ota nudge 693FAE0783D1 ${C.toHex(m.mid)}`);
    assert.strictEqual(n.poll(1000), null);                                   // line gap
    assert(/AABBCCDDEEFF/.test(n.poll(2500)));
    n.onLine(`  -> OK nudged 693FAE0783D1 -> mid=${C.toHex(m.mid)} (fetch+install).`, 3000);
    assert.strictEqual(n.poll(5000), null);                                   // first confirmed, second still pending
    assert(/AABBCCDDEEFF/.test(n.poll(8000)), 'unconfirmed send retried after confirmMs');
    assert(/693FAE0783D1/.test(n.poll(63500)), 'confirmed one re-sent after retryMs');
    const pl = Uint8Array.of(0, ...[m.payloadOff & 255, (m.payloadOff >> 8) & 255, 0, 0], 64, 0);
    assert.strictEqual(n.onRequest(S.OP_READ, Uint8Array.of(0, 8, 0, 0, 0, 64, 0)), null);   // header read: not a fetch
    // somebody fetches: with two targets we cannot know who, so both still get their sends (maxTries 2)
    assert(/cannot see which/.test(n.onRequest(S.OP_READ, pl))); assert(!n.finished(64000));
    n.onLine('  -> OK nudged 693FAE0783D1 -> mid=x', 64000);
    assert(/AABBCCDDEEFF/.test(n.poll(66000)), 'the other node is still asked');
    n.onLine('  -> OK nudged AABBCCDDEEFF -> mid=x', 66500);
    assert(/AABBCCDDEEFF/.test(n.poll(127000)));
    n.onLine('  -> OK nudged AABBCCDDEEFF -> mid=x', 127500);
    assert.strictEqual(n.poll(140000), null, 'both spent');
    assert(!n.finished(187000), 'the last request gets retryMs to work'); assert(n.finished(187500));
    assert.strictEqual(n.state(n.t[0], 187500), 'All requests sent');
    // one target: its fetch ends it, but blocks read before the request was sent say nothing about it
    const one = (o) => { const x = new C.Nudger({ prefixes: ['693FAE0783D1'], mid: m.mid, payloadOff: m.payloadOff, retryMs: 60000,
      maxTries: 1, now: 0, ...o }); x.catalogSeen = true; return x; };
    const a = one(); assert.strictEqual(a.onRequest(S.OP_READ, pl), null); assert(!a.finished(0));
    a.poll(0); assert(/nudging stopped/.test(a.onRequest(S.OP_READ, pl))); assert(a.finished(1)); assert.strictEqual(a.poll(1e9), null);
    assert.strictEqual(a.state(a.t[0], 1), 'Fetching');
    const o = one({ othersFetching: true }); o.poll(0); o.onRequest(S.OP_READ, pl); assert(!o.finished(1), 'another node was already fetching');
    const q = one(); q.poll(0); q.onLine('  -> OK nudged 693FAE0783D1 -> mid=x', 100);
    assert.strictEqual(q.state(q.t[0], 200), 'Waiting for the node'); assert(!q.finished(60000));
    assert(q.finished(60100)); assert.strictEqual(q.state(q.t[0], 60100), 'No response');
    assert.throws(() => C.parseTargets('693FAE0783'), /at least 12/);
  });
  await t('nRF52 build outputs: .uf2 and DFU .zip give the same image as firmware.hex', async () => {
    const zlib = require('zlib');
    const img = C.parseIntelHex(fs.readFileSync(path.join(D, 'nrf_new.hex'), 'utf8'));
    assert(await C.parseEndF(img), 'fixture carries EndF');
    // UF2: 256-byte payloads from 0x26000, family 0xADA52840, last block padded with 0xFF (like the build)
    const blocks = [], base = 0x26000, n = Math.ceil(img.length / 256);
    for (let i = 0; i < n; i++) {
      const b = Buffer.alloc(512); const w = (o, v) => b.writeUInt32LE(v >>> 0, o);
      w(0, 0x0A324655); w(4, 0x9E5D5157); w(8, 0x2000); w(12, base + i * 256); w(16, 256); w(20, i); w(24, n); w(28, 0xADA52840);
      Buffer.from(img.subarray(i * 256, i * 256 + 256)).copy(b, 32); if ((i + 1) * 256 > img.length) b.fill(0xff, 32 + img.length - i * 256, 32 + 256);
      w(508, 0x0AB16F30); blocks.push(b);
    }
    assert.deepStrictEqual(Buffer.from(C.parseUf2(new Uint8Array(Buffer.concat(blocks)))), Buffer.from(img));
    // DFU zip (deflate): manifest.json naming the application bin + firmware.bin + firmware.dat
    const zipOf = (sd = '') => {
    const files = [['manifest.json', Buffer.from(`{"manifest":{"application":{"bin_file":"app.bin","dat_file":"app.dat"${sd}}}}`)],
      ['app.dat', Buffer.from([1, 2, 3])], ['app.bin', Buffer.from(img)]];
    const loc = [], cen = []; let off = 0;
    for (const [name, data] of files) {
      const comp = zlib.deflateRawSync(data), nm = Buffer.from(name);
      const h = Buffer.alloc(30); h.writeUInt32LE(0x04034b50, 0); h.writeUInt16LE(8, 8); h.writeUInt32LE(comp.length, 18);
      h.writeUInt32LE(data.length, 22); h.writeUInt16LE(nm.length, 26);
      const c = Buffer.alloc(46); c.writeUInt32LE(0x02014b50, 0); c.writeUInt16LE(8, 10); c.writeUInt32LE(comp.length, 20);
      c.writeUInt32LE(data.length, 24); c.writeUInt16LE(nm.length, 28); c.writeUInt32LE(off, 42);
      loc.push(h, nm, comp); cen.push(c, nm); off += 30 + nm.length + comp.length;
    }
    const cd = Buffer.concat(cen), e = Buffer.alloc(22);
    e.writeUInt32LE(0x06054b50, 0); e.writeUInt16LE(files.length, 8); e.writeUInt16LE(files.length, 10);
    e.writeUInt32LE(cd.length, 12); e.writeUInt32LE(off, 16);
    return new Uint8Array(Buffer.concat([...loc, cd, e]));
    };
    const zip = zipOf();
    assert.deepStrictEqual(Buffer.from(await C.parseDfuZip(zip)), Buffer.from(img));
    // the app start address: from the file, or from the SoftDevice the DFU package asks for
    assert.strictEqual((await C.readFirmwareFile(new Uint8Array(Buffer.concat(blocks)), 'a.uf2')).appBase, 0x26000);
    for (const [sd, at] of [['', 0], [',"init_packet_data":{"softdevice_req":[182]}', 0x26000],
      [',"init_packet_data":{"softdevice_req":[291]}', 0x27000], [',"init_packet_data":{"softdevice_req":[65534]}', 0]]) {
      const f = await C.readFirmwareFile(zipOf(sd), 'a.zip');
      assert.strictEqual(f.appBase, at, sd); assert.strictEqual(f.family, 'nrf52'); assert.deepStrictEqual(Buffer.from(f.image), Buffer.from(img));
    }
    assert.throws(() => C.parseUf2(new Uint8Array(1000)), /not a UF2/);
    await assert.rejects(C.parseDfuZip(new Uint8Array(100)), /not a ZIP/);
  });
  await t('checked command: re-sent after "Unknown command" following its echo, or after a timeout', async () => {
    const c = new C.CheckedCommand({ text: 'ota folder on', ok: /OK folder attached/, tries: 3, timeoutMs: 5000 });
    assert.strictEqual(c.poll(0), 'ota folder on');
    assert.strictEqual(c.onLine('  -> Unknown command', 10), null);          // the lone '\r' on older firmware: no echo yet
    assert.strictEqual(c.onLine('\u001b[Dota folder on', 20), null);         // echo (with junk in front)
    assert.strictEqual(c.onLine('  -> Unknown command', 30), 'retry');
    assert.strictEqual(c.poll(40), 'ota folder on');
    assert.strictEqual(c.poll(3000), null);                                   // waiting for the reply
    assert.strictEqual(c.poll(5100), 'ota folder on');                        // no reply in time: third and last try
    assert.strictEqual(c.onLine('  -> OK folder attached (serial)', 5200), 'ok'); assert(c.finished);
    const f = new C.CheckedCommand({ text: 'x', ok: /OK/, tries: 2, timeoutMs: 100 });
    f.poll(0); f.onLine('x', 1); assert.strictEqual(f.onLine('  -> Unknown command', 2), 'retry');
    f.poll(3); f.onLine('x', 4); assert.strictEqual(f.onLine('  -> Unknown command', 5), 'failed'); assert(f.finished);
  });
  await t('handover: host command, copy progress, verified, then the node takes the nudges', async () => {
    const mota = rd('js_seq.mota'), m = C.parseMota(mota), mid = C.toHex(m.mid);
    const h = new C.Handover({ mid: m.mid, total: mota.length, prefixes: C.parseTargets('693FAE0783D124C3 aabbccddeeff'),
      install: false, pollMs: 3000, stallMs: 60000, confirmMs: 5000, now: 0 });
    assert.strictEqual(h.poll(0), `ota host ${mid}`);
    assert.strictEqual(h.poll(100), null);
    assert.deepStrictEqual(h.onLine(`  -> OK importing mid=${mid} (${mota.length} B) from the folder`, 200).level, 'info');
    h.onRead(0, 241, 300); h.onRead(241, mota.length - 241 - 1000, 400);
    assert.strictEqual(h.state, 'importing'); assert(h.pct > 0 && h.pct < 100);
    assert.strictEqual(h.poll(3100), 'ota host');                              // status poll once quiet
    h.onLine(`  -> host: importing mid=${mid} 9/${mota.length} B (1%) from the folder`, 3200);   // stale: progress kept
    assert(h.pct > 1);
    assert.strictEqual(h.onLine(`  -> host: serving mid=${mid} (60 blocks)`, 3300).level, 'ok');
    assert.strictEqual(h.poll(3400), 'ota host nudge 693FAE0783D1 fetch');
    assert.strictEqual(h.poll(4000), null);                                   // waits for the confirmation
    h.onLine('  -> OK this node nudges 693FAE0783D1 (fetch) up to 5 times, 120s apart, once it is hosting', 4100);
    assert.strictEqual(h.poll(4200), 'ota host nudge AABBCCDDEEFF fetch');
    assert.strictEqual(h.poll(9300), 'ota host nudge AABBCCDDEEFF fetch');    // unconfirmed: sent again
    h.onLine('  -> OK this node nudges AABBCCDDEEFF (fetch) up to 5 times', 9400);
    assert.strictEqual(h.poll(9500), null); assert.strictEqual(h.state, 'done'); assert(h.finished);
    // refusals end it with the node's reason
    const r = new C.Handover({ mid: m.mid, total: mota.length, now: 0 }); r.poll(0);
    assert.strictEqual(r.onLine('  -> ERR not signed by a trusted key (`ota key add <signer>`)', 1).level, 'err');
    assert(r.finished && /trusted key/.test(r.error));
    const o = new C.Handover({ mid: m.mid, total: mota.length, now: 0 }); o.poll(0);
    o.onLine(`ota host ${mid}`, 1); o.onLine('  -> Unknown OTA command. Type `ota help`.', 2);
    assert(!o.finished, 'one garbled reply is not proof the firmware lacks ota host');
    assert.strictEqual(o.poll(3), `ota host ${mid}`);                         // sent again
    o.onLine(`ota host ${mid}`, 4); o.onLine('  -> Unknown OTA command. Type `ota help`.', 5);
    assert(/cannot host/.test(o.error));
    const g = new C.Handover({ mid: m.mid, total: mota.length, now: 0 }); g.poll(0);
    g.onLine('  -> Unknown command', 1);                                      // the lone '\r' on older firmware
    assert.strictEqual(g.state, 'sent', 'a reply before our echo is not about our line');
    g.onLine(`\u0007ota host ${mid}`, 2); assert.strictEqual(g.onLine('  -> Unknown command', 3).level, 'err');
    assert.strictEqual(g.poll(4), `ota host ${mid}`);
    const v = new C.Handover({ mid: m.mid, total: mota.length, now: 0 }); v.poll(0); v.onRead(0, 100, 10);
    v.onLine(`  -> host: not hosting (last mid=${mid}: verification failed)`, 20); assert(/verification failed/.test(v.error));
    // a lost start line is sent again; a stalled copy fails
    const l = new C.Handover({ mid: m.mid, total: mota.length, startTries: 2, now: 0 }); l.poll(0);
    l.onLine('  -> host: not hosting. `ota host <mid8>` keeps a .mota from the folder', 3000);
    assert.strictEqual(l.poll(3100), `ota host ${mid}`);
    l.onRead(0, 100, 3200); assert.strictEqual(l.poll(3200 + 61000), null); assert(/stopped copying/.test(l.error));
  });
  await t('bootloader image (codec 5): region, marker, package, refusals', async () => {
    // synthetic 40 KB region: vector table + MOTABLDR marker with board / SoftDevice / version (OtaBlImage.h)
    const region = (board = 'heltec_t096', codecs = 0x34, features = 0x07, release = 0) => {
      const r = new Uint8Array(C.BL_SIZE).fill(0xff), dv = new DataView(r.buffer);
      dv.setUint32(0, 0x20040000, true); dv.setUint32(4, 0x000fcadd, true);
      const o = 0x90dc; r.set(new TextEncoder().encode('MOTABLDR'), o);
      dv.setUint16(o + 8, 3, true); dv.setUint16(o + 10, codecs, true); r[o + 12] = features; r[o + 13] = r[o + 14] = r[o + 15] = 0;
      dv.setUint16(o + 16, 0x0611, true); dv.setUint16(o + 18, release, true); dv.setUint32(o + 20, 0x000902, true);
      r.fill(0, o + 24, o + 48); r.set(new TextEncoder().encode(board), o + 24);
      return r;
    };
    // a .hex with the SoftDevice and the bootloader: only 0xF4000..0xFE000 is taken
    const hexOf = (segs) => {
      const lines = []; const rec = (a, t, d) => { const b = [d.length, (a >> 8) & 255, a & 255, t, ...d];
        const sum = (256 - (b.reduce((x, y) => x + y, 0) & 255)) & 255;
        lines.push(':' + [...b, sum].map((v) => v.toString(16).padStart(2, '0')).join('').toUpperCase()); };
      for (const [addr, data] of segs) for (let i = 0; i < data.length; i += 16) {
        const a = addr + i; rec(0, 4, [(a >>> 24) & 255, (a >>> 16) & 255]); rec(a & 0xffff, 0, [...data.subarray(i, i + 16)]); }
      rec(0, 1, []); return lines.join('\n');
    };
    const r = region();
    const hex = new TextEncoder().encode(hexOf([[0x1000, new Uint8Array(64).fill(0x11)], [C.BL_START, r]]));
    const got = C.bootloaderRegion(hex, 'bl_s140.hex');
    assert(got && eq(got, r), 'region from .hex');
    assert.strictEqual(C.bootloaderRegion(new TextEncoder().encode(hexOf([[0x26000, new Uint8Array(64)]])), 'app.hex'), null, 'an app .hex is no bootloader');
    const { bytes, manifest: m } = await C.buildBootloaderMota({ region: r, seed });
    assert.deepStrictEqual(await C.verifyMota(bytes), []);
    assert.strictEqual(m.codec, C.CODEC.BOOTLOADER); assert(m.full && m.signed);
    assert.strictEqual(m.imageSize, C.BL_SIZE); assert.strictEqual(m.payloadSize, C.BL_PAD + C.BL_SIZE);
    assert.strictEqual(m.bl.board, 'heltec_t096'); assert.strictEqual(m.bl.sd, 0x0611); assert.strictEqual(C.versionStr(m.fwVersion), '0.9.2');
    assert.strictEqual(m.targetId, new DataView((await C.sha256(new TextEncoder().encode('bl:heltec_t096'))).buffer).getUint32(0, true));
    assert(eq(bytes.subarray(m.payloadOff, m.payloadOff + 3), new Uint8Array(3)), 'pad');
    assert(eq(bytes.subarray(8 + 28, 8 + 60), await C.sha256(r)), 'image_hash is over the region, without the pad');
    assert(/^bootloader_heltec_t096_v0\.9\.2_[0-9A-F]{8}\.mota$/.test(C.suggestedName(m)), C.suggestedName(m));
    const rel = (await C.buildBootloaderMota({ region: region('heltec_t096', 0x34, 0x07, 0x0324), seed })).manifest;
    assert.strictEqual(C.blVersionStr(rel.bl), '0.9.2-mota3.2.4'); assert(/_v0\.9\.2-mota3\.2\.4_/.test(C.suggestedName(rel)));
    await assert.rejects(C.buildBootloaderMota({ region: r, seed: null }), /must be signed/);
    await assert.rejects(C.buildBootloaderMota({ region: region('heltec_t096', 0x14, 0x03), seed }), /does not name its board/);
    await assert.rejects(C.buildBootloaderMota({ region: region('heltec_t096', 0x30), seed }), /could not apply OTA/);
    await assert.rejects(C.buildBootloaderMota({ region: region('heltec_t096', 0x14), seed }), /next bootloader/);
    await assert.rejects(C.buildBootloaderMota({ region: region('heltec_t096', 0x05, 0x0a), seed }), /another OTAFIX fork/);
    const nomark = region(); nomark[0x90dc] = 0x58;
    await assert.rejects(C.buildBootloaderMota({ region: nomark, seed }), /no OTA marker/);
    const novec = region(); novec.fill(0xff, 0, 8);
    await assert.rejects(C.buildBootloaderMota({ region: novec, seed }), /vector table/);
  });
  console.log(fails ? `\n${fails} FAILED` : '\nall passed');
  process.exit(fails ? 1 : 0);
})();
