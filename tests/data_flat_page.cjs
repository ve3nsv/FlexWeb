// FT8, JS8, SSTV and packet: while the panel is open the Flex's EQs, DEXP and
// speech processor are off, and they are back once it is closed.
// Run by tests/test_flex.py: node data_flat_page.cjs <https url>
let chromium;
try { ({ chromium } = require('playwright')); } catch (e) { console.log('SKIP no playwright'); process.exit(3); }

(async () => {
  let browser;
  try { browser = await chromium.launch({ args: ['--no-sandbox'] }); }
  catch (e) { console.log('SKIP ' + e.message.split('\n')[0]); process.exit(3); }
  let fails = 0;
  try {
    const page = await (await browser.newContext({ ignoreHTTPSErrors: true })).newPage();
    const shaped = (v) => page.waitForFunction(on => flexDsp && [flexDsp.txEq.on, flexDsp.rxEq.on, flexDsp.dexp, flexDsp.proc]
      .every(x => !!x === on), v, { timeout: 7000 }).then(() => true, () => false);
    const check = async (ok, what) => {
      console.log((ok ? 'ok   ' : 'FAIL ') + what); if (ok) return; fails++;
      console.log(await page.evaluate(() => JSON.stringify([flexDsp.txEq.on, flexDsp.rxEq.on, flexDsp.dexp, flexDsp.proc, currentMode, document.body.className])));
    };
    await page.goto(process.argv[2]);
    await page.waitForFunction(() => window.wfStartReady && rigModelName, null, { timeout: 15000 });
    await page.click('#startBtn');
    await check(await shaped(true), 'on to begin with');
    // The noise tools: off for data, off again when switched on under it.
    const tools = (v, ms) => page.waitForFunction(on => [nbOn, nrOn, anfOn, flexDsp.nnr].every(x => !!x === on), v, { timeout: ms || 7000 }).then(() => true, () => false);
    const allOn = () => page.evaluate(() => {
      send({ cmd: 'setNoiseBlanker', value: true }); send({ cmd: 'setNoiseReduction', value: true });
      send({ cmd: 'setAutoNotch', value: true }); sendFlexDsp('nnr', 0, 1, true);
    });
    await allOn();
    await check(await tools(true), 'noise tools on to begin with');
    for (const [name, toggle] of [['FT8', () => toggleDigiBar()], ['JS8', () => window.toggleJs8Bar()],
                                  ['SSTV', () => window.toggleSstvPanel()], ['packet', () => Packet.toggle()]]) {
      await page.evaluate(toggle);
      await check(await shaped(false), name + ' open: off');
      await check(await tools(false), name + ' open: noise tools off');
      if (name === 'FT8') {
        await page.waitForTimeout(3100);
        await allOn(); await page.waitForTimeout(1500);
        await check(await tools(false, 3000), name + ': switched on meanwhile, off again');
      }
      await page.evaluate(toggle);
      await check(await shaped(true), name + ' closed: back');
      await check(await tools(true), name + ' closed: noise tools back');
    }
    await page.evaluate(() => {
      send({ cmd: 'setNoiseBlanker', value: false }); send({ cmd: 'setNoiseReduction', value: false });
      send({ cmd: 'setAutoNotch', value: false }); sendFlexDsp('nnr', 0, 0, true);
    });
    await tools(false);
  } finally { await browser.close(); }
  process.exit(fails ? 1 : 0);
})().catch(e => { console.log('FAIL ' + e.stack); process.exit(1); });
