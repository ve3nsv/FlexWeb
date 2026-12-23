// YSF / P25 keep the Flex's speech processor off whatever switches it on, and
// leaving FM puts it back. Run by tests/test_p25.py: node p25_proc_page.cjs <https url>
let chromium;
try { ({ chromium } = require('playwright')); } catch (e) { console.log('SKIP no playwright'); process.exit(3); }

(async () => {
  let browser;
  try { browser = await chromium.launch({ args: ['--no-sandbox'] }); }
  catch (e) { console.log('SKIP ' + e.message.split('\n')[0]); process.exit(3); }
  let fails = 0;
  const check = (ok, what) => { console.log((ok ? 'ok   ' : 'FAIL ') + what); if (!ok) fails++; };
  try {
    const page = await (await browser.newContext({ ignoreHTTPSErrors: true })).newPage();
    const proc = async (v) => page.waitForFunction(x => !!(flexDsp && flexDsp.proc) === x, v, { timeout: 5000 }).then(() => true, () => false);
    await page.goto(process.argv[2]);
    await page.waitForFunction(() => window.wfStartReady && rigModelName, null, { timeout: 15000 });
    await page.click('#startBtn');
    await page.waitForFunction(() => flexDsp, null, { timeout: 15000 });
    await page.evaluate(() => send({ cmd: 'setMode', value: 'USB' }));
    await page.waitForFunction(() => currentMode === 'USB', null, { timeout: 8000 })
      .catch(async () => { throw new Error('mode ' + await page.evaluate(() => currentMode)); });
    await page.evaluate(() => sendFlexDsp('proc', 0, 1, true));
    check(await proc(true), 'processor on in USB');
    await page.evaluate(() => send({ cmd: 'setYsf', enabled: true, mode: 'p25' }));
    await page.waitForFunction(() => ysfState.enabled && currentMode === 'DFM', null, { timeout: 8000 });
    check(await proc(false), 'P25 on: off');
    // What the restore of a reconnect does (the radio's old LSB slice).
    await page.evaluate(() => sendFlexDsp('proc', 0, 1, true));
    await page.waitForTimeout(2000);
    check(await page.evaluate(() => !flexDsp.proc), 'switched on under P25: off again');
    await page.evaluate(() => send({ cmd: 'setYsf', enabled: false }));
    await page.waitForFunction(() => !ysfState.enabled, null, { timeout: 5000 });
    await page.evaluate(() => send({ cmd: 'setMode', value: 'USB' }));
    check(await proc(true), 'back in USB: on again');
    // Plain FM: a moment of LSB (as a reconnect reports it) must not leave it on.
    const mode = (m) => page.evaluate(v => send({ cmd: 'setMode', value: v }), m);
    await mode('FM');
    check(await proc(false), 'FM: off');
    for (const ms of [700, 2600]) {
      await mode('LSB'); await page.waitForTimeout(ms); await mode('FM');
      await page.waitForTimeout(4000);
      check(await page.evaluate(() => currentMode === 'FM' && !flexDsp.proc), `LSB for ${ms} ms, FM again: off`);
    }
    await mode('USB');
    check(await proc(true), 'FM left for good: on again');
    await page.evaluate(() => sendFlexDsp('proc', 0, 0, true));
    await proc(false);
  } finally { await browser.close(); }
  process.exit(fails ? 1 : 0);
})().catch(e => { console.log('FAIL ' + e.stack); process.exit(1); });
