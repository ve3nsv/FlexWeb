// A recording that ends in an error keeps what it captured (audit section 9).
// Run by tests/test_recorder.py: the real recorder.js in Chromium.
const fs = require('fs'), http = require('http'), path = require('path');
let chromium;
try { ({ chromium } = require('playwright')); } catch (e) { console.log('SKIP no playwright'); process.exit(3); }

const root = path.join(__dirname, '..', 'resources', 'web-shared');
const html = `<!doctype html><button id="b">REC</button><script>
const workers = [], recorders = [];
const W = Worker; window.Worker = function (u) { const w = new W(u); workers.push(w); return w; };
const M = MediaRecorder; window.MediaRecorder = class extends M { constructor(s, o) { super(s, o); recorders.push(this); } };
</script><script src="recorder.js"></script><script>
const cv = () => { const c = document.createElement('canvas'); c.width = 300; c.height = 60; c.getContext('2d'); return c; };
const canvases = { meter: cv(), spectrum: cv(), waterfall: cv() };
Recorder.init({ button: document.getElementById('b'), isTx: () => false,
  getState: () => ({ freq: 14200000, mode: 'USB', filter: 2700, vfo: 'A' }), getCanvases: () => canvases });
setInterval(() => { const p = new Int16Array(4800); for (let i = 0; i < 4800; i++) p[i] = 8000 * Math.sin(i / 8);
  if (Recorder.isRecording()) Recorder.feedRx(p, 48000); }, 100);
</script>`;

(async () => {
  const srv = http.createServer((q, r) => {
    const f = path.join(root, path.normalize(decodeURIComponent(q.url.split('?')[0])));
    if (q.url === '/') { r.setHeader('Content-Type', 'text/html'); r.end(html); return; }
    if (!f.startsWith(root) || !fs.existsSync(f)) { r.statusCode = 404; r.end(); return; }
    r.setHeader('Content-Type', f.endsWith('.js') ? 'text/javascript' : 'application/octet-stream');
    fs.createReadStream(f).pipe(r);
  }).listen(0, '127.0.0.1');
  await new Promise(r => srv.once('listening', r));
  let browser;
  try { browser = await chromium.launch({ args: ['--no-sandbox', '--autoplay-policy=no-user-gesture-required'] }); }
  catch (e) { console.log('SKIP ' + e.message.split('\n')[0]); process.exit(3); }
  const fails = [];
  const check = (ok, what) => { console.log((ok ? 'ok   ' : 'FAIL ') + what); if (!ok) fails.push(what); };
  try {
    const page = await browser.newPage();
    await page.goto('http://127.0.0.1:' + srv.address().port + '/');
    for (const kind of ['audio', 'video']) {
      check(await page.evaluate(k => Recorder.start(k), kind), kind + ': started');
      await page.waitForTimeout(3500);
      const dl = page.waitForEvent('download', { timeout: 4000 }).catch(() => null);
      await page.evaluate(k => {
        if (k === 'audio') workers[workers.length - 1].onmessage({ data: { k: 'error', msg: 'encoder broke' } });
        else recorders[recorders.length - 1].onerror({ error: new Error('encoder broke') });
      }, kind);
      const d = await dl;
      const size = d ? fs.statSync(await d.path()).size : 0;
      check(size > 5000, kind + ': the part before the error is saved (' + size + ' bytes, ' + (d && d.suggestedFilename()) + ')');
      const note = await page.evaluate(() => (document.querySelector('.rec-note') || {}).textContent || '');
      check(/saved/.test(note) && /encoder broke/.test(note), kind + ': and the page says so: ' + note);
      check(await page.evaluate(() => !Recorder.isRecording() && !document.getElementById('b').disabled), kind + ': ready for the next one');
    }
    await page.evaluate(() => Recorder.start('audio'));
    await page.waitForTimeout(800);
    check(await page.evaluate(async () => (await Recorder.stop()).blob.size > 0), 'a normal stop still saves');
  } catch (e) { check(false, e.stack); }
  await browser.close();
  srv.close();
  process.exit(fails.length ? 1 : 0);
})();
