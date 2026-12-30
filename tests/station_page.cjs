// The start page with several radios, and one operator per radio, in three
// browsers. Run by tests/test_station.py:
//   node station_page.cjs <https url> <cookie alex> <cookie sam> <cookie lee> [folder for pictures]
let chromium;
try { ({ chromium } = require('playwright')); } catch (e) { console.log('SKIP no playwright'); process.exit(3); }
const [url, alexKey, samKey, leeKey, pics] = process.argv.slice(2);

(async () => {
  let browser;
  try { browser = await chromium.launch({ args: ['--no-sandbox', '--use-fake-device-for-media-stream', '--use-fake-ui-for-media-stream'] }); }
  catch (e) { console.log('SKIP ' + e.message.split('\n')[0]); process.exit(3); }
  let fails = 0;
  const open = async (key, size) => {
    const c = await browser.newContext({ ignoreHTTPSErrors: true, viewport: size || { width: 1280, height: 800 }, deviceScaleFactor: pics ? 2 : 1 });
    await c.addCookies([{ name: 'wfweb_session', value: key, url }]);
    const p = await c.newPage();
    p.on('pageerror', e => { fails++; console.log('FAIL page error: ' + e.message); });
    await p.goto(url);
    return p;
  };
  const ok = async (what, test, page, arg) => {
    let r = false, end = Date.now() + 15000;
    while (!r && Date.now() < end) {
      try { r = await page.evaluate(test, arg); } catch (e) { if (!/navigation|destroyed|is not defined/.test(e.message)) throw e; }
      if (!r) await page.waitForTimeout(100);
    }
    console.log((r ? 'ok   ' : 'FAIL ') + what);
    if (!r) { fails++; console.log('     card: ' + await page.evaluate(() => document.getElementById('stationCard').innerText + ' | list: ' + document.getElementById('stationList').innerText).catch(() => '')); }
  };
  const row = (n) => `.st-row[data-radio="${n}"]`;
  const shot = async (page, name) => { if (pics) await page.screenshot({ path: `${pics}/${name}.png` }); };
  // A tap on a radio's page: the button must be the topmost thing where it is.
  const tap = async (page, sel) => {
    const hit = await page.evaluate(q => {
      const e = [].filter.call(document.querySelectorAll(q[0]), x => !q[1] || x.textContent.includes(q[1])).pop();
      if (!e) return 'not there';
      const b = e.getBoundingClientRect(), top = document.elementFromPoint(b.left + b.width / 2, b.top + b.height / 2);
      if (top !== e && !e.contains(top)) return 'covered by ' + (top && (top.id || top.className));
      e.click();
      return '';
    }, sel);
    if (hit) { fails++; console.log('FAIL ' + sel.join(' ') + ': ' + hit); }
  };
  const says = t => document.getElementById('stationCard').innerText.includes(t) && !document.getElementById('stationCard').hidden;
  const rowIs = ([n, state, btn, take]) => { const r = document.querySelector(`.st-row[data-radio="${n}"]`); if (!r) return false;
    return r.querySelector('.st-state').textContent.includes(state) && r.querySelector('.st-btn').textContent === btn && !r.querySelector('.st-take').hidden === take; };
  try {
    const alex = await open(alexKey), sam = await open(samKey), lee = await open(leeKey);
    await ok('both radios free', rowIs, alex, ['IC-7610', 'Free', 'OPERATE', false]);
    await ok('signed in as', () => document.getElementById('stationWho').innerText.startsWith('Signed in as alex'), alex);
    await ok('a listener is offered LISTEN', rowIs, lee, ['My Flex', 'Free', 'LISTEN', false]);
    await sam.click(row('IC-7610') + ' .st-btn');
    await ok('sam operates', () => stationState && stationState.mine && !guestView && currentFreq > 0 && document.getElementById('startupOverlay').style.display === 'none', sam);
    await ok('sound is on', () => audioEnabled && audioCtx.state === 'running', sam);
    await ok('alex sees who has it', rowIs, alex, ['IC-7610', 'In use by sam', 'LISTEN', true]);
    await ok('... and where it is', () => /MHz/.test(document.querySelector('.st-row[data-radio="IC-7610"] .st-about').textContent), alex);
    await ok('a listener may not take it over', rowIs, lee, ['IC-7610', 'In use by sam', 'LISTEN', false]);
    await alex.setViewportSize({ width: 390, height: 780 }); await shot(alex, 'start-phone'); await alex.setViewportSize({ width: 1280, height: 800 });
    await shot(alex, 'start');
    // Reload: still sam's radio, no start page.
    await sam.reload();
    await ok('sam reloads and still has it', () => stationState && stationState.mine, sam);
    await lee.click(row('IC-7610') + ' .st-btn');
    await ok('lee listens', says, lee, 'Listening only');
    await shot(lee, 'listening');
    // Take over.
    await alex.click(row('IC-7610') + ' .st-take');
    await alex.waitForTimeout(100); await shot(alex, 'takeover-ask');
    await alex.click('#stationAsk .no');
    await ok('CANCEL leaves it', () => document.getElementById('stationShade').hidden && !stationName(), alex);
    await alex.click(row('IC-7610') + ' .st-take');
    await alex.click('#stationAsk .rd');
    await ok('sam is warned', says, sam, 'alex is taking over this radio');
    // A reload without a tap: this browser wants one for the sound, and the
    // warning shows over that screen too.
    await ok('a start button for the sound', () => document.getElementById('startupOverlay').classList.contains('tap') || audioCtx.state === 'running', sam);
    await ok('the warning is on top', () => { const b = document.querySelector('#stationCard .go').getBoundingClientRect(); return document.elementFromPoint(b.left + 5, b.top + 5).classList.contains('go'); }, sam);
    if (await sam.evaluate(() => document.getElementById('startupOverlay').classList.contains('tap'))) await tap(sam, ['#stationTap']);
    await ok('sound again after the reload', () => audioCtx.state === 'running' && document.getElementById('startupOverlay').style.display === 'none', sam);
    await shot(sam, 'takeover-warning');
    await tap(sam, ['#stationCard .go']);
    await ok('LET GO NOW: alex has it', () => stationState && stationState.mine && !guestView && document.getElementById('stationCard').hidden, alex);
    await ok('sam listens', () => guestView && /alex is operating the IC-7610/.test(document.getElementById('stationCard').innerText), sam);
    await sam.evaluate(() => { document.body.classList.add('station-slim'); }); await shot(sam, 'listening-later');
    // Another radio: only alex moves, the IC-7610 is free.
    await alex.evaluate(() => { togglePanel('radio'); }); await alex.waitForTimeout(150); await shot(alex, 'radio-menu');
    await tap(alex, ['#radioBody .ov-btn', 'My Flex']);
    await ok('alex is on the Flex', () => stationName() === 'My Flex' && stationState && stationState.mine && /flex/i.test(rigModelName), alex);
    await ok('sam is offered the radio', says, sam, 'Nobody is operating the IC-7610');
    await tap(sam, ['#stationCard .go']);
    await ok('sam operates again', () => stationState.mine && !guestView && document.getElementById('stationCard').hidden, sam);
    // DISCONNECT frees it, back to the start page.
    await sam.evaluate(() => { discBtnClick(); discBtnClick(); });
    await ok('sam left', () => /free|released/.test((document.getElementById('discText') || {}).textContent || ''), sam);
    await shot(sam, 'disconnected');
    await tap(sam, ['#discScreen button', 'OTHER RADIOS']);
    await ok('sam is on the start page', rowIs, sam, ['My Flex', 'In use by alex', 'LISTEN', false]);
    await ok('the IC-7610 is free', rowIs, sam, ['IC-7610', 'Free', 'OPERATE', false]);
  } catch (e) { fails++; console.log('FAIL ' + e.message.split('\n').slice(0, 6).join(' / ')); }
  await browser.close();
  process.exit(fails ? 1 : 0);
})();
