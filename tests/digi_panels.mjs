// FT8 / FT4 and JS8 panels in a real browser (node + Playwright): what they
// send to the radio. Both pages are served from the source tree; send() and the
// audio sink are recorded, no radio and no server. Run by tests/test_digi_panels.py.
//   node tests/digi_panels.mjs --probe      exit 3 = no Playwright / Chromium
//   node tests/digi_panels.mjs web|web-standalone
import fs from 'node:fs';
import http from 'node:http';
import path from 'node:path';
import { createRequire } from 'node:module';
import { execSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const RES = path.join(ROOT, 'resources');
const FT8TS = path.join(RES, 'ft8ts/dist/ft8ts.mjs');

function loadPlaywright() {
  const dirs = [import.meta.url];
  try { dirs.push(path.join(execSync('npm root -g', { encoding: 'utf8' }).trim(), 'x.js')); } catch {}
  for (const d of dirs) for (const m of ['playwright', 'playwright-core']) {
    try { const p = createRequire(d)(m); if (process.env.WFWEB_CHROMIUM || fs.existsSync(p.chromium.executablePath())) return p; } catch {}
  }
  return null;
}
const pw = loadPlaywright();
if (process.argv.includes('--probe')) process.exit(pw && fs.existsSync(FT8TS) ? 0 : 3);
const fork = process.argv[2] || 'web';
const server = fork === 'web';

const TYPES = { '.html': 'text/html', '.js': 'text/javascript', '.mjs': 'text/javascript', '.css': 'text/css', '.wasm': 'application/wasm', '.json': 'application/json' };
const httpd = http.createServer((req, res) => {
  const p = decodeURIComponent(new URL(req.url, 'http://x').pathname).replace(/^\/$/, '/index.html');
  for (const f of [path.join(RES, fork, p), path.join(RES, 'web-shared', p), path.join(RES, 'web-standalone', p), path.join(RES, 'ft8ts/dist', p)])
    if (f.startsWith(RES) && fs.existsSync(f) && fs.statSync(f).isFile()) {
      res.writeHead(200, { 'content-type': TYPES[path.extname(f)] || 'application/octet-stream' });
      return fs.createReadStream(f).pipe(res);
    }
  res.writeHead(404); res.end();
});
await new Promise(r => httpd.listen(0, '127.0.0.1', r));
const URL_ = `http://127.0.0.1:${httpd.address().port}/`;

let failed = 0, checks = 0;
function check(ok, what, extra) {
  checks++;
  if (!ok) { failed++; console.log(`FAIL [${fork}] ${what}` + (extra === undefined ? '' : ' - ' + JSON.stringify(extra))); }
}
const sleep = ms => new Promise(r => setTimeout(r, ms));

const running = await pw.chromium.launch({ executablePath: process.env.WFWEB_CHROMIUM || undefined, args: ['--autoplay-policy=no-user-gesture-required'] });

// A page with the rig on 20 m USB, its commands recorded in window.sent.
async function newPage(browser, stored) {
  const ctx = await browser.newContext();
  const page = await ctx.newPage();
  page.on('pageerror', e => { if (process.env.VERBOSE) console.log('pageerror', e.message); });
  if (process.env.VERBOSE) page.on('console', m => console.log('  |', m.text().slice(0, 200)));
  await page.addInitScript(s => {
    for (const k in s) if (localStorage.getItem(k) === null) localStorage.setItem(k, s[k]);
    // No sound card needed: the audio runs against the clock.
    const Ctx = window.AudioContext;
    window.AudioContext = class extends Ctx { constructor(o) { super(Object.assign({}, o, { sinkId: { type: 'none' } })); } setSinkId() { return Promise.resolve(); }
      // blocked = a browser that has seen no tap yet (Playwright's own calls count as one)
      get state() { return window.blocked && super.state !== 'closed' ? 'suspended' : super.state; }
      resume() { if (window.blocked && !window.tapped) return new Promise(() => {}); window.blocked = false; return super.resume(); } };
    window.addEventListener('pointerdown', () => { window.tapped = true; }, true);
    if (window.WebSocket) window.WebSocket = class { constructor() { this.readyState = 0; } send() {} close() {} };
  }, stored || {});
  await page.goto(URL_);
  await page.waitForFunction(() => window.ft8tsLib && window.toggleJs8Bar, null, { timeout: 30000 });
  await page.evaluate(() => {
    window.sent = [];
    send = o => { window.sent.push(Object.assign({ at: Date.now() }, o)); };
    txAudioReady = () => true;
    window.audioFrames = 0;
    sendTxAudio = () => { window.audioFrames++; };
    currentFreq = vfoAFreq = 14250000; currentMode = 'LSB';
    window.App.callsign.set('W1AW');
    document.getElementById('digiGrid').value = 'FN31';
    document.getElementById('digiMyCall').value = 'W1AW';
  });
  return page;
}
const sent = page => page.evaluate(() => window.sent.splice(0));
const cmds = l => l.map(c => c.cmd + (c.value !== undefined ? '=' + c.value : ''));

// Open the FT8 panel as the bottom bar does and let the "radio" follow.
async function openDigi(page) {
  await page.evaluate(() => { toggleDigiBar(); currentFreq = vfoAFreq = 14074000; currentMode = 'USB'; });
}
const armed = page => page.evaluate(() => ({ en: digiTxEnabled, armed: digiTxArmed, act: digiTxActive, q: digiTxQueued }));
// Start a real transmission now (whatever the slot) and wait until the radio is keyed.
async function transmit(page, msg) {
  await page.waitForFunction(() => digiTxCtx && digiTxCtx.state === 'running', null, { timeout: 5000 });
  await page.evaluate(m => { digiTxEnabled = true; digiTxQueued = m; digiTxArmed = true; executeDigiTx(0); digiTxWatch(); }, msg || 'CQ W1AW FN31');
  await page.waitForFunction(() => window.sent.some(c => c.cmd === 'setPTT' && c.value), null, { timeout: 5000 });
}

// ---- 1.5 / 1.6: off the air when the panel closes, switches, or the dial moves
{
  const page = await newPage(running);
  for (const how of ['close button', 'JS8 opens']) {
    await openDigi(page);
    await sent(page);
    await transmit(page);
    await sent(page);
    await page.evaluate(h => { if (h === 'JS8 opens') window.toggleJs8Bar(); else toggleDigiBar(); }, how);
    const l = await sent(page);
    const ptt = l.findIndex(c => c.cmd === 'setPTT' && c.value === false);
    const vfo = l.findIndex(c => c.cmd === 'setFrequency' || c.cmd === 'setMode');
    check(ptt >= 0, `${how} during TX: the radio is unkeyed`, cmds(l));
    check(how === 'JS8 opens' || (vfo >= 0 && ptt < vfo), `${how} during TX: unkeyed before the VFO is put back`, cmds(l));
    const frames = await page.evaluate(() => window.audioFrames);
    await sleep(400);
    check(await page.evaluate(() => window.audioFrames) === frames, `${how} during TX: the audio stops`);
    check(!(await sent(page)).some(c => c.cmd === 'setPTT' && c.value), `${how} during TX: not keyed again`);
    const a = await armed(page);
    check(!a.en && !a.armed && !a.act && !a.q, `${how} during TX: nothing left armed or queued`, a);
    if (how === 'JS8 opens') await page.evaluate(() => window.toggleJs8Bar());
    await page.evaluate(() => { currentFreq = vfoAFreq = 14250000; currentMode = 'LSB'; });
  }

  // Closed while the audio is still being set up: never keyed afterwards.
  await openDigi(page);
  await sent(page);
  await page.evaluate(() => { digiTxEnabled = true; digiTxQueued = 'CQ W1AW FN31'; digiTxArmed = true; executeDigiTx(0); toggleDigiBar(); });
  await sleep(700);
  check(!(await sent(page)).some(c => c.cmd === 'setPTT' && c.value), 'closed before the audio ran: never keyed');

  const arm = () => page.evaluate(() => {
    if (!digiBarVisible) toggleDigiBar();
    currentFreq = vfoAFreq = 14074000; currentMode = 'USB'; digiDialWantAt = 0;
    digiTxEnabled = true; digiTxQueued = 'CQ W1AW FN31'; digiTxArmed = true; digiTxSlotParity = 9; digiTxWatch();
  });
  const disarmed = async what => {
    const a = await armed(page), l = await sent(page);
    check(!a.en && !a.armed && !a.q && l.some(c => c.cmd === 'setPTT' && c.value === false), what + ' takes TX off', { a, l: cmds(l) });
  };
  await arm();
  await page.evaluate(() => { currentFreq = 14074300; digiTxWatch(); });
  check((await armed(page)).en, 'a 300 Hz correction keeps TX on');
  await page.evaluate(() => { currentFreq = 14200000; digiTxWatch(); });
  await disarmed('the dial leaving the frequency');
  await arm();
  await page.evaluate(() => { currentMode = 'CW'; digiTxWatch(); });
  await disarmed('a mode change');
  await arm();
  await page.evaluate(() => { const s = document.getElementById('digiBandSel'); s.value = [...s.options].map(o => o.value).find(v => v && v !== s.value); s.dispatchEvent(new Event('change')); });
  await disarmed('a band change');
  await arm();
  await page.evaluate(() => document.getElementById('digiModeLabel').click());
  await disarmed('FT8 <-> FT4');
  await page.evaluate(() => { if (digiMode !== 'FT8') document.getElementById('digiModeLabel').click(); });

  // ---- 5.1 compound calls, through the real codec
  const texts = await page.evaluate(() => {
    const out = {};
    const round = m => {
      const s = new Float32Array(15 * 12000), a = ft8tsLib.encodeFT8(m, { sampleRate: 12000, baseFrequency: 1000 });
      s.set(a, 6000);
      const book = ft8tsLib.HashCallBook ? new ft8tsLib.HashCallBook() : null;
      if (book) digiHashCalls(m).forEach(c => book.save(c));
      const d = ft8tsLib.decodeFT8(s, { sampleRate: 12000, freqLow: 200, freqHigh: 3000, hashCallBook: book || undefined });
      return d.length ? { msg: d[0].msg, dt: d[0].dt } : null;
    };
    for (const [dx, my, tail] of [['EA8/DL1ABC', 'W1AW', 'FN31'], ['EA8/DL1ABC', 'W1AW', 'R-05'], ['EA8/DL1ABC', 'W1AW', 'RR73'], ['EA8/DL1ABC', 'W1AW', '73'],
      ['K1ABC', 'EA8/DL1ABC', '-10'], ['K1ABC/P', 'W1AW', '-10'], ['K1ABC/R', 'W1AW', 'FN31'], ['K1ABC', 'W1AW', '-10']])
      out[[dx, my, tail].join(' ')] = { tx: digiMsgTo(dx, my, tail), rx: round(digiMsgTo(dx, my, tail)) };
    out.cq = round('CQ EA8/DL1ABC');
    return out;
  });
  for (const k in texts) {
    if (k === 'cq') { check(texts.cq && texts.cq.msg === 'CQ EA8/DL1ABC', 'CQ from a compound call decodes', texts.cq); continue; }
    const want = k.split(' '), got = texts[k].rx ? texts[k].rx.msg.replace(/[<>]/g, '').split(' ') : [];
    // (a grid does not fit beside a compound call: the protocol sends the calls)
    check(got[0] === want[0] && got[1] === want[1] && (got[2] === want[2] || (k.includes('EA8') && want[2] === 'FN31')), `"${k}" survives encoding`, texts[k]);
  }
  check(texts['K1ABC/P W1AW -10'].tx === 'K1ABC/P W1AW -10', '/P stays a standard call');

  // ---- 5.2 start 0.5 s into the slot, over before it ends
  for (const mode of ['FT8', 'FT4']) {
    const t = await page.evaluate(m => {
      if (digiMode !== m) document.getElementById('digiModeLabel').click();
      const real = streamDigiAudio, got = [];
      streamDigiAudio = s => { got.push(s); };
      const slot = m === 'FT8' ? 15 : 7.5, out = [];
      for (const late of [0, 0.4, 2]) {
        digiTxActive = false; digiTxEnabled = digiTxArmed = true; digiTxQueued = 'K1ABC W1AW -10';
        executeDigiTx(late);
        const s = got.pop(), buf = new Float32Array(slot * 12000);
        buf.set(s, Math.round(late * 12000));
        const d = (m === 'FT8' ? ft8tsLib.decodeFT8 : ft8tsLib.decodeFT4)(buf, { sampleRate: 12000, freqLow: 200, freqHigh: 3000 });
        out.push({ late, end: late + s.length / 12000, slot, d: d.map(x => ({ msg: x.msg, dt: x.dt })) });
      }
      digiTxActive = false; digiTxEnabled = digiTxArmed = true;
      executeDigiTx(slot - 2);
      const lateSkip = got.length === 0 && digiTxArmed;
      streamDigiAudio = real; digiTxActive = false; digiDisarm('');
      return { out, lateSkip };
    }, mode);
    for (const o of t.out) {
      check(o.end < o.slot, `${mode} started ${o.late} s late ends inside its slot`, o.end);
      if (o.late < 2 || mode === 'FT8') check(o.d.length === 1 && o.d[0].msg === 'K1ABC W1AW -10' && Math.abs(o.d[0].dt) < 0.15, `${mode} started ${o.late} s late decodes with DT near 0`, o.d);
    }
    check(t.lateSkip, `${mode}: too late for this slot waits for the next one`);
  }
  await page.evaluate(() => { if (digiMode !== 'FT8') document.getElementById('digiModeLabel').click(); });

  // ---- 5.4 logging with our RR73
  const logged = () => page.evaluate(s => s ? window.sent.filter(c => c.cmd === 'qsoLogged').map(c => c.qso.call) : qsoLog.map(q => q.call), server);
  await sent(page);
  await page.evaluate(() => {
    window.finish = null;
    streamDigiAudio = (s, done) => { window.finish = done; };
    digiTxEnabled = true; digiQsoState = 'ANSWERED'; digiQsoPartner = 'K1ABC'; digiOurReport = '-07';
    document.getElementById('digiDxCall').value = 'K1ABC';
    handleDigiAutoQso([{ msg: 'W1AW K1ABC R-12', snr: -7 }], 4);
  });
  check((await armed(page)).q === 'K1ABC W1AW RR73', 'an R-report is answered with RR73');
  check((await logged()).length === 0, 'not logged before RR73 went out');
  await page.evaluate(() => { executeDigiTx(0); window.finish(false); });
  check((await logged()).join() === 'K1ABC', 'logged when RR73 was sent', await logged());
  check(!(await armed(page)).armed, 'RR73 is not repeated without need');
  await page.evaluate(() => handleDigiAutoQso([{ msg: 'W1AW K1ABC R-12', snr: -7 }], 6));
  check((await armed(page)).armed && (await armed(page)).q === 'K1ABC W1AW RR73', 'RR73 again when the R-report comes again');
  await page.evaluate(() => { executeDigiTx(0); window.finish(false); handleDigiAutoQso([{ msg: 'W1AW K1ABC 73', snr: -7 }], 8); });
  check((await logged()).join() === 'K1ABC', 'the 73 that follows is not a second QSO', await logged());

  // ---- 2.1 quotes in names from the air
  const esc = await page.evaluate(() => {
    const d = document.createElement('div');
    d.innerHTML = '<a title="' + escapeHtml('x" onx="1') + '" ' + "data-y='" + escapeHtml("a' ony='1") + "'></a>";
    return d.firstChild.getAttributeNames();
  });
  check(esc.join() === 'title,data-y', 'escapeHtml: quotes stay inside an attribute', esc);

  // ---- packet panel: beacon state from the server / transport
  const bt = await page.evaluate(() => {
    if (window.Packet.toggle && !Packet.state.visible) Packet.toggle();
    const b = () => document.getElementById('aprsBeaconBtn').textContent;
    Packet.onMessage({ type: 'aprsSnapshot', stations: [], beacon: { enabled: true, intervalSec: 1200, src: 'W1AW' } });
    const on = b();
    Packet.onMessage({ type: 'aprsBeacon', beacon: { enabled: false, intervalSec: 1200, src: '' }, reason: 'Beacon off: the frequency or mode changed' });
    return { on, off: b(), txt: document.getElementById('packetTxStatus').textContent };
  });
  check(/ON.*20 min/i.test(bt.on), 'APRS: the button shows a beacon that already runs', bt);
  check(!/ON/.test(bt.off) && /changed/.test(bt.txt), 'APRS: a dropped beacon is said', bt);

  // ---- Standalone ADIF file and a full browser store
  if (!server) {
    // The beacon timer belongs to the page here: same rule as the server's.
    const bc = await page.evaluate(async () => {
      const t = new SerialRigTransport({}), msgs = [], tx = [];
      t._emit = (n, m) => { if (m && /^aprs/.test(m.type)) msgs.push(m); };
      t._packetTxBeaconRaw = (...a) => { tx.push(a); return Promise.resolve(); };
      const ask = async o => { t.sendCommand(Object.assign({ cmd: 'aprsBeaconConfig', intervalSec: 600, src: 'N0CALL', lat: 1, lon: 2, symTable: '/', symCode: '-', path: [] }, o)); await new Promise(r => setTimeout(r, 1500)); };
      await ask({ enabled: true });
      const unknown = msgs.pop();
      t.state.frequency = 14105000; t.state.mode = 'USB';
      await ask({ enabled: true });
      const a = t._packet.aprsProc, on = a.snapshot().beacon;
      const fire = () => { let n = 0; const real = a.txBeaconNow; a.txBeaconNow = () => { n++; }; a._fireBeacon(); a.txBeaconNow = real; return n; };
      const here = fire(); t.state.frequency += 300; const near = fire();
      t.state.frequency = 14200000; const away = fire();
      return { unknown, on, here, near, away, last: msgs.pop(), off: a.snapshot().beacon };
    });
    check(!bc.unknown.beacon.enabled && /not known/.test(bc.unknown.reason || ''), 'beacon: refused while the frequency is unknown', bc);
    check(bc.on.enabled && bc.on.intervalSec === 600 && bc.here === 1 && bc.near === 1, 'beacon: runs on its frequency', bc);
    check(bc.away === 0 && !bc.off.enabled && /changed/.test(bc.last.reason || ''), 'beacon: dropped, with a message, after a QSY', bc);
    const adif = await page.evaluate(async () => {
      let text = null; const real = Blob;
      window.Blob = function (parts, o) { text = parts.join(''); return new real(parts, o); };
      qsoLog = [{ call: 'K1A', mode: 'FT4', band: '20M' }, { call: 'K1B', mode: 'USB' }, { call: 'K1C', mode: 'CW-R', grid: 'é' }, { call: 'K1D', mode: 'FT8' }];
      downloadAdif(); window.Blob = real;
      return text;
    });
    check(/^ADIF Export[^\n]*\n<ADIF_VER:5>3\.1\.4 <PROGRAMID:7>FlexWeb <EOH>/.test(adif), 'ADIF header', adif);
    check(adif.includes('<MODE:4>MFSK <SUBMODE:3>FT4') && adif.includes('<MODE:3>SSB <SUBMODE:3>USB') && adif.includes('<MODE:2>CW <') && !adif.includes('CW-R') && adif.includes('<MODE:3>FT8 <EOR>'), 'ADIF MODE / SUBMODE', adif);
    check(adif.includes('<MY_GRIDSQUARE:2>é'), 'ADIF lengths are bytes', adif);
    const warn = await page.evaluate(() => {
      const real = Storage.prototype.setItem;
      Storage.prototype.setItem = () => { throw new Error('quota'); };
      saveQsoLog(); Storage.prototype.setItem = real;
      return (document.getElementById('qsoSaveWarn') || {}).textContent;
    });
    check(/not saved/.test(warn || ''), 'a log that cannot be saved is said', warn);
  } else {
    const kept = await page.evaluate(() => {
      logbookPersistent = true; localStorage.removeItem('qsoLog');
      handleMessage({ type: 'qsoSaveFailed', call: 'K1LOST', qso: { call: 'K1LOST' } });
      return { ls: localStorage.getItem('qsoLog'), n: (document.getElementById('guestNotice') || {}).textContent };
    });
    check(/K1LOST/.test(kept.ls || '') && /not saved/.test(kept.n || ''), 'a QSO the server could not save stays here and is said', kept);
  }
  await page.context().close();
}

// ---- 5.3 suspended audio: no PTT, panel usable, message
{
  const page = await newPage(running);
  await page.evaluate(() => { window.blocked = true; });
  await openDigi(page);
  await sent(page);
  const st = await page.evaluate(() => digiTxCtx && digiTxCtx.state);
  check(st === 'suspended', 'test setup: the audio context is suspended', st);
  await page.evaluate(() => { digiTxEnabled = true; digiTxQueued = 'CQ W1AW FN31'; digiTxArmed = true; digiTxSlotParity = 9; executeDigiTx(0); });
  await sleep(1700);
  await page.evaluate(() => executeDigiTx(1.7));
  let l = await sent(page), a = await armed(page);
  check(!l.some(c => c.cmd === 'setPTT' && c.value), 'suspended audio: never keyed', cmds(l));
  check(!a.act && !a.en, 'suspended audio: the panel is not left in TX', a);
  check(/TAP/.test(await page.evaluate(() => document.getElementById('digiStatus').textContent)), 'suspended audio: the operator is told');
  const res = await page.evaluate(() => new Promise(r => {     // the JS8 / SSTV way in
    streamDigiAudio(new Float32Array(12000), why => r(why), () => r('keyed')); setTimeout(() => r('hung'), 4000);
  }));
  check(res === 'failed', 'suspended audio: the shared sink gives up', res);
  await page.mouse.click(5, 5);
  await sleep(300);
  check(await page.evaluate(() => digiTxCtx.state) === 'running', 'a tap on the page wakes the audio');
  await page.context().close();
}

// ---- JS8
async function js8Page(stored) {
  const page = await newPage(running, stored);
  await page.evaluate(() => {
    currentFreq = vfoAFreq = 14078000; currentMode = 'USB';
    window.now_ = Math.ceil(Date.now() / 60000) * 60000 + 1000;
    window.wfNow = () => window.now_;
    window.tx = [];
    streamDigiAudio = (s, done) => { window.tx.push({ at: window.now_ / 1000, sec: s.length / 12000, sub: window.js8Diag().submode }); setTimeout(() => done(false), 0); };
  });
  return page;
}
const js8Set = (page, on) => page.evaluate(o => {
  document.getElementById('js8SettingsBtn').click();
  for (const id of ['HbNet', 'HbAck', 'AutoRespond', 'Relay']) document.getElementById('js8Setting' + id).checked = o.includes(id);
  document.getElementById('js8SettingsCloseBtn').click();   // saves
}, on);
const slots = async (page, n, step) => { for (let i = 0; i < n; i++) { await page.evaluate(s => { window.now_ += s * 1000; }, step || 15); await sleep(260); } };
{
  // An old browser with the defaults stored as "on".
  const page = await js8Page({ js8SettingsV: '2', js8HbNet: '1', js8HbAck: '1', js8AutoRespond: '1', js8Submode: '1' });
  await page.mouse.click(2, 2);
  await page.evaluate(() => window.toggleJs8Bar());
  const s = await page.evaluate(() => {
    document.getElementById('js8SettingsBtn').click();
    const o = {}; for (const id of ['HbNet', 'HbAck', 'AutoRespond', 'Relay']) o[id] = document.getElementById('js8Setting' + id).checked;
    o.sub = document.getElementById('js8SettingSubmode').value;
    document.getElementById('js8SettingsModal').classList.add('hidden');
    return o;
  });
  check(!s.HbNet && !s.HbAck && !s.AutoRespond && !s.Relay, 'JS8: nothing transmits by itself by default', s);
  check(s.sub === '1', 'JS8: the other settings are kept', s);
  await slots(page, 4);
  check((await page.evaluate(() => window.tx.length)) === 0, 'JS8: no heartbeat by default');

  // Chosen now: heartbeat goes out on a JS8 dial, not elsewhere, not unattended.
  await js8Set(page, ['HbNet']);
  await page.evaluate(() => { currentFreq = 14200000; });
  await slots(page, 3);
  check((await page.evaluate(() => window.tx.length)) === 0, 'JS8: no heartbeat off the JS8 frequencies');
  check(/not on a JS8/.test(await page.evaluate(() => document.getElementById('js8AutoNote').textContent)), 'JS8: and says so');
  await page.evaluate(() => { currentFreq = 14078000; window.realNow = Date.now; Date.now = () => window.realNow() + 31 * 60000; });
  await slots(page, 3);
  check((await page.evaluate(() => window.tx.length)) === 0, 'JS8: no heartbeat after 30 min without input');
  check(/30 min/.test(await page.evaluate(() => document.getElementById('js8AutoNote').textContent)), 'JS8: and says so');
  await page.mouse.click(2, 2);
  await slots(page, 3);
  check((await page.evaluate(() => window.tx.length)) === 1, 'JS8: the heartbeat goes on with the operator back', await page.evaluate(() => window.tx));
  await page.reload();
  await page.waitForFunction(() => window.toggleJs8Bar);
  check(await page.evaluate(() => localStorage.getItem('js8HbNet')) === '1', 'JS8: a choice made now is kept');
  await page.context().close();
}
{
  // 5.9: another speed with a message waiting.
  const page = await js8Page({});
  await page.evaluate(() => {
    window.toggleJs8Bar();
    window.now_ += 6500;                       // inside a Normal slot
    document.getElementById('js8Compose').value = 'HELLO THERE FROM HERE';
    document.getElementById('js8SendBtn').click();
    const s = document.getElementById('js8SubmodeSel'); s.value = '2'; s.dispatchEvent(new Event('change'));
  });
  await sleep(400);
  check((await page.evaluate(() => window.tx.length)) === 0, 'JS8: a speed change does not key inside a slot', await page.evaluate(() => window.tx));
  await page.evaluate(() => { window.now_ = (Math.floor(window.now_ / 6000) + 1) * 6000 + 200; });
  await sleep(300);
  const tx = await page.evaluate(() => window.tx);
  check(tx.length === 1 && tx[0].at % 6 < 1 && Math.abs(tx[0].sec % 6 - 4.07) < 0.1, 'JS8: sent at the new speed on its own slot', tx);
  await page.context().close();
}
{
  // 1.8: a message to be relayed, off the air.
  const page = await js8Page({});
  await page.mouse.click(2, 2);
  await page.evaluate(() => window.toggleJs8Bar());
  const hear = async () => page.evaluate(async () => {
    const js8 = window.js8, mod = await import('/js8.mjs');
    audioSampleRate = 12000;
    const frames = js8.pack('K1ABC', 'FN42', '', 'W1AW> K2XYZ SNR?', 0);
    for (const f of frames) {
      window.now_ = Math.ceil(window.now_ / 15000) * 15000 + 100;
      await new Promise(r => setTimeout(r, 300));
      const a = mod.synthesize(js8.encode(f.type, f.frame, 0), { submode: 0, baseHz: 1200 });   // a whole slot
      const buf = new Int16Array(15 * 12000);
      for (let i = 0; i < Math.min(a.length, buf.length); i++) buf[i] = a[i] * 12000;
      window._js8ProcessAudioChunk(buf);
      window.now_ += 15000;
      await new Promise(r => setTimeout(r, 900));
    }
    window.now_ += 15000;
    await new Promise(r => setTimeout(r, 4000));
    return { n: window.tx.length, d: window.js8Diag().decodes, f: frames, feed: document.getElementById('js8Feed').textContent.slice(0, 300) };
  });
  const off = await hear();
  check(off.d > 0, 'test setup: the relay request is decoded', off);
  check(off.n === 0, 'JS8: no relay by default', off);
  await js8Set(page, ['Relay']);
  const on = await hear();
  check(on.n > 0, 'JS8: relayed once RELAY is on', on);
  await page.context().close();
}

await running.close();
httpd.close();
console.log(failed ? `${failed} of ${checks} checks failed` : `digi panels [${fork}]: all ${checks} checks passed`);
process.exit(failed ? 1 : 0);
