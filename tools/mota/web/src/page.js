/* page.js — UI + Web Serial for mota_push.html. Logic lives in mota_core.js. */
(function () {
  'use strict';
  const C = window.MotaCore.init({
    bsdiff: window.MeshCoreDetoolsBsdiff, pack: window.MeshCoreDetoolsPack, crle: window.MeshCoreDetoolsCrle,
    ed: window.nobleEd25519, subtle: window.crypto && window.crypto.subtle, lzma: window.MeshCoreLzmaEncoder,
  });
  const $ = (id) => document.getElementById(id);
  const S = C.SEEDER;

  // ---- environment ----
  const envProblems = [];
  if (!window.isSecureContext || !window.crypto || !window.crypto.subtle)
    envProblems.push('This page needs a secure context: open the file directly from disk (file://) or over https.');
  if (!('serial' in navigator))
    envProblems.push('This browser has no Web Serial. Use desktop Chrome or Edge. (You can still build and download a package.)');
  if (envProblems.length) { $('env').textContent = envProblems.join(' '); $('env').hidden = false; }

  // ---- log ----
  const logEl = $('log');
  function log(text, cls) {
    const line = document.createElement('div');
    const t = new Date().toTimeString().slice(0, 8);
    line.textContent = `${t}  ${text}`;
    if (cls) line.className = cls;
    const stick = logEl.scrollTop + logEl.clientHeight >= logEl.scrollHeight - 4;
    logEl.appendChild(line);
    while (logEl.childNodes.length > 800) logEl.removeChild(logEl.firstChild);
    if (stick) logEl.scrollTop = logEl.scrollHeight;
  }
  function flash(btn, text) {                 // short feedback on a button, then its own label again
    const orig = btn.dataset.label || (btn.dataset.label = btn.textContent);
    btn.textContent = text; clearTimeout(btn._t); btn._t = setTimeout(() => { btn.textContent = orig; }, 1500);
  }
  async function copyText(text) {
    try { await navigator.clipboard.writeText(text); return true; } catch (_) { /* no clipboard API here */ }
    const ta = document.createElement('textarea');   // fallback: select + execCommand (older / restricted contexts)
    ta.value = text; ta.style.position = 'fixed'; ta.style.opacity = '0';
    document.body.appendChild(ta); ta.select();
    let ok = false; try { ok = document.execCommand('copy'); } catch (_) { ok = false; }
    ta.remove(); return ok;
  }
  $('logcopy').addEventListener('click', async () => {
    const text = Array.from(logEl.children, (l) => l.textContent).join('\n');
    if (!text) { flash($('logcopy'), 'Empty'); return; }
    flash($('logcopy'), (await copyText(text + '\n')) ? 'Copied' : 'Copy failed');
  });
  $('logclear').addEventListener('click', () => { logEl.replaceChildren(); });
  function msg(el, text, kind) { el.textContent = text; el.className = 'msg ' + (kind || ''); el.hidden = !text; }

  // ---- delta worker (Blob URL so it also works from file://) ----
  let worker = null, jobs = new Map(), jobId = 0;
  try {
    worker = new Worker(URL.createObjectURL(new Blob([window.MOTA_WORKER_SRC], { type: 'text/javascript' })));
    worker.onmessage = (e) => { const j = jobs.get(e.data.id); if (!j) return; jobs.delete(e.data.id);
      e.data.error ? j.reject(new Error(e.data.error)) : j.resolve(e.data.patch); };
  } catch (e) { worker = null; }
  function wrap(patch) {
    if (!worker) return Promise.resolve(C.lzmaWrap(patch));
    return new Promise((resolve, reject) => { const id = ++jobId; jobs.set(id, { resolve, reject });
      worker.postMessage({ id, kind: 'lzma', from: patch.slice() }); });
  }
  function encode(kind, from, to) {
    if (!worker) return Promise.resolve(kind === 'in-place' ? C.encodeInPlace(from, to) : C.encodeSequential(from, to));
    return new Promise((resolve, reject) => { const id = ++jobId; jobs.set(id, { resolve, reject });
      worker.postMessage({ id, kind, from: from.slice(), to: to.slice() }); });
  }

  // ---- inputs ----
  const readFirmware = async (file) => C.readFirmwareFile(new Uint8Array(await file.arrayBuffer()), file.name);
  let seed = null, pubHex = '', keyRun = 0;
  async function updateKey() {
    const run = ++keyRun, old = seed;
    seed = null; pubHex = ''; $('pub').hidden = true;
    const v = $('key').value.trim();
    let error = '';
    if (v) try { seed = C.parseSeed(v); } catch (e) { error = e.message; }
    // a package built with another key (or without one) no longer matches the form; a ready .mota keeps its signature
    if (pkg && !pkg.ready && !(seed && old && C.equal(seed, old)) && (seed || old)) dropPackage();
    if (v && !error) {
      const pub = C.toHex(await C.publicKey(seed));
      if (run !== keyRun) return;                             // the field changed meanwhile: that run shows its own key
      pubHex = pub;
      $('pub').innerHTML = ''; $('pub').append('Signer public key: ');
      const c = document.createElement('code'); c.textContent = pub; $('pub').append(c);
    } else if (error) $('pub').textContent = 'Signing key: ' + error;
    $('pub').hidden = !v; refresh();
  }
  $('key').addEventListener('input', updateKey);
  $('keyload').addEventListener('click', (e) => { e.preventDefault(); if (!building) $('keyfile').click(); });
  $('keyfile').addEventListener('change', async () => {
    const f = $('keyfile').files[0]; if (!f || building) return;
    const text = new TextDecoder().decode(new Uint8Array(await f.arrayBuffer())).trim();
    $('keyfile').value = ''; if (building) return;
    $('key').value = text; updateKey();
  });
  $('keygen').addEventListener('click', async (e) => {
    e.preventDefault(); if (building) return;
    const s = crypto.getRandomValues(new Uint8Array(32)), pub = C.toHex(await C.publicKey(s));
    if (building) return;
    download(new Blob([C.toHex(s).toLowerCase() + '\n']), 'mota_signing.key');
    download(new Blob([pub.toLowerCase() + '\n']), 'mota_signing.key.pub');
    $('key').value = C.toHex(s).toLowerCase(); updateKey();
    log('Created a new signing key (saved as mota_signing.key / .pub). Keep the .key file private.', 'ok');
  });

  // ---- build ----
  // pkg  = the package built from the form (what Download gives); null as soon as an input changes
  // live = the package the USB node serves; requests, hand-over and progress are always about this one
  let pkg = null, live = null;   // { bytes, m, name, ready }
  let attachFailed = false;      // `ota folder on` did not work out: Start serving tries again
  const servable = (p) => p && p.m.blockCount <= C.MAX_SERVE_BLOCKS;
  /** What Start serving would do now: the package to serve, or null when there is nothing to do. */
  function nextToServe() {
    if (stopping) return null;
    if (servable(pkg) && pkg !== live && !nudger && !handover) return pkg;
    return serving && attachFailed ? live : null;
  }
  function dropPackage() { pkg = null; $('summary').hidden = true; msg($('buildmsg'), ''); refresh(); }
  function refresh() {
    const conn = !!port, other = serving && pkg !== live;
    for (const id of ['fw', 'base', 'ptype', 'compress', 'key']) $(id).disabled = building;   // the build reads them
    $('build').disabled = !$('fw').files[0] || building;
    $('dl').disabled = !pkg;
    $('serve').disabled = !conn || !nextToServe();
    $('serve').textContent = other && servable(pkg) ? 'Serve the new package' : 'Start serving';
    msg($('servenote'), !other ? '' : `The USB node still serves ${live.name}.` + (!servable(pkg) ? ' To send requests for it, build or choose the same package again.'
      : nudger || handover ? ' Wait until the requests are sent (or click Stop requests) to switch to the new package.'
      : ' Click Serve the new package to switch; a node that is still fetching the old one then stops.'), 'warn');
    $('nudge').disabled = $('handover').disabled =              // not before the node confirmed the folder
      !(conn && serving && !stopping && !other && !attachFailed && !checked && live.m.signed) || !!nudger || !!handover;
    const shown = pkg || live;                                // the key the nodes must trust for this package
    $('signerhint').textContent = shown && shown.m.signed ? C.toHex(shown.m.signer) : pubHex || '<your signing public key>';
    $('stopnudge').disabled = !nudger;
    $('stopserve').disabled = !(conn && serving) || !!stopping;
    $('disconnect').disabled = !conn; $('connect').disabled = conn || !('serial' in navigator);
    $('cmd').disabled = $('send').disabled = !conn;
  }
  ['fw', 'base', 'ptype', 'compress'].forEach((id) => $(id).addEventListener('change', dropPackage));
  let building = false;
  $('build').addEventListener('click', async () => {
    building = true; refresh(); const t0 = performance.now();
    try {
      const fwFile = $('fw').files[0];
      // a bootloader .hex / update .uf2 (data in 0xF4000..0xFE000) becomes a bootloader image package (codec 5)
      const blRegion = /\.(hex|uf2)$/i.test(fwFile.name)
        ? C.bootloaderRegion(new Uint8Array(await fwFile.arrayBuffer()), fwFile.name) : null;
      const fw = blRegion ? {} : await readFirmware(fwFile);
      if (!fw.mota && $('key').value.trim() && !seed) throw new Error('the signing key is not valid: correct it, or empty the field for an unsigned package');
      let bytes, baseIdent = null;
      if (blRegion) {
        if ($('base').files[0]) throw new Error('a bootloader is always sent whole: leave "Firmware installed on the node" empty');
        ({ bytes } = await C.buildBootloaderMota({ region: blRegion, seed }));
        const p = await C.verifyMota(bytes);
        if (p.length) throw new Error('self-check failed: ' + p.join('; '));
      } else if (fw.mota) {
        bytes = fw.mota;
        const p = await C.verifyMota(bytes);
        if (p.length) throw new Error('.mota does not verify: ' + p.join('; '));
      } else {
        let base = null;
        if ($('base').files[0]) {
          const b = await readFirmware($('base').files[0]);
          if (!b.image) throw new Error('installed firmware must be a .bin or .hex');
          base = b.image;
        }
        let ptype = $('ptype').value;
        if (ptype === 'auto') ptype = fw.family === 'nrf52' ? 'in-place' : 'sequential';
        msg($('buildmsg'), base ? `Computing ${ptype} delta… (an nRF52 in-place delta can take a minute)` : 'Building…');
        ({ bytes, baseIdent } = await C.buildMota({ image: fw.image, base, patchType: ptype, seed, encode, wrap,
          compress: $('compress').value, family: fw.family }));
        const p = await C.verifyMota(bytes);
        if (p.length) throw new Error('self-check failed: ' + p.join('; '));
      }
      const m = C.parseMota(bytes);
      pkg = { bytes, m, name: C.suggestedName(m), ready: !!fw.mota };
      if (live && serving && C.equal(live.bytes, bytes)) { live.ready = pkg.ready; pkg = live; }   // the same again: nothing to switch
      showSummary(m, bytes.length, (performance.now() - t0) / 1000, { appBase: fw.appBase || 0, baseIdent });
    } catch (e) { pkg = null; $('summary').hidden = true; msg($('buildmsg'), e.message, 'err'); }
    building = false; refresh();
  });
  const hex8 = (v) => v.toString(16).toUpperCase().padStart(8, '0');
  function showSummary(m, size, secs, { appBase, baseIdent }) {
    const kind = m.codec === C.CODEC.BOOTLOADER ? 'Bootloader (nRF52)' : m.codec === C.CODEC.FULL ? 'Full image' : m.codec === C.CODEC.SEQUENTIAL ? 'Delta, sequential (ESP32)'
      : m.codec === C.CODEC.SEQUENTIAL_LZMA ? 'Delta, sequential + LZMA (ESP32)'
      : m.codec === C.CODEC.INPLACE_LZMA ? 'Delta, in-place + LZMA (nRF52)' : 'Delta, in-place (nRF52)';
    const rows = [
      m.codec === C.CODEC.BOOTLOADER
        ? ['Update', `${kind} ${m.bl ? C.blVersionStr(m.bl) : '?'} for board ${m.bl ? m.bl.board : '?'}${m.bl ? ', ' + C.sdStr(m.bl.sd) : ''}`]
        : ['Update', `${kind}, v${C.versionStr(m.fwVersion)} for ${m.hwId || '?'}`],
      ['Target id', '0x' + m.targetId.toString(16).toUpperCase().padStart(8, '0')],
      ['Size', `${size.toLocaleString()} B (${m.blockCount} blocks, ≈${C.dataPackets(m.payloadSize).toLocaleString()} data packets)`],
      ['Update id (mid)', C.toHex(m.mid)],
      ...(m.full ? [] : [['Only for node running', `this fw ${C.toHex(m.baseHash.subarray(0, 4))}  (check with \`ota\` on the node)`]]),
      ['Signed by', m.signed ? C.toHex(m.signer) : 'not signed'],
      ['File', pkg.name],
    ];
    const dl = $('summary'); dl.innerHTML = '';
    for (const [k, v] of rows) { const dt = document.createElement('dt'), dd = document.createElement('dd'); dt.textContent = k; dd.textContent = v; dl.append(dt, dd); }
    dl.hidden = false;
    const warn = [];
    if (!m.full) warn.push(`This delta installs only on a node whose \`ota\` shows "this fw ${C.toHex(m.baseHash.subarray(0, 4))}". A node running other firmware cannot install it.`);
    if (!servable({ m })) warn.push(`Too large to serve from this page: a node offers a package of at most ${C.MAX_SERVE_BLOCKS} blocks. Choose the firmware installed on the node to build a delta, or install this firmware by USB.`);
    if (baseIdent && baseIdent.targetId !== m.targetId) warn.push(`The installed firmware is another build target (0x${hex8(baseIdent.targetId)}, the new one is 0x${hex8(m.targetId)}), for example another role. A node only takes updates for the target it runs, so it ignores the request for this one. Check that you chose the right files.`);
    if (!m.signed) warn.push('Not signed: a node only acts on an update request for a package signed by a key it trusts. Add your signing key and build again.');
    if (m.codec === C.CODEC.SEQUENTIAL_LZMA) warn.push('LZMA-compressed: only nodes running firmware with LZMA support fetch it (older OTA firmware ignores it). For older nodes choose Compression: Off.');
    if (m.codec === C.CODEC.INPLACE_LZMA) warn.push('LZMA-compressed: only nRF52 nodes whose bootloader can unpack it fetch it (`ota self` lists codecs=0x14 or 0x34). Others ignore it: for them choose Compression: Off.');
    const ip = m.codec === C.CODEC.INPLACE || m.codec === C.CODEC.INPLACE_LZMA;
    const max = C.nrf52Limits(appBase);
    if (ip && size > max.high) warn.push(`Larger than the nRF52 staging area (${max.high.toLocaleString()} B even on a repeater or sensor): no node can install it. Update in two steps via a version in between, or by USB/BLE.`);
    else if (ip && size > max.low) warn.push(`Larger than the normal nRF52 staging area (${max.low.toLocaleString()} B): only a repeater or sensor node whose bootloader supports high staging can install it (\`ota\` shows "bl:apply+resume+high", up to ${max.high.toLocaleString()} B). A room server or a node with an older bootloader cannot.`);
    if (m.codec === C.CODEC.BOOTLOADER) warn.push(`Bootloader update: only a repeater or sensor whose bootloader can install it fetches it (\`ota self\` shows "bootloader <version> ${m.bl ? m.bl.board : '<board>'}" and codecs=0x34), and it is never installed automatically. The update request only downloads it; then run \`ota install\` on the node (local or remote admin). Test it on one node you can reach by USB first.`);
    msg($('buildmsg'), warn.length ? warn.join(' ') : `Built and self-checked in ${secs.toFixed(1)} s.`, warn.length ? 'warn' : 'ok');
  }
  function download(blob, name) {
    const a = document.createElement('a'); a.href = URL.createObjectURL(blob); a.download = name; a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 2000);
  }
  $('dl').addEventListener('click', () => pkg && download(new Blob([pkg.bytes]), pkg.name));

  // ---- serial link ----
  let port = null, reader = null, writer = null, writeChain = Promise.resolve(), parser = null;
  let core = null, serving = false, nudger = null, tick = null, served = null, handover = null, hoTick = null;
  let stopping = 0;              // Stop serving was clicked (when), until the node confirmed `ota folder off`
  let stopped = null;            // the package that was being served when it was stopped: starting it again goes on counting
  let hosted = null;             // the package the USB node holds itself after a hand-over
  let reattach = 0;                                           // automatic `ota folder on` after the node detached
  function write(bytes) { const w = writer; writeChain = writeChain.then(() => w && w.write(bytes)).catch(() => {}); return writeChain; }
  // Replies larger than the node's serial RX buffer are written in slices with a short pause: on ESP32-S3
  // native USB (HWCDC, e.g. Heltec V4) the default RX buffer is 256 bytes and overflowing bytes are dropped,
  // so a 1 KB block reply arrived corrupted and the node silently skipped sending that block.
  // A reply that fits that buffer whole (the node reads 192-byte chunks: 197-byte frames) goes out in ONE write:
  // the pause between slices is a timer, and a hidden browser tab throttles timers to about one per second,
  // which is longer than the node waits for a reply — serving would stall as soon as the tab is in the
  // background. Only larger frames (older firmware asking for 1 KB at a time) are still sliced.
  const SLICE = 128, SLICE_GAP_MS = 4, WHOLE_MAX = 240;
  function writePaced(bytes) {
    if (bytes.length <= WHOLE_MAX) return write(bytes);
    const w = writer;
    writeChain = writeChain.then(async () => {
      for (let o = 0; o < bytes.length && w; o += SLICE) {
        await w.write(bytes.subarray(o, o + SLICE));
        if (o + SLICE < bytes.length) await new Promise((res) => setTimeout(res, SLICE_GAP_MS));
      }
    }).catch(() => {});
    return writeChain;
  }
  // flush: a lone '\r' first, so stray bytes in the node's line buffer become their own (failed) line instead of
  // a prefix of this command. Only on a RE-send (after "Unknown command"): firmware without the empty-line fix
  // answers the lone '\r' with "Unknown command" too (CheckedCommand / Handover only count a reply that follows
  // the echo of our own line), and older room-server / sensor consoles would glue it onto the command.
  function writeLine(text, flush = false) {
    log('> ' + text);
    return write(new TextEncoder().encode((flush ? '\r' : '') + text + '\r\n'));
  }

  // Console lines share the wire with the node's seeder requests. While the node waits for a seeder reply it
  // drains and skips every other byte on its serial input (MotaSourceSerial::txn), so a console line that
  // arrives then is lost or cut in half. Write console lines only after the seeder traffic has been quiet.
  const QUIET_MS = 800;
  let lastReqAt = 0, consoleQ = [], linkTick = null, lastPump = 0;
  const STOP_WAIT_MS = 3000;
  const SLEPT_MS = 120000;     // more than a hidden tab's throttled timers (about one per minute)
  const quiet = () => parser && !parser.inFrame && Date.now() - lastReqAt >= QUIET_MS;
  function queueLine(text) { consoleQ.push(text); pumpConsole(); }
  function pumpConsole() {
    // This computer slept: the node got no answers meanwhile and has detached the folder, and its notice may be
    // lost. Attaching an attached folder again is harmless.
    const now = Date.now(), slept = lastPump && now - lastPump > SLEPT_MS;
    lastPump = now;
    if (slept && serving && !checked) { log('This computer was asleep; attaching the folder again.'); folderOn(); return; }
    // Not confirmed yet, perhaps because the link never got quiet enough for the command: stop answering. The node
    // then gives up its reads, which leaves room for the command (and it detaches the folder by itself).
    if (stopping && now - stopping > STOP_WAIT_MS) core = null;
    if (!writer || !quiet()) return;
    if (consoleQ.length) { writeLine(consoleQ.shift()); return; }
    if (checked) {
      const line = checked.poll(Date.now());
      if (line) writeLine(line, checked.sent > 1);
      else if (checked.state === 'failed') { checkedFailed(); }
    }
  }
  // `ota folder on` is checked: re-sent if the node did not take it, reported if it never does.
  let checked = null;
  function folderOn() { checked = new C.CheckedCommand({ text: 'ota folder on', ok: /OK folder attached/ }); pumpConsole(); refresh(); }
  // Stop serving: `ota folder off`, checked the same way. The page goes on answering until the node confirms it, so
  // the command does not get lost in a read that waits for its reply.
  function stopServing() {
    if (nudger) { log('Stopped sending requests.'); stopNudging(); }
    if (handover) {
      const has = handover.state === 'hosting';
      endHandover();
      msg($('hostmsg'), has ? 'Stopped before all requests were handed over. The USB node has the update.'
        : 'Stopped before the USB node had the whole update; it was not handed over.', 'warn');
    }
    stopping = Date.now();
    checked = new C.CheckedCommand({ text: 'ota folder off', ok: /OK folder detached/ });
    $('progtext').textContent = 'Stopping…';
    pumpConsole(); refresh();
  }
  $('stopserve').addEventListener('click', stopServing);
  /** The node no longer offers the folder (or does not answer: then it notices by itself that we are silent). */
  function servingStopped(confirmed) {
    if (nudger) stopNudging();
    if (handover) { endHandover(); msg($('hostmsg'), ''); }
    const n = served.size, all = live.m.blockCount, held = hosted && C.equal(hosted.bytes, live.bytes);
    $('progress').style.width = Math.round(100 * n / all) + '%';
    $('progtext').textContent = `Stopped; ${n} of ${all} blocks were read by the mesh.`
      + (held ? ' The USB node has its own copy and still serves it: `ota host drop` on that node ends that.'
        : ' A node that was fetching keeps what it has and goes on when the update is served again.');
    if (confirmed) log('Stopped serving.', 'ok');
    else log('The USB node did not confirm `ota folder off`. This page no longer answers it, so it stops offering the update by itself within about a minute.', 'err');
    stopped = live; stopping = 0; checked = null; serving = false; core = null; live = null; attachFailed = false; refresh();
  }
  function checkedFailed() {
    if (stopping) { servingStopped(false); return; }
    log('The USB node did not accept `ota folder on`. Check that it runs OTA firmware with folder support, then click Start serving again.', 'err');
    checked = null; attachFailed = true; refresh();
  }
  let stats = null, lastManifestNote = 0, lastBlockAt = 0;
  function resetStats() { stats = { manifest: 0, leaves: 0, blocks: 0 }; }

  $('connect').addEventListener('click', async () => {
    try {
      port = await navigator.serial.requestPort();
      await port.open({ baudRate: +$('baud').value, bufferSize: 8192 });
      writer = port.writable.getWriter(); parser = new C.WireParser();
      $('dot').classList.add('on'); $('conn').textContent = 'Connected';
      log('Connected to the USB node.', 'ok'); consoleQ = []; lastPump = 0; linkTick = setInterval(pumpConsole, 100); refresh(); readLoop();
    } catch (e) { port = null; if (e.name !== 'NotFoundError') log('Connect failed: ' + e.message, 'err'); refresh(); }
  });
  async function readLoop() {
    while (port && port.readable) {
      reader = port.readable.getReader();
      try {
        for (;;) {
          const { value, done } = await reader.read();
          if (done) break;
          for (const ev of parser.feed(value)) onWire(ev);
        }
      } catch (e) { if (port) log('Serial read error: ' + e.message, 'err'); }
      finally { try { reader.releaseLock(); } catch (e) {} }
      if (!port) break;
    }
  }
  function onWire(ev) {
    if (ev.type === 'line') {
      log(ev.text, 'dev');
      // The node gave up on us (it got no reply for a while, e.g. this computer slept) and detached the folder.
      // We are evidently back, so attach again — a few times at most, then leave it to the user.
      if (checked) {
        const r = checked.onLine(ev.text, Date.now());
        if (r === 'ok') { checked = null; if (stopping) servingStopped(true); else refresh(); }
        else if (r === 'retry') log('The USB node did not take the command (stray bytes in its input); sending it again.', 'err');
        else if (r === 'failed') checkedFailed();
      } else if (serving && /OK folder detached/.test(ev.text)) servingStopped(true);   // typed by the user
      if (attachFailed && serving && /OK folder attached/.test(ev.text)) { attachFailed = false; refresh(); }   // a late answer
      if (serving && /OTA folder detached/.test(ev.text)) {
        if (stopping) servingStopped(true);
        else if (reattach++ < 3) { log('The USB node had stopped serving (no reply from this page); attaching again.', 'err'); folderOn(); }
        else {
          log('The USB node keeps detaching the folder. Check the USB connection, then click Start serving again.', 'err');
          attachFailed = true; refresh();
        }
      }
      if (nudger) nudger.onLine(ev.text, Date.now());
      if (handover) {                                         // an error is logged once, when the hand-over ends
        const note = handover.onLine(ev.text, Date.now());
        if (note && note.level !== 'err') log(note.text, note.level === 'info' ? '' : note.level);
        handoverTick();
      }
      return;
    }
    if (ev.type !== 'req') return;
    lastReqAt = Date.now();
    if ($('verbose').checked) log(`seeder ${['', 'COUNT', 'DESCRIBE', 'READ'][ev.op] || 'op ' + ev.op} ${C.toHex(ev.args)}`, 'dev');
    if (nudger) { const note = nudger.onRequest(ev.op, ev.args); if (note) log(note, 'ok'); }
    if (!core) return;                                        // not serving: let the node time out
    const r = core.handle(ev.op, ev.args);
    if (!r) return;
    writePaced(C.encodeResponse(ev.op, r[0], r[1]));
    if (ev.op === S.OP_READ && r[0] === S.OK) trackRead(ev.args);
  }
  function trackRead(args) {
    if (stopping) return;
    const off = args[1] | (args[2] << 8) | (args[3] << 16) | (args[4] << 24), len = args[5] | (args[6] << 8), m = live.m;
    if (handover && (handover.state === 'sent' || handover.state === 'importing')) {   // the USB node copying it
      handover.onRead(off, len, Date.now());
      $('progress').style.width = handover.pct + '%';
      $('progtext').textContent = `Copying the update to the USB node: ${handover.pct}%.`;
      return;
    }
    if (off + len <= m.payloadOff) {
      if (off < m.leavesOff) {
        stats.manifest++;
        if (nudger && Date.now() - lastManifestNote > 15000) {
          lastManifestNote = Date.now();
          log('A node is reading this update\'s manifest (it checks the signature before fetching blocks).', 'ok');
        }
      } else stats.leaves++;
      showStats(); return;
    }
    stats.blocks++; lastBlockAt = Date.now();
    for (let b = Math.floor(Math.max(0, off - m.payloadOff) / 1024); b * 1024 < off + len - m.payloadOff && b < m.blockCount; b++) served.add(b);
    const pct = Math.round(100 * served.size / m.blockCount);
    $('progress').style.width = pct + '%';
    $('progtext').textContent = `${served.size} of ${m.blockCount} blocks read by the mesh (${pct}%). A block is read again for each node that asks for it.`;
    showStats();
  }
  function showStats() {
    $('stats').textContent = `Reads by the USB node: manifest ${stats.manifest}, leaves ${stats.leaves}, blocks ${stats.blocks}.`;
  }

  $('serve').addEventListener('click', async () => {
    const next = nextToServe(); if (!next) return;
    if (!serving || next !== live) {
      const again = !serving && stopped && C.equal(stopped.bytes, next.bytes);     // stopped, now goes on: keep the count
      live = next; core = new C.SeederCore([live.bytes]); stopped = null;
      if (!again) { served = new Set(); lastBlockAt = 0; resetStats(); $('progress').style.width = '0%'; }
      showStats();
      $('progtext').textContent = 'Serving; waiting for the mesh to ask for blocks.';
      msg($('hostmsg'), '');
    }
    serving = true; attachFailed = false; reattach = 0;
    folderOn();
    log(`Serving ${live.name} (mid ${C.toHex(live.m.mid)}).`, 'ok'); refresh();
  });

  $('nudge').addEventListener('click', () => {
    let prefixes;
    try { prefixes = C.parseTargets($('targets').value); } catch (e) { log(e.message, 'err'); return; }
    if (!prefixes.length) { log('Enter at least one node public key.', 'err'); return; }
    nudger = new C.Nudger({ prefixes, mid: live.m.mid, install: $('install').checked, payloadOff: live.m.payloadOff,
      othersFetching: lastBlockAt > 0 && Date.now() - lastBlockAt < 600000,
      retryMs: Math.max(10, +$('retry').value || 120) * 1000, maxTries: Math.max(1, +$('tries').value || 5), now: Date.now() });
    nudger.catalogSeen = true;                                // the node already has the catalogue (we are serving)
    log(`Requesting the update on ${prefixes.length} node(s).`);
    tick = setInterval(nudgeTick, 500); renderTargets(); refresh();
  });
  function nudgeTick() {
    if (!nudger || !writer) return;
    if (!checked && !consoleQ.length && quiet()) { const line = nudger.poll(Date.now()); if (line) writeLine(line); }
    renderTargets();
    if (nudger.finished(Date.now())) {
      const lost = nudger.t.filter((t) => !t.confirmed).length, seen = nudger.fetching && nudger.stopOnFetch;
      log(!seen && lost === nudger.t.length ? 'The USB node confirmed none of the requests. Check the USB connection.'
        : nudger.fetching ? 'The mesh is fetching the update. Keep this page open until the nodes have it.'
          + (nudger.stopOnFetch ? '' : ' All requests are sent; this page cannot see which nodes fetch, so check `ota status` on each node.')
        : 'Stopped sending requests: no node started fetching. Check the setup on the node (ota key / ota config push).'
          + (served.size ? ' Blocks were read earlier, so it may also have the update already: see `ota status` on it.' : ''),
        seen || (nudger.fetching && lost < nudger.t.length) ? 'ok' : 'err');
      if (!seen && lost && lost < nudger.t.length) log(`The USB node did not confirm the requests for ${lost} of the nodes: they were probably not sent. Check the USB connection and send them again.`, 'err');
      stopNudging();
    }
  }
  function stopNudging() { clearInterval(tick); tick = null; renderTargets(); nudger = null; refresh(); }
  $('stopnudge').addEventListener('click', () => { log('Stopped sending requests.'); stopNudging(); });

  // ---- hand the package over to the USB node (`ota host`): it keeps it, serves it and nudges by itself ----
  $('handover').addEventListener('click', () => {
    let prefixes;
    try { prefixes = C.parseTargets($('targets').value); } catch (e) { log(e.message, 'err'); return; }
    handover = new C.Handover({ mid: live.m.mid, total: live.bytes.length, prefixes, install: $('install').checked, now: Date.now() });
    log(`Handing the update over to the USB node${prefixes.length ? ` (it will request it on ${prefixes.length} node(s))` : ''}.`);
    msg($('hostmsg'), 'Copying the update to the USB node. Keep the page open until this says you can disconnect.', '');
    hoTick = setInterval(handoverTick, 300); refresh();
  });
  function handoverTick() {
    if (!handover || !writer) return;
    if (!checked && !consoleQ.length && quiet()) {
      const line = handover.poll(Date.now());
      if (line) writeLine(line, handover.tries > 1 && !line.startsWith('ota host nudge'));   // re-sent start line
    }
    if (handover.state === 'hosting' || handover.state === 'done') {
      hosted = live;
      $('progress').style.width = '100%';
      $('progtext').textContent = 'The USB node holds the update and serves it to the mesh.';
    }
    if (!handover.finished) return;
    if (handover.state === 'done') {
      const n = handover.t.length, ok = handover.t.filter((t) => t.confirmed).length;
      const text = 'Done: the USB node keeps the update and serves it' + (n ? ` and requests it on ${ok} of ${n} node(s) itself` : '')
        + '. You can disconnect this computer now. Check with `ota host` on the node.';
      log(text, 'ok'); msg($('hostmsg'), text, 'ok');
    } else {
      log(handover.error, 'err'); msg($('hostmsg'), handover.error, 'err');
    }
    endHandover(); refresh();
  }
  function endHandover() { clearInterval(hoTick); hoTick = null; handover = null; }
  function renderTargets() {
    if (!nudger) return;
    const tb = $('ttable').querySelector('tbody'); tb.innerHTML = '';
    for (const t of nudger.t) {
      const tr = document.createElement('tr');
      const state = nudger.state(t, Date.now());
      [t.prefix, t.sent, t.confirmed, state].forEach((v, i) => { const td = document.createElement('td'); td.textContent = v; if (!i) td.className = 'mono'; tr.append(td); });
      tb.append(tr);
    }
    $('ttable').hidden = false;
  }

  async function disconnect() {
    const p = port;
    if (nudger) stopNudging();
    checked = null; stopping = 0; stopped = hosted = null;
    if (handover) {                                         // disconnected mid-copy: the node gives up by itself
      if (handover.state !== 'hosting') msg($('hostmsg'), 'Disconnected before the USB node had the whole update; it was not handed over.', 'warn');
      endHandover();
    }
    clearInterval(linkTick); linkTick = null; consoleQ = [];
    if (serving && writer) {
      for (let i = 0; i < 30 && !quiet(); i++) await new Promise((r) => setTimeout(r, 100));   // up to 3 s for a gap
      await writeLine('ota folder off'); await new Promise((r) => setTimeout(r, 300));
    }
    serving = false; core = null; live = null; attachFailed = false; port = null;
    try { if (reader) await reader.cancel(); } catch (e) {}
    try { if (writer) { await writeChain; writer.releaseLock(); } } catch (e) {}
    writer = null;
    try { if (p) await p.close(); } catch (e) {}
    $('dot').classList.remove('on'); $('conn').textContent = 'Not connected'; log('Disconnected.'); refresh();
  }
  $('disconnect').addEventListener('click', disconnect);
  if ('serial' in navigator) navigator.serial.addEventListener('disconnect', (e) => { if (port && e.target === port) { log('USB node unplugged.', 'err'); disconnect(); } });
  window.addEventListener('beforeunload', (e) => { if (serving) { e.preventDefault(); e.returnValue = ''; } });
  // The page really closes: stop the node from offering a folder nobody answers for. Best effort (the browser may
  // drop the write); the node also notices by itself within about 45 s (SerialMotaSource::keepalive). The leading
  // '\r' keeps bytes already in the node's line buffer out of the command. No quiet gap: there is no time to wait.
  window.addEventListener('pagehide', () => {
    if (serving && writer) writer.write(new TextEncoder().encode('\rota folder off\r\n')).catch(() => {});
  });

  // Command history: arrow up / down, like a terminal. Only in memory, never stored: a command can hold a password.
  const history = []; let histPos = 0, draft = '';             // histPos === history.length: the line being typed
  function sendCmd() {
    const v = $('cmd').value.trim(); if (!v || !writer) return;
    queueLine(v); $('cmd').value = '';
    if (history[history.length - 1] !== v) history.push(v);
    if (history.length > 100) history.shift();
    histPos = history.length; draft = '';
  }
  function browseHistory(step) {
    const to = histPos + step, el = $('cmd');
    if (to < 0 || to > history.length) return;
    if (histPos === history.length) draft = el.value;
    histPos = to; el.value = to === history.length ? draft : history[to];
    el.setSelectionRange(el.value.length, el.value.length);
  }
  $('send').addEventListener('click', sendCmd);
  $('cmd').addEventListener('keydown', (e) => {
    if (e.key === 'Enter') sendCmd();
    else if ((e.key === 'ArrowUp' || e.key === 'ArrowDown') && !e.shiftKey && !e.altKey && !e.ctrlKey && !e.metaKey) {
      e.preventDefault(); browseHistory(e.key === 'ArrowUp' ? -1 : 1);
    }
  });
  refresh();
})();
