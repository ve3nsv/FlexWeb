// What each digital mode sets on the radio, and that what the operator then
// picks by hand stands. Run by tests/test_flex.py: node mode_settings_page.cjs <https url>
let chromium;
try { ({ chromium } = require('playwright')); } catch (e) { console.log('SKIP no playwright'); process.exit(3); }

(async () => {
  let browser;
  try { browser = await chromium.launch({ args: ['--no-sandbox'] }); }
  catch (e) { console.log('SKIP ' + e.message.split('\n')[0]); process.exit(3); }
  let fails = 0;
  try {
    const context = await browser.newContext({ ignoreHTTPSErrors: true });
    // One page per mode, one after the other: they share the radio.
    const page = await context.newPage();
    await page.goto(process.argv[2]);
    await page.waitForFunction(() => window.wfStartReady && rigModelName, null, { timeout: 15000 });
    await page.click('#startBtn');
    const now = () => page.evaluate(() => ({ mode: currentMode, mhz: currentFreq / 1e6, width: currentFilterWidth,
      squelch: +document.getElementById('squelchSlider').value > 0 }));
    // Reached, and still so after two of the page's own checks (500 ms each).
    const is = async (want, what) => {
      let s, ok = false;
      const same = () => Object.keys(want).every(k => s[k] === want[k]);
      for (let i = 0; i < 40 && !ok; i++) { s = await now(); ok = same(); if (!ok) await page.waitForTimeout(100); }
      if (ok) { await page.waitForTimeout(1200); s = await now(); ok = same(); }
      console.log((ok ? 'ok   ' : 'FAIL ') + what + (ok ? '' : ': wanted ' + JSON.stringify(want) + ', is ' + JSON.stringify(s)));
      if (!ok) fails++;
    };
    const mode = m => page.evaluate(v => setMode(v), m);

    // Frequency entry with and without the decimal point.
    const typed = { '7.177': 7177000, '7177': 7177000, '14074': 14074000, '14.074': 14074000, '71775': 7177500,
      '140745': 14074500, '7177000': 7177000, '50313': 50313000, '1840': 1840000, '18100': 18100000, '3573': 3573000,
      '7': 7000000, '14': 14000000, '50': 50000000, '10000': 10000000, '9600': 9600000, '0': 0, '': 0 };
    const got = await page.evaluate(t => Object.fromEntries(Object.keys(t).map(k => [k, freqInputHz(k)])), typed);
    for (const k in typed) if (got[k] !== typed[k]) { fails++; console.log(`FAIL typed ${k}: ${got[k]}, wanted ${typed[k]}`); }
    await page.keyboard.type('7177');
    const shown = await page.textContent('#freqInputDisplay');
    if (shown !== '71777.177 MHz') { fails++; console.log('FAIL keypad shows ' + shown); }
    await page.keyboard.press('Enter');
    await is({ mhz: 7.177 }, 'typed 7177 and Enter: 7.177 MHz');
    const start = async (hz, m) => {      // a narrow voice filter and the squelch on
      await page.evaluate(v => send({ cmd: 'setFrequency', value: v }), hz);
      await mode(m); await page.waitForTimeout(700);
      await page.evaluate(() => { send({ cmd: 'setFilterWidth', value: 1800 }); send({ cmd: 'setSquelch', value: 80 }); });
      await page.waitForTimeout(400);
    };
    const wide = m => ({ mode: m, width: 3000, squelch: false });

    for (const [name, toggle] of [['FreeDV', () => toggleFreeDV()], ['SSTV', () => window.toggleSstvPanel()]]) {
      await start(7200000, 'LSB');
      await page.evaluate(toggle);
      await is(wide('LSB'), name + ' on 40 m: LSB, 3 kHz, squelch open');
      await mode('USB');
      await is(wide('USB'), name + ': USB picked by hand stands, 3 kHz');
      await page.evaluate(() => send({ cmd: 'setFilterWidth', value: 2200 }));
      await is({ mode: 'USB', width: 2200 }, name + ': a filter picked by hand stands');
      // The new mode is in, the width shown is still the old mode's 3 kHz:
      // it is asked for all the same (the radio brings the mode's own back).
      const asked = await page.evaluate(() => {
        const sent = [], real = wsTransport.sendCommand, w = currentFilterWidth;
        wsTransport.sendCommand = o => sent.push(o);
        modeClean.wide = 'LSB'; currentFilterWidth = 3000;
        modeCleanCheck();
        wsTransport.sendCommand = real; currentFilterWidth = w;
        return sent.some(o => o.cmd === 'setFilterWidth' && o.value === 3000);
      });
      if (!asked) { fails++; console.log('FAIL ' + name + ': 3 kHz not asked for while the old width still shows'); }
      await page.evaluate(() => send({ cmd: 'setFrequency', value: 14230000 }));
      await is({ mode: 'USB' }, name + ' on 20 m: USB');
      await mode('LSB');
      await is({ mode: 'LSB' }, name + ' on 20 m: LSB picked by hand stands');
      if (name === 'FreeDV') {
        // Off the mark: which way to turn the dial, turned round on LSB.
        const tune = () => page.evaluate(() => {
          freedvSync = false; freedvMistune = 1; freedvTuneBanner();
          return document.getElementById('freedvTuneBig').textContent.replace(/[^A-Z ]/g, '').trim();
        });
        const lsb = await tune();
        await mode('USB');
        await is({ mode: 'USB' }, 'FreeDV: USB again');
        const usb = await tune();
        const off = await page.evaluate(() => { freedvSync = true; freedvTuneBanner(); return document.getElementById('freedvTuneBig').style.display; });
        if (lsb !== 'TUNE DOWN' || usb !== 'TUNE UP' || off !== 'none') { fails++; console.log(`FAIL FreeDV banner: LSB ${lsb}, USB ${usb}, in sync "${off}"`); }
      }
      await page.evaluate(toggle);
      await is({ squelch: true }, name + ' closed: squelch back');
    }
    await start(5357000, 'LSB');
    await page.evaluate(() => toggleFreeDV());
    await is(wide('USB'), 'FreeDV on 60 m: USB');
    await page.evaluate(() => toggleFreeDV());
    await page.waitForTimeout(1500);

    await start(29600000, 'FM');
    await page.evaluate(() => window.toggleSstvPanel());
    await mode('FM');
    await is({ mode: 'FM' }, 'SSTV: FM stands');
    await page.evaluate(() => window.toggleSstvPanel());

    await start(7200000, 'LSB');
    await page.evaluate(() => { digiMode = 'FT4'; toggleDigiBar(); });
    await is({ ...wide('USB'), mhz: 7.0475 }, 'FT4 on 40 m');
    await page.evaluate(() => { toggleDigiBar(); digiMode = 'FT8'; });
    await is({ mode: 'LSB', mhz: 7.2, width: 1800, squelch: true }, 'FT4 closed: all back');

    const packet = baud => page.evaluate(b => {
      Packet.state.mode = b; send({ cmd: 'packetSetMode', value: b }); Packet.toggle(); }, baud);
    await start(14105000, 'USB');
    await packet(300);
    await is(wide('USB'), 'packet 300 on USB: 3 kHz, squelch open');
    await page.evaluate(() => Packet.toggle());
    await is({ mode: 'USB', width: 1800, squelch: true }, 'packet closed: filter and squelch back');
    await mode('FM'); await page.waitForTimeout(700);
    await packet(9600);
    await is({ mode: 'DFM', squelch: true }, 'packet 9600: DFM');
    await page.evaluate(() => Packet.toggle());
    await page.waitForTimeout(500);
    await packet(1200);
    await is({ mode: 'DFM' }, 'packet 1200 stays on DFM');
    await page.evaluate(() => { Packet.toggle(); Packet.state.mode = 300; send({ cmd: 'packetSetMode', value: 300 }); });

    await start(14200000, 'USB');
    await mode('DIGU');
    await is({ mode: 'DIGU', squelch: false }, 'DIGU: squelch open');
    await mode('USB');
    await is({ mode: 'USB', squelch: true }, 'DIGU left: squelch back');
    await page.evaluate(() => send({ cmd: 'setSquelch', value: 0 }));
    await page.waitForTimeout(300);
  } finally { await browser.close(); }
  process.exit(fails ? 1 : 0);
})().catch(e => { console.log('FAIL ' + e.stack); process.exit(1); });
