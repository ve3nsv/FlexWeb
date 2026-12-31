// Receiver Voter page. One WebSocket: JSON both ways, the voted audio as
// binary frames ([0x02][0][seq u16][0 u16][int16 PCM at cfg.rate]).
'use strict';

var cfg = null, vote = null, dirData = null;
var ws = null, wsOpen = false, listening = false;
var audioCtx = null, audioNode = null, gainNode = null, audioReady = false;
var hist = {};                 // receiver id -> [{t, heard, voiced, dry}] for the last minute
var events = [];               // recent vote lines, for the video
var lastHeardId = '', heardSince = 0;
var kindsOn = { kiwi: true, web888: true, uber: true, owrx: true };
var filt = { covers: true, free: false };
var dirSort = 'distance';
try { dirSort = localStorage.getItem('voterSort') || 'distance'; } catch (e) {}
var SORTS = [['distance', 'NEAREST'], ['snr', 'BEST SNR'], ['name', 'NAME'], ['country', 'COUNTRY']];
var KIND = { kiwi: 'KIWISDR', web888: 'WEB-888', uber: 'UBERSDR', owrx: 'OPENWEBRX' };
var BANDS = [['160', 1900000, 'LSB'], ['80', 3800000, 'LSB'], ['40', 7200000, 'LSB'], ['20', 14250000, 'USB'],
             ['17', 18130000, 'USB'], ['15', 21300000, 'USB'], ['12', 24950000, 'USB'], ['10', 28400000, 'USB']];
var WIDTHS = { LSB: [2400, 2700, 3000], USB: [2400, 2700, 3000], AM: [6000, 9000], SAM: [6000, 9000], CW: [250, 500], FM: [10000, 12000] };
var DEFW = { LSB: 2700, USB: 2700, AM: 9000, SAM: 9000, CW: 500, FM: 12000 };

function $(id) { return document.getElementById(id); }
function esc(s) { return String(s == null ? '' : s).replace(/[&<>"']/g, function (c) { return ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c]; }); }
function send(o) { if (wsOpen) ws.send(JSON.stringify(o)); }
function btn(label, on, fn, cls) {
    var b = document.createElement('button');
    b.className = 'wf-btn' + (on ? ' active' : ' quiet') + (cls ? ' ' + cls : '');
    b.textContent = label;
    b.onclick = fn;
    return b;
}
function fill(el, list) { el.textContent = ''; list.forEach(function (b) { el.appendChild(b); }); }
function fmtFreq(hz) {
    var s = String(Math.round(hz)).padStart(7, '0');
    return s.slice(0, -6) + '.' + s.slice(-6, -3) + '.' + s.slice(-3);
}
function fmtW(w) { return w >= 1000 ? (w / 1000) + 'k' : String(w); }
function notice(text) {
    var n = $('notice');
    n.textContent = text || '';
    n.hidden = !text;
    clearTimeout(notice.t);
    if (text) notice.t = setTimeout(function () { n.hidden = true; }, 9000);
}

// ---- connection ----
function connect() {
    ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/ws');
    ws.binaryType = 'arraybuffer';
    ws.onopen = function () {
        wsOpen = true;
        $('footConn').textContent = 'connected to the program';
        if (listening) send({ cmd: 'listen', on: true });      // back after a drop
        askDir();
    };
    ws.onclose = function () {
        wsOpen = false;
        $('footConn').textContent = 'connection to the program lost - trying again…';
        setTimeout(connect, 2000);
    };
    ws.onmessage = function (e) {
        if (typeof e.data !== 'string') { onAudio(e.data); return; }
        var m = JSON.parse(e.data);
        if (m.type === 'config') { cfg = m; renderConfig(); renderVote(); askDirSoon(); }
        else if (m.type === 'vote') { voiceAsPlayed(m); later(function () { vote = m; noteHistory(); renderVote(); renderNrNote(); }); }
        else if (m.type === 'log') later(function () { m.lines.forEach(addLog); });
        else if (m.type === 'directory') { dirData = m; renderDir(); }
        else if (m.type === 'dirChanged') askDirSoon();
        else if (m.type === 'refused') { notice(m.error); if ($('linkDlg').open) $('lkNote').textContent = m.error; }
        else if (m.type === 'probe') onProbe(m);
    };
}
setInterval(function () { send({ cmd: 'hb' }); }, 1000);

// The audio is heard later than it arrives: it waits in the audio buffer, then
// in the sound output. What the vote says about that audio is shown as late,
// so the screen and the sound go together. A video takes its sound ahead of
// the sound output, so while one records only the buffer counts.
var shownLate = [], bufDepthMs = 0;
function showDelayMs() {
    if (!listening || !audioReady) return 0;
    var out = VoterRec.active() ? 0 : ((audioCtx.outputLatency || 0) + (audioCtx.baseLatency || 0)) * 1000;
    var nr = vote && vote.nr && vote.nr.delayMs || 0;       // the noise reduction's own delay
    return Math.min(2000, bufDepthMs + out + nr);
}
function later(fn) { shownLate.push({ t: Date.now(), fn: fn }); showDue(); }
function showDue() {
    var due = Date.now() - showDelayMs();
    while (shownLate.length && shownLate[0].t <= due) shownLate.shift().fn();
}
setInterval(showDue, 40);
// "A voice now" is found in a receiver's audio as it arrives, and the vote
// plays that audio bufferMs later (its line-up with the others): the flag is
// taken from that long ago, so a voice mark stands where the voice is heard.
var voiceSeen = {};
function voiceAsPlayed(m) {
    var now = Date.now();
    (m.members || []).forEach(function (x) {
        var q = voiceSeen[x.id] || (voiceSeen[x.id] = []);
        q.push({ t: now, v: !!x.voiced });
        var at = now - Math.max(0, Math.min(3000, x.bufferMs || 0)), v = q[0].v;
        while (q.length > 1 && q[1].t <= at) q.shift();
        if (q[0].t <= at) v = q[0].v;
        x.voiced = v;
    });
}

// ---- audio ----
function startAudio() {
    if (audioCtx) { audioCtx.resume(); return Promise.resolve(); }
    audioCtx = new (window.AudioContext || window.webkitAudioContext)({ sampleRate: cfg.rate, latencyHint: 'interactive' });
    gainNode = audioCtx.createGain();
    gainNode.gain.value = volGain();
    gainNode.connect(audioCtx.destination);
    return audioCtx.audioWorklet.addModule(wfRxWorkletUrl()).then(function () {
        audioNode = new AudioWorkletNode(audioCtx, 'wfweb-audio-processor', { numberOfInputs: 0, outputChannelCount: [1] });
        audioNode.port.onmessage = function (e) {
            var d = e.data;
            if (d && d.depthMs !== undefined) bufDepthMs += (d.depthMs - bufDepthMs) * (bufDepthMs ? 0.3 : 1);
            if (d && d.bufMs !== undefined) $('footBuf').textContent = 'audio buffer ' + Math.round(d.bufMs) + ' ms' + (d.underruns ? ' · ' + d.underruns + ' drop-outs' : '');
        };
        audioNode.connect(gainNode);
        vuNode = audioCtx.createAnalyser();          // the level of what is played, ahead of the volume
        vuNode.fftSize = 2048;
        audioNode.connect(vuNode);
        audioReady = true;
        VoterRec.attach(audioCtx, audioNode);
    });
}
// ---- level meter: the voted audio as played, in dB below full scale ----
// The bar is the loudness (it rises at once and falls 20 dB a second), the
// line the highest peak of the last 1.5 s. Speech sits near -15 when MATCH
// is on; red from -3 is close to clipping.
var vuNode = null, vuBuf = null, vuBar = -90, vuPeak = -90, vuPeakAt = 0, vuNow = -90;
function vuDb(x) { return x > 1e-5 ? 20 * Math.log10(x) : -90; }
function vuStep() {
    var c = $('vu'), g = c.getContext('2d'), W = c.width, H = c.height, lo = -60, now = Date.now();
    var rms = -90, pk = -90;
    if (vuNode && listening) {
        if (!vuBuf) vuBuf = new Float32Array(vuNode.fftSize);
        vuNode.getFloatTimeDomainData(vuBuf);
        var s = 0, p = 0;
        for (var i = 0; i < vuBuf.length; i++) { var v = vuBuf[i]; s += v * v; if (v > p) p = v; else if (-v > p) p = -v; }
        rms = vuDb(Math.sqrt(s / vuBuf.length)); pk = vuDb(p);
    }
    vuBar = Math.max(rms, vuBar - 1);                 // 50 ms a step
    if (pk >= vuPeak || now - vuPeakAt > 1500) { vuPeak = pk; vuPeakAt = now; }
    vuNow = vuBar;
    var x = function (db) { return W * Math.max(0, Math.min(1, (db - lo) / -lo)); };
    g.clearRect(0, 0, W, H);
    var w = x(vuBar), a = x(-12), r = x(-3);
    g.fillStyle = '#3ddc84'; g.fillRect(0, 0, Math.min(w, a), H);
    if (w > a) { g.fillStyle = '#e8c33a'; g.fillRect(a, 0, Math.min(w, r) - a, H); }
    if (w > r) { g.fillStyle = '#ff5252'; g.fillRect(r, 0, w - r, H); }
    g.fillStyle = '#000';
    [-48, -36, -24, -12, -3].forEach(function (d) { g.fillRect(x(d), 0, 2, H); });
    if (vuPeak > lo) { g.fillStyle = vuPeak > -3 ? '#ff5252' : '#fff'; g.fillRect(Math.min(W - 3, x(vuPeak)), 0, 3, H); }
    $('vuDb').textContent = listening && vuNode && vuPeak > -89 ? Math.round(vuBar) + ' dB · peak ' + Math.round(vuPeak) : '';
}
setInterval(vuStep, 50);

function onAudio(buf) {
    if (buf.byteLength < 8) return;
    var pcm = new Int16Array(buf, 6, (buf.byteLength - 6) >> 1);
    VoterRec.feed(pcm);
    if (!audioReady || !listening) return;
    var f = new Float32Array(pcm.length);
    for (var i = 0; i < pcm.length; i++) f[i] = pcm[i] / 32768;
    audioNode.port.postMessage(f, [f.buffer]);
}
function volGain() { var v = +$('vol').value / 100; return v * v * 2; }
function setListening(on) {
    if (on && !cfg) return;
    listening = on;
    if (on) startAudio().then(function () { send({ cmd: 'listen', on: true }); }).catch(function (e) { notice('The browser would not start audio: ' + e.message); listening = false; renderConfig(); });
    else { send({ cmd: 'listen', on: false }); if (audioNode) audioNode.port.postMessage('flush'); if (VoterRec.active()) VoterRec.stop(); }
    renderConfig();
}

// ---- top bar ----
function tune(o) { o.cmd = 'setTune'; send(o); }
function renderConfig() {
    if (!cfg) return;
    $('freq').textContent = fmtFreq(cfg.hz);
    $('footVer').textContent = 'Receiver Voter ' + (cfg.version || '');
    document.title = (cfg.hz / 1000).toFixed(1) + ' kHz - Receiver Voter';
    fill($('steps'), [[-1000, '−1k'], [-100, '−100'], [100, '+100'], [1000, '+1k']].map(function (s) {
        return btn(s[1], false, function () { tune({ hz: cfg.hz + s[0] }); });
    }));
    fill($('bands'), BANDS.map(function (b) {
        var inBand = Math.abs(cfg.hz - b[1]) < b[1] * 0.06;
        return btn(b[0], inBand, function () { tune({ hz: b[1], mode: b[2] }); });
    }));
    fill($('modes'), ['LSB', 'USB', 'AM', 'CW'].map(function (m) {
        return btn(m, cfg.mode === m, function () { tune({ mode: m }); });
    }));
    fill($('filters'), (WIDTHS[cfg.mode] || [2700]).map(function (w) {
        return btn(fmtW(w), cfg.width === w, function () { tune({ width: w }); });
    }));
    var sb = $('startBtn');
    sb.textContent = listening ? 'STOP' : 'START LISTENING';
    sb.classList.toggle('on', listening);
    fill($('autoBtns'), [btn('ON', cfg.auto, function () { send({ cmd: 'setAuto', on: true }); }),
                         btn('OFF', !cfg.auto, function () { send({ cmd: 'setAuto', on: false }); })]
        .concat([3, 4, 6].map(function (n) { return btn('KEEP ' + n, cfg.auto && cfg.autoTarget === n, function () { send({ cmd: 'setAuto', on: true, target: n }); }); })));
    renderNr();
    fill($('matchBtns'), [btn('ON', cfg.match, function () { send({ cmd: 'setVote', match: true }); }),
                          btn('OFF', !cfg.match, function () { send({ cmd: 'setVote', match: false }); })]);
    fill($('goodBtns'), [[0, 'OFF'], [12, '12'], [20, '20'], [25, '25 dB']].map(function (g) {
        return btn(g[1], cfg.good === g[0], function () { send({ cmd: 'setVote', good: g[0] }); });
    }));
    fill($('holdBtns'), [0.8, 1.2, 2.0].map(function (h) {
        return btn(h.toFixed(1) + (h === 2 ? ' s' : ''), Math.abs(cfg.hold - h) < 0.01, function () { send({ cmd: 'setVote', hold: h }); });
    }));
    $('autoNote').textContent = cfg.auto && !cfg.grid ? 'No grid is set: AUTOMATIC picks by signal to noise anywhere in the world. Give MY GRID to get receivers near you.' : '';
    if (document.activeElement !== $('call')) $('call').value = cfg.callsign || '';
    if (document.activeElement !== $('grid')) $('grid').value = cfg.grid || '';
}
$('startBtn').onclick = function () { setListening(!listening); };
$('vol').oninput = function () { if (gainNode) gainNode.gain.value = volGain(); try { localStorage.setItem('voterVol', $('vol').value); } catch (e) {} };
try { var sv = localStorage.getItem('voterVol'); if (sv !== null) $('vol').value = sv; } catch (e) {}
$('call').onchange = function () { send({ cmd: 'setStation', callsign: $('call').value }); };
$('grid').onchange = function () { send({ cmd: 'setStation', grid: $('grid').value }); askDirSoon(); };
$('freqBox').onclick = function () {
    var i = $('freqIn');
    i.hidden = false; i.value = (cfg.hz / 1000).toFixed(2); i.focus(); i.select();
};
$('freqIn').onkeydown = function (e) {
    if (e.key === 'Escape') { this.hidden = true; return; }
    if (e.key !== 'Enter') return;
    var k = parseFloat(this.value.replace(',', '.'));
    if (k > 0) { if (k < 60) k *= 1000; tune({ hz: Math.round(k * 1000) }); }      // "7.185" = MHz
    this.hidden = true;
};
$('freqIn').onblur = function () { this.hidden = true; };
$('freqBox').addEventListener('wheel', function (e) {
    e.preventDefault();
    if (cfg) { cfg.hz += (e.deltaY < 0 ? 1 : -1) * (e.shiftKey ? 1000 : 100); $('freq').textContent = fmtFreq(cfg.hz); tune({ hz: cfg.hz }); }
}, { passive: false });

// ---- noise reduction (after the vote; FlexWeb's keys) ----
function nrSet(o) { o.cmd = 'setNr'; send(o); }
function renderNr() {
    var n = cfg.nr || {}, on = !!n.nnr, nnr = n.nrKind === 0;
    var pick = [btn('OFF', !on, function () { nrSet({ nnr: 0 }); }),
                btn('NNR', on && nnr, function () { nrSet({ nnr: 1, nrKind: 0 }); }),
                btn('NR2', on && !nnr, function () { nrSet({ nnr: 1, nrKind: 1 }); })];
    fill($('nrBtns'), pick);
    fill($('nrTop'), [btn('OFF', !on, function () { nrSet({ nnr: 0 }); }),
                      btn('NNR', on && nnr, function () { nrSet({ nnr: 1, nrKind: 0 }); }),
                      btn('NR2', on && !nnr, function () { nrSet({ nnr: 1, nrKind: 1 }); })]);
    fill($('nrModel'), nnr ? [btn('STANDARD', n.nnrModel === 0, function () { nrSet({ nnrModel: 0 }); }),
                              btn('PREMIUM', n.nnrModel === 1, function () { nrSet({ nnrModel: 1 }); })] : []);
    var amt = $('nrAmt');
    if (document.activeElement !== amt) {
        if (nnr) { amt.min = 0; amt.max = 100; amt.value = n.nnrStrength; }
        else { amt.min = 50; amt.max = 200; amt.value = n.nr2Max; }
    }
    $('nrAmtLab').textContent = (nnr ? 'Strength ' + n.nnrStrength : 'Reduction ' + (n.nr2Max / 100).toFixed(2));
    amt.oninput = function () {
        var v = +amt.value;
        if (nnr) { n.nnrStrength = v; nrSet({ nnrStrength: v }); } else { n.nr2Max = v; nrSet({ nr2Max: v }); }
        $('nrAmtLab').textContent = (nnr ? 'Strength ' + v : 'Reduction ' + (v / 100).toFixed(2));
    };
    renderNrNote();
}
// What is really running, from the program (the ladder may have stepped down).
function renderNrNote() {
    var s = vote && vote.nr, on = cfg && cfg.nr && cfg.nr.nnr, t = '';
    if (on && s) {
        if (s.note === 'standard') t = 'Premium is too slow on this computer: Standard is used for now.';
        else if (s.note === 'nr2') t = 'NNR is too slow on this computer: NR2 is used for now.';
        else if (s.note === 'pass') t = 'The noise reduction fell behind: the audio is passed as it is until it catches up.';
        else if (s.note === 'failed') t = 'The noise reduction could not start.';
    }
    $('nrNote').textContent = t;
}
// ---- the vote ----
function memberOf(id) {
    var ms = vote && vote.members || [];
    for (var i = 0; i < ms.length; i++) if (ms[i].id === id) return ms[i];
    return null;
}
function sText(m) {
    if (m.level === undefined) return '—';
    if (!m.levelDbm) return Math.round(m.level) + ' dB';
    var s = (m.level + 127) / 6;                         // S9 = -73 dBm
    return s <= 9 ? 'S' + Math.max(0, Math.round(s)) : 'S9+' + Math.round(m.level + 73);
}
function timeLeft(s) {
    if (s === undefined) return '—';
    var h = Math.floor(s / 3600), m = Math.floor(s % 3600 / 60);
    return (h ? h + ' h ' : '') + m + ' m';
}
function nowCell(r, m) {
    if (!r.member) return ['q', 'OUT', ''];
    if (!listening || !vote || !vote.listening) return ['q', 'READY', ''];
    if (!m) return ['q', 'STARTING', ''];
    if (m.state !== 'listening') {
        var d = m.detail || '';
        var refusal = /busy|in use|limit|password|refus|allow|kick|banned|too many|exclusive|does not cover|approved|disabled/i.test(d);
        var full = /busy|in use|too many/i.test(d);
        if (m.state === 'connecting') return ['q', 'CONNECTING', d];
        return [m.state === 'failed' ? 'e' : 'w', full ? 'FULL' : refusal ? 'REFUSES' : 'NO ANSWER', d || 'no answer from the receiver'];
    }
    if (vote.heard === r.id) return ['h', 'HEARD', ''];
    if (m.other) return ['w', 'OTHER QSO', 'hears a different conversation from the others; not picked while it does (LOCK still plays it)'];
    if (m.stallMs) return ['w', 'STALLS ' + m.stallMs + ' ms', 'its audio keeps stopping; it loses the vote while stopped'];
    if (m.lateMs) return ['w', 'LATE +' + m.lateMs + ' ms', 'arrives well after the others; not waited for'];
    if (m.slowMs) return ['w', 'LAGGING +' + m.slowMs + ' ms', 'every receiver is held this much longer for it'];
    if (!m.live) return ['w', 'NO AUDIO', ''];
    if (m.voiced) return ['v', 'VOICE', ''];
    return ['q', 'QUIET', ''];
}
var rowSig = '';
var tablePressed = false;
document.addEventListener('pointerdown', function (e) { tablePressed = !!(e.target.closest && e.target.closest('#voteRows')); }, true);
['pointerup', 'pointercancel'].forEach(function (n) { document.addEventListener(n, function () { setTimeout(function () { tablePressed = false; }, 0); }, true); });
function renderVote() {
    if (!cfg) return;
    var rs = cfg.receivers, tb = $('voteRows');
    $('emptyNote').hidden = rs.length > 0;
    $('voteTable').hidden = !rs.length;
    var inVote = rs.filter(function (r) { return r.member; }).length;
    $('navVote').textContent = rs.length ? inVote + ' receiver' + (inVote === 1 ? '' : 's') : 'none yet';
    $('holdNote').textContent = vote && vote.hold === 'cw' ? 'CW / narrow filter: not voting, one receiver is kept' : '';
    var html = rs.map(function (r) {
        var m = memberOf(r.id), nc = nowCell(r, m), snr = m && m.snr !== undefined ? m.snr : null;
        var pct = snr === null ? 0 : Math.max(2, Math.min(100, snr / 35 * 100));
        var left = m && m.dailyLeftS !== undefined ? m.dailyLeftS : undefined;
        return '<tr class="' + (vote && vote.heard === r.id && listening ? 'heard' : '') + (r.member ? '' : ' out') + '">' +
            '<td class="nm"><span class="t">' + esc(r.name) + '</span>' + (r.pool > 1 ? '<span class="tag">' + r.pool + ' RECEIVERS</span>' : '') +
              (r.auto ? '<span class="tag">AUTO</span>' : '') + (m && m.tuneHz ? '<span class="tag">RETUNED ' + m.tuneHz + ' Hz</span>' : '') +
              (nc[2] ? '<small class="why">' + esc(nc[2]) + '</small>' : '') + '</td>' +
            '<td><span class="kind">' + (KIND[r.kind] || esc(r.kind)) + '</span></td>' +
            '<td><span class="st ' + nc[0] + '">' + esc(nc[1]) + '</span></td>' +
            '<td>' + (snr === null ? '<span class="mono">—</span>' : '<div class="snr"><div class="bar"><i class="' + (snr >= 17 ? '' : snr >= 9 ? 'm' : 'l') + '" style="width:' + pct + '%"></i></div><span class="num">' + Math.round(snr) + ' dB</span></div>') + '</td>' +
            '<td class="mono">' + (m && m.state === 'listening' ? sText(m) : '—') + '</td>' +
            '<td class="mono">' + (m && m.live ? m.bufferMs + ' ms' : '—') + '</td>' +
            '<td class="mono' + (left !== undefined && left < 900 ? ' amber' : '') + '">' + timeLeft(left) + '</td>' +
            '<td><button class="star' + (cfg.home === r.id ? ' on' : '') + '" data-a="home" data-id="' + r.id + '" title="Home receiver">' + (cfg.home === r.id ? '★' : '☆') + '</button></td>' +
            '<td>' + (r.member ? '<button class="wf-btn ' + (cfg.lock === r.id ? 'active' : 'quiet') + '" data-a="lock" data-id="' + r.id + '">' + (cfg.lock === r.id ? 'LOCKED' : 'LOCK') + '</button> ' : '') +
              '<button class="wf-btn quiet" data-a="member" data-id="' + r.id + '">' + (r.member ? 'TAKE OUT' : 'PUT IN') + '</button> ' +
              '<button class="wf-btn quiet" data-a="remove" data-id="' + r.id + '" >REMOVE</button></td></tr>';
    }).join('');
    // Never while a key of the table is held down: the click would be lost with the old key.
    if (html !== rowSig && !tablePressed) { rowSig = html; tb.innerHTML = html; }
    var heardName = '';
    rs.forEach(function (r) { if (vote && vote.heard === r.id) heardName = r.name; });
    var live = (vote && vote.members || []).filter(function (m) { return m.state === 'listening'; }).length;
    $('liveNote').textContent = !listening ? 'Receivers are contacted only while you listen.'
        : live ? 'Playing ' + (heardName || '…') + ' · ' + live + ' receiver' + (live > 1 ? 's' : '') + ' in the vote' : 'Waiting for the receivers…';
    drawLanes();
}
$('voteRows').onclick = function (e) {
    var b = e.target.closest('button[data-a]');
    if (!b) return;
    var id = b.dataset.id, a = b.dataset.a;
    if (a === 'home') send({ cmd: 'setVote', home: cfg.home === id ? '' : id });
    else if (a === 'lock') send({ cmd: 'setVote', lock: cfg.lock === id ? '' : id });
    else if (a === 'member') { var r = cfg.receivers.filter(function (x) { return x.id === id; })[0]; send({ cmd: 'setMember', id: id, on: !r.member }); }
    else if (a === 'remove') {
        // A window of the page's own: the browser's "confirm" stops the page, and the audio with it.
        var r = (cfg.receivers || []).filter(function (x) { return x.id === id; })[0];
        $('askText').textContent = 'Remove ' + (r ? r.name : 'this receiver') + ' from your list?';
        $('askYes').onclick = function () { $('askDlg').close(); send({ cmd: 'removeReceiver', id: id }); };
        $('askNo').onclick = function () { $('askDlg').close(); };
        $('askDlg').showModal();
    }
};

function noteHistory() {
    var now = Date.now();
    (vote.members || []).forEach(function (m) {
        var h = hist[m.id] || (hist[m.id] = []);
        h.push({ t: now, heard: vote.heard === m.id && m.live, voiced: !!m.voiced, dry: m.state === 'listening' && !m.live });
        while (h.length && now - h[0].t > 61000) h.shift();
    });
    if (vote.heard !== lastHeardId) { lastHeardId = vote.heard; heardSince = now; }
}
function laneRows() {
    return (cfg ? cfg.receivers : []).filter(function (r) { return r.member && hist[r.id]; });
}
// Shared by the page and the recording: one lane per receiver, last minute.
function paintLanes(g, x, y, w, rowH, gap, rows, labelW, font, col) {
    var now = Date.now();
    rows.forEach(function (r, i) {
        var top = y + i * (rowH + gap);
        g.fillStyle = col.text; g.font = font; g.textBaseline = 'middle'; g.textAlign = 'left';
        var maxC = labelW > 150 ? 22 : 14;
        if (labelW) g.fillText(r.name.length > maxC ? r.name.slice(0, maxC - 1) + '…' : r.name, x, top + rowH / 2);
        var lx = x + labelW, lw = w - labelW;
        g.fillStyle = col.lane; g.fillRect(lx, top, lw, rowH);
        (hist[r.id] || []).forEach(function (p) {
            var px = lx + lw * (1 - (now - p.t) / 60000), pw = Math.max(1.5, lw * 0.1 / 60 + 0.6);
            if (px < lx) return;
            if (p.heard) {
                g.fillStyle = col.heard; g.fillRect(px, top, pw, rowH);
                if (p.voiced) { g.fillStyle = col.heardVoice; g.fillRect(px, top + rowH * 0.3, pw, rowH * 0.4); }
            }
            else if (p.dry) { g.fillStyle = col.dry; g.fillRect(px, top, pw, rowH); }
            else if (p.voiced) { g.fillStyle = col.voice; g.fillRect(px, top + rowH * 0.3, pw, rowH * 0.4); }
        });
    });
}
function drawLanes() {
    var c = $('lanes'), rows = laneRows();
    var cssW = c.clientWidth || 800, dpr = window.devicePixelRatio || 1;
    var rowH = 22, gap = 8, h = Math.max(70, rows.length * (rowH + gap) + 32);
    c.style.height = h + 'px';
    if (c.width !== Math.round(cssW * dpr) || c.height !== Math.round(h * dpr)) { c.width = Math.round(cssW * dpr); c.height = Math.round(h * dpr); }
    var g = c.getContext('2d');
    g.setTransform(dpr, 0, 0, dpr, 0, 0);
    g.clearRect(0, 0, cssW, h);
    paintLanes(g, 10, 8, cssW - 20, rowH, gap, rows, 190, '700 14px system-ui, sans-serif',
               { text: '#ccc', lane: '#111', heard: '#4fc3f7', heardVoice: '#0d5f8a', voice: '#2c7a47', dry: '#e8c33a' });
    g.fillStyle = '#999'; g.font = '13px monospace'; g.textBaseline = 'alphabetic';
    ['−60 s', '−45', '−30', '−15', 'now'].forEach(function (t, i) {
        g.textAlign = i === 0 ? 'left' : i === 4 ? 'right' : 'center';
        g.fillText(t, 200 + (cssW - 210) * i / 4, h - 6);
    });
}
setInterval(function () { if (listening && view === 'vote') drawLanes(); }, 500);
window.addEventListener('resize', drawLanes);

// The program's log lines: the page shows none (they are in voter.log);
// the last vote lines go into a video recording.
function addLog(line) {
    if (/Vote (picked|moved)|Over ended|stalling|dropped|added auto/.test(line)) { events.push(line); if (events.length > 4) events.shift(); }
}

// ---- the three views ----
var view = 'vote';
try { view = localStorage.getItem('voterView') || 'vote'; } catch (e) {}
function showView(v) {
    if (!$('v-' + v)) v = 'vote';
    view = v;
    try { localStorage.setItem('voterView', v); } catch (e) {}
    ['vote', 'find', 'set'].forEach(function (k) { $('v-' + k).hidden = k !== v; });
    Array.prototype.forEach.call($('nav').children, function (b) { b.classList.toggle('on', b.dataset.v === v); });
    if (v === 'vote') drawLanes();
    if (v === 'find') askDir();
}
$('nav').onclick = function (e) { var b = e.target.closest('button[data-v]'); if (b) showView(b.dataset.v); };
document.addEventListener('click', function (e) { var b = e.target.closest('button[data-go]'); if (b) showView(b.dataset.go); });

// ---- finding receivers ----
var dirTimer = 0;
function askDir() {
    if (!cfg) return;
    send({ cmd: 'dir', hz: cfg.hz, covers: filt.covers, free: filt.free, up: true, text: $('find').value,
           kinds: Object.keys(kindsOn).filter(function (k) { return kindsOn[k]; }), sort: dirSort,
           limit: dirSort === 'name' || dirSort === 'country' ? 2000 : 100 });      // A to Z needs the whole list
}
function askDirSoon() { clearTimeout(dirTimer); dirTimer = setTimeout(askDir, 300); }
$('find').oninput = askDirSoon;
function renderChips() {
    fill($('kindChips'), Object.keys(KIND).map(function (k) {
        return btn(KIND[k], kindsOn[k], function () { kindsOn[k] = !kindsOn[k]; renderChips(); askDir(); });
    }));
    fill($('filterChips'), [
        btn('COVERS ' + (cfg ? (cfg.hz / 1e6).toFixed(3) : '') + ' MHz', filt.covers, function () { filt.covers = !filt.covers; renderChips(); askDir(); }),
        btn('FREE CHANNEL', filt.free, function () { filt.free = !filt.free; renderChips(); askDir(); })
    ]);
    fill($('sortChips'), SORTS.map(function (o) {
        return btn(o[1], dirSort === o[0], function () {
            dirSort = o[0];
            try { localStorage.setItem('voterSort', dirSort); } catch (e) {}
            renderChips(); askDir();
        });
    }));
}
function savedUrls() {
    var s = {};
    (cfg ? cfg.receivers : []).forEach(function (r) { r.url.split(' ').forEach(function (u) { s[u.replace(/\/+$/, '')] = 1; }); });
    return s;
}
function renderDir() {
    renderChips();
    var d = dirData, have = savedUrls();
    var age = d.listsAt ? Math.round((Date.now() - d.listsAt) / 60000) : -1;
    $('navFind').textContent = d.total ? d.total + ' listed' : '';
    $('dirNote').textContent = d.total ? d.total + ' on the public lists' + (d.unchecked ? ' · ' + d.unchecked + ' still to be checked' : '') + (age >= 0 ? ' · lists read ' + (age < 1 ? 'just now' : age + ' min ago') : '')
        : 'reading the public lists…';
    var html = d.rows.map(function (e, i) {
        var added = e.urls.some(function (u) { return have[u.replace(/\/+$/, '')]; });
        var bits = [];
        if (e.km !== undefined) bits.push(e.km + ' km');
        if (e.country && dirSort !== 'country') bits.push(esc(e.country));
        bits.push(KIND[e.kind]);
        if (e.status === 'up') {
            if (e.usersMax > 0) bits.push(e.users >= e.usersMax ? '<span class="amber">full (' + e.users + ' of ' + e.usersMax + ')</span>' : '<b>' + (e.usersMax - e.users) + ' of ' + e.usersMax + ' free</b>');
            else bits.push('<b>up</b>');
        } else if (e.status === 'down') bits.push('<span class="amber">not answering</span>');
        else bits.push('not checked yet');
        if (e.snr > 0) bits.push('SNR ' + e.snr + ' dB');
        var note = e.refused ? 'refused this program: ' + e.refused : e.note;
        var head = '';
        if (dirSort === 'country' && (i === 0 || d.rows[i - 1].country !== e.country)) {
            var n = d.rows.filter(function (x) { return x.country === e.country; }).length;
            head = '<div class="dirHead">' + esc(e.country || 'Place not known') + '<small>' + n + '</small></div>';
        }
        return head + '<div class="dir' + (e.urls.length > 1 ? ' pool' : '') + (e.refused || e.status === 'down' ? ' off' : '') + '">' +
            '<span class="t" title="' + esc(e.name) + '">' + esc(e.name) + (e.urls.length > 1 ? '<span class="tag">' + e.urls.length + ' RECEIVERS · ONE ENTRY</span>' : '') + '</span>' +
            '<button class="wf-btn ' + (added ? 'active' : e.refused ? 'quiet' : '') + '" data-i="' + i + '"' + (added ? ' disabled' : '') + '>' + (added ? 'ADDED' : e.refused ? 'REFUSES · ADD' : 'ADD') + '</button>' +
            '<span class="s">' + bits.join(' · ') + (note ? '<br><span class="' + (e.refused ? 'amber' : '') + '">' + esc(note) + '</span>' : '') + '</span></div>';
    }).join('');
    if (dirSort === 'distance' && !d.haveHome && d.total) $('dirNote').textContent += ' · set MY GRID to sort by distance';
    if (html && html === renderDir.last) return;
    renderDir.last = html;
    $('dirRows').innerHTML = html || '<div class="s none">' +
        (d.total ? 'No receiver matches. Try other filters' + (d.haveHome ? '.' : ', and set your grid for distances.') : (d.listErrors.length ? 'The lists could not be read (' + esc(d.listErrors.join('; ')) + '). Is this computer online?' : 'Reading the public lists…')) + '</div>';
    if (d.listErrors.length && d.total) $('dirNote').textContent += ' · not read: ' + d.listErrors.join('; ');
}
$('dirRows').onclick = function (e) {
    var b = e.target.closest('button[data-i]');
    if (!b || !dirData) return;
    var r = dirData.rows[+b.dataset.i];
    send({ cmd: 'addReceiver', name: r.name.slice(0, 64), url: r.urls.join(' '), kind: r.kind });
};
$('dirRefresh').onclick = function () { send({ cmd: 'dirRefresh' }); $('dirNote').textContent = 'reading the public lists…'; };
$('addLink').onclick = function () { $('lkNote').textContent = ''; $('lkUrl').value = $('lkName').value = $('lkPass').value = ''; $('lkKind').value = ''; $('linkDlg').showModal(); };
var pendingAdd = null;
$('lkAdd').onclick = function () {
    var url = $('lkUrl').value.trim(), kind = $('lkKind').value;
    if (!url) { $('lkNote').textContent = 'Give the receiver\'s link.'; return; }
    pendingAdd = { cmd: 'addReceiver', url: url, name: $('lkName').value.trim(), password: $('lkPass').value, kind: kind };
    if (kind) { send(pendingAdd); pendingAdd = null; watchAdd(); return; }
    $('lkNote').textContent = 'Asking the receiver what it is…';
    send({ cmd: 'probe', url: url.split(/[\s,;]+/)[0].replace(/:(\d+)-\d+$/, ':$1') });
};
function onProbe(m) {
    if (!pendingAdd) return;
    if (!m.ok) { $('lkNote').textContent = (m.error || 'No KiwiSDR, Web-888 or UberSDR answers there.') + ' If it is an OpenWebRX, pick that type.'; return; }
    pendingAdd.kind = m.kind;
    if (!pendingAdd.name) pendingAdd.name = (m.name || '').slice(0, 64);
    send(pendingAdd);
    pendingAdd = null;
    watchAdd();
}
function watchAdd() {
    var n = cfg.receivers.length;
    setTimeout(function () { if (cfg.receivers.length > n) $('linkDlg').close(); }, 600);
}

// ---- recording ----
$('recBtn').onclick = function () {
    if (VoterRec.active()) { VoterRec.stop(); return; }
    $('recMenu').hidden = !$('recMenu').hidden;
};
$('recMenu').onclick = function (e) {
    var k = e.target.dataset.rec;
    if (!k) return;
    $('recMenu').hidden = true;
    if (!listening) { notice('Start listening first: the recording is of what is played.'); return; }
    VoterRec.start(k, { rate: cfg.rate });
};
VoterRec.onState = function (on, text) {
    $('recBtn').classList.toggle('on', on);
    $('recBtn').textContent = on ? '● ' + text : 'REC';
    if (!on && text) notice(text);
};
// What the video shows, read from the page's state.
VoterRec.view = function () {
    var rows = laneRows().map(function (r) {
        var m = memberOf(r.id) || {}, nc = nowCell(r, memberOf(r.id));
        return { id: r.id, name: r.name, kind: KIND[r.kind], pool: r.pool, state: nc[1].split(' ')[0], cls: nc[0], snr: m.snr, s: m.state === 'listening' ? sText(m) : '' };
    });
    var heard = rows.filter(function (r) { return vote && vote.heard === r.id; })[0] || null;
    return { hz: cfg.hz, mode: cfg.mode, width: cfg.width, callsign: cfg.callsign, rows: rows, heard: heard,
             heardFor: heardSince ? Math.round((Date.now() - heardSince) / 1000) : 0, events: events.slice(-3), paintLanes: paintLanes, levelDb: vuBar, peakDb: vuPeak };
};

showView(view);
connect();
