// YSF on a radio that is not a Flex (audit 4.2): the panel says that transmit
// is not proven, and PTT asks once per page session before it keys.
// Run by tests/test_ysf.py: node ysf_confirm_page.cjs <https url>
let chromium;
try { ({ chromium } = require('playwright')); } catch (e) { console.log('SKIP no playwright'); process.exit(3); }

(async () => {
  let browser;
  try {
    browser = await chromium.launch({ args: ['--use-fake-device-for-media-stream', '--use-fake-ui-for-media-stream', '--no-sandbox'] });
  } catch (e) { console.log('SKIP ' + e.message.split('\n')[0]); process.exit(3); }
  let fails = 0;
  const check = (ok, what) => { console.log((ok ? 'ok   ' : 'FAIL ') + what); if (!ok) fails++; };
  try {
    const page = await (await browser.newContext({ ignoreHTTPSErrors: true })).newPage();
    const asked = [];
    let answer = false;
    page.on('dialog', d => { asked.push(d.message()); return answer ? d.accept() : d.dismiss(); });
    await page.goto(process.argv[2]);
    await page.waitForFunction(() => window.wfStartReady && rigModelName, null, { timeout: 15000 });
    await page.click('#startBtn');
    await page.waitForFunction(() => audioEnabled, null, { timeout: 10000 });
    await page.evaluate(() => { if (!micEnabled) toggleMic(); });
    await page.waitForFunction(() => micEnabled, null, { timeout: 10000 });
    check(await page.evaluate(() => handlePTTPress()) && !asked.length, 'PTT without YSF asks nothing');
    await page.evaluate(() => { openYsfPanel(); send({ cmd: 'setYsf', enabled: true }); });
    await page.waitForFunction(() => ysfState.enabled, null, { timeout: 8000 });
    check(await page.evaluate(() => /not proven on this radio/.test(document.getElementById('ysfUnproven').textContent)
      && document.getElementById('ysfUnproven').offsetHeight > 0), 'the panel says so');
    check(!(await page.evaluate(() => handlePTTPress())) && asked.length === 1, 'PTT asks, and refused it does not key');
    answer = true;
    check(!(await page.evaluate(() => handlePTTPress())) && asked.length === 2, 'asked again; accepted, this press does not key either');
    check(await page.evaluate(() => handlePTTPress()) && asked.length === 2, 'the next one does, without asking');
    await page.evaluate(() => send({ cmd: 'setYsf', enabled: false }));
    await page.waitForFunction(() => !ysfState.enabled, null, { timeout: 5000 });
  } finally {
    await browser.close();
  }
  process.exit(fails ? 1 : 0);
})().catch(e => { console.log('FAIL ' + e.stack); process.exit(1); });
