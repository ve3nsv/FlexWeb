// The page after a short loss of its connection (audit 6.12): RX audio and
// the microphone come back by themselves, transmitting does not.
// Run by tests/test_ws_drop.py: node ws_drop_page.cjs <proxied https url>;
// "DROP" on stdout asks the test's proxy to cut the connection.
let chromium;
try { ({ chromium } = require('playwright')); } catch (e) { console.log('SKIP no playwright'); process.exit(3); }

const until = async (page, fn, ms) => {
  const end = Date.now() + ms;
  while (Date.now() < end) {
    if (await page.evaluate(fn)) return true;
    await new Promise(r => setTimeout(r, 150));
  }
  return false;
};

(async () => {
  let browser;
  const args = ['--use-fake-device-for-media-stream', '--use-fake-ui-for-media-stream', '--no-sandbox'];
  try { browser = await chromium.launch({ args }); } catch (e) { console.log('SKIP ' + e.message.split('\n')[0]); process.exit(3); }
  const fails = [];
  const check = (ok, what) => { console.log((ok ? 'ok   ' : 'FAIL ') + what); if (!ok) fails.push(what); };
  try {
    const ctx = await browser.newContext({ ignoreHTTPSErrors: true });
    const page = await ctx.newPage();
    await page.goto(process.argv[2]);
    await until(page, () => window.wfStartReady, 10000);
    await page.click('#startBtn');
    check(await until(page, () => audioEnabled, 15000), 'audio on');
    await page.evaluate(() => { if (!micEnabled) toggleMic(); });
    check(await until(page, () => micEnabled, 8000), 'microphone on');
    // Keyed and latched when the connection goes.
    await page.evaluate(() => {
      window.sent = [];
      const send0 = wsTransport.sendCommand.bind(wsTransport);
      wsTransport.sendCommand = o => { window.sent.push(o); return send0(o); };
      window.ctx0 = audioCtx;
      send({ cmd: 'setPTT', value: true }); pttLatchOn();
    });
    check(await until(page, () => isTransmitting, 5000), 'keyed');
    await page.evaluate(() => { window.sent.length = 0; });
    console.log('DROP');
    check(await until(page, () => !wsTransport.isOpen(), 5000), 'connection lost');
    check(await page.evaluate(() => !pttLatched && !micSendWanted() && !isTransmitting), 'the latch is gone');
    check(await until(page, () => wsTransport.isOpen(), 10000), 'connected again');
    check(await until(page, () => audioEnabled && audioCtx && audioCtx.state === 'running', 8000), 'audio is back');
    check(await page.evaluate(() => audioCtx === window.ctx0 && audioUseWorklet), 'with the context it had');
    check(await until(page, () => micEnabled, 8000), 'the microphone is back');
    await new Promise(r => setTimeout(r, 1500));
    check(await page.evaluate(() => !isTransmitting && !window.sent.some(o => o.cmd === 'setPTT' && o.value)), 'not keyed again');
  } finally {
    await browser.close();
  }
  process.exit(fails.length ? 1 : 0);
})().catch(e => { console.log('FAIL ' + e.stack); process.exit(1); });
