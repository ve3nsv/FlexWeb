// Sends 3 s of every browser-made data signal; tests/test_tx_levels.py measures
// what reaches the radio. node tx_levels_page.cjs <https url>: "ON <mode>" /
// "OFF <mode>" on stdout, a line on stdin moves on.
let chromium;
try { ({ chromium } = require('playwright')); } catch (e) { console.log('SKIP no playwright'); process.exit(3); }
const lines = require('readline').createInterface({ input: process.stdin })[Symbol.asyncIterator]();

(async () => {
  let browser;
  try { browser = await chromium.launch({ args: ['--no-sandbox', '--autoplay-policy=no-user-gesture-required'] }); }
  catch (e) { console.log('SKIP ' + e.message.split('\n')[0]); process.exit(3); }
  try {
    const page = await (await browser.newContext({ ignoreHTTPSErrors: true })).newPage();
    await page.goto(process.argv[2]);
    await page.waitForFunction(() => window.wfStartReady && rigModelName && window.ft8tsLib, null, { timeout: 15000 });
    await page.click('#startBtn');
    await page.waitForFunction(() => flexDsp, null, { timeout: 15000 });
    await page.evaluate(() => { toggleDigiBar(); initDigiTxCtx(); });
    await page.waitForTimeout(1500);
    for (const mode of ['FT8', 'FT4', 'JS8', 'SSTV', 'digital TUNE']) {
      console.log('ON ' + mode); await lines.next();
      await page.evaluate(async (m) => {
        const sleep = ms => new Promise(r => setTimeout(r, ms));
        send({ cmd: 'enableMic', value: true });
        if (m === 'digital TUNE') { startDigiTune(); await sleep(3000); stopDigiTune(); return; }
        const o = { sampleRate: 12000, baseFrequency: 1500 };
        let x;
        if (m === 'FT8') x = ft8tsLib.encodeFT8('CQ N0CALL AA00', o);
        else if (m === 'FT4') x = ft8tsLib.encodeFT4('CQ N0CALL AA00', o);
        else if (m === 'JS8') x = (await import('/js8.mjs')).synthesize(Array.from({ length: 79 }, (_, i) => i % 8), { submode: 0, baseHz: 1500 }).slice(12000);
        else x = (await import('/sstv.mjs')).sstvEncode('m1', new Uint8ClampedArray(320 * 256 * 4).fill(128), 12000);
        await new Promise(done => streamDigiAudio(x.slice(0, 36000), done, () => send({ cmd: 'setPTT', value: true })));
        send({ cmd: 'setPTT', value: false });
      }, mode);
      await page.waitForTimeout(700);
      console.log('OFF ' + mode); await lines.next();
    }
  } finally { await browser.close(); }
  process.exit(0);
})().catch(e => { console.log('FAIL ' + e.stack); process.exit(1); });
