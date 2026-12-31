// Recording for the Receiver Voter page: what is played, as an MP3 (lamejs
// in a worker, as FlexWeb's recorder does) or as a video of the vote
// (a 1280x720 canvas through MediaRecorder, the voted audio as its sound).
// The audio recorded is the voted audio before the VOLUME slider.
'use strict';

var VoterRec = (function () {
    var kind = '', startedAt = 0, timer = 0, opts = null;
    var worker = null, parts = [];
    var ctx = null, node = null, dest = null, mr = null, canvas = null, drawTimer = 0, chunks = [], mime = '';
    var recCtx = null, recOut = null, mimes = [], emptyTimer = 0;
    var api = { onState: function () {}, view: function () { return null; } };

    function stamp() {
        var d = new Date(), p = function (n) { return String(n).padStart(2, '0'); };
        return d.getUTCFullYear() + p(d.getUTCMonth() + 1) + p(d.getUTCDate()) + '-' + p(d.getUTCHours()) + p(d.getUTCMinutes()) + p(d.getUTCSeconds()) + 'Z';
    }
    function save(blob, ext) {
        var v = api.view(), a = document.createElement('a');
        a.href = URL.createObjectURL(blob);
        a.download = 'voter-' + stamp() + (v ? '-' + Math.round(v.hz / 1000) + 'kHz' : '') + '.' + ext;
        document.body.appendChild(a);
        a.click();
        setTimeout(function () { URL.revokeObjectURL(a.href); a.remove(); }, 5000);
    }
    function elapsed() {
        var s = Math.floor((Date.now() - startedAt) / 1000);
        return String(Math.floor(s / 60)).padStart(2, '0') + ':' + String(s % 60).padStart(2, '0');
    }

    // The MP3 worker, built from text; lamejs comes by absolute URL.
    function mp3Worker() {
        var enc = null;
        onmessage = function (e) {
            var m = e.data;
            if (m.k === 'init') {
                try { importScripts(m.url); enc = new lamejs.Mp3Encoder(1, m.rate, m.kbps); } catch (err) { postMessage({ k: 'error', text: String(err) }); }
            } else if (m.k === 'pcm' && enc) {
                var out = enc.encodeBuffer(m.pcm);
                if (out.length) postMessage({ k: 'data', buf: new Uint8Array(out) });
            } else if (m.k === 'end') {
                if (enc) { var tail = enc.flush(); if (tail.length) postMessage({ k: 'data', buf: new Uint8Array(tail) }); }
                postMessage({ k: 'done' });
            }
        };
    }

    api.attach = function (audioCtx, audioNode) { ctx = audioCtx; node = audioNode; };
    api.active = function () { return !!kind; };

    api.start = function (k, o) {
        if (kind) return;
        opts = o;
        if (k === 'audio') {
            parts = [];
            worker = new Worker(URL.createObjectURL(new Blob(['(' + mp3Worker.toString() + ')();'], { type: 'application/javascript' })));
            worker.onmessage = function (e) {
                var m = e.data;
                if (m.k === 'data') parts.push(m.buf);
                else if (m.k === 'error') { fail('The MP3 encoder did not start: ' + m.text); }
                else if (m.k === 'done') { if (parts.length) save(new Blob(parts, { type: 'audio/mpeg' }), 'mp3'); worker.terminate(); worker = null; }
            };
            worker.postMessage({ k: 'init', url: new URL('lamejs/lame.min.js', location.href).href, rate: o.rate, kbps: 64 });
        } else {
            if (!window.MediaRecorder || !ctx) { api.onState(false, 'This browser cannot record video.'); return; }
            canvas = document.createElement('canvas');
            canvas.width = 1280; canvas.height = 720;
            draw();
            // The sound goes through a 48 kHz context of its own: the vote's audio is
            // 24 kHz, and Windows' AAC encoder (MP4) takes only 44.1 or 48 kHz - at
            // 24 kHz the recording failed or came out without sound there.
            dest = ctx.createMediaStreamDestination();
            node.connect(dest);
            try {
                recCtx = new (window.AudioContext || window.webkitAudioContext)({ sampleRate: 48000 });
                recOut = recCtx.createMediaStreamDestination();
                recCtx.createMediaStreamSource(dest.stream).connect(recOut);
                if (recCtx.state !== 'running') recCtx.resume();
            } catch (err) { recCtx = null; recOut = dest; }
            // MP4 first, in every form a browser may write it (the list of
            // FlexWeb's recorder); 42E01F: 1280x720 needs H.264 level 3.1.
            mimes = ['video/mp4;codecs=avc1.42E01F,mp4a.40.2', 'video/mp4;codecs=avc1.42E01F,opus', 'video/mp4',
                     'video/webm;codecs=vp9,opus', 'video/webm;codecs=vp8,opus', 'video/webm', '']
                .filter(function (m) { return !m || MediaRecorder.isTypeSupported(m); });
            if (!startRecorder()) { api.onState(false, 'This browser cannot record video.'); cleanupVideo(); return; }
            // A timer, not requestAnimationFrame: the video must not freeze when another tab is in front.
            drawTimer = setInterval(draw, 100);
        }
        kind = k;
        startedAt = Date.now();
        api.onState(true, 'REC ' + elapsed());
        timer = setInterval(function () { api.onState(true, 'REC ' + elapsed()); }, 1000);
    };

    // One format after another: a browser can say it supports one and then
    // fail, or give nothing (seen with MP4 on Windows). The next is tried as
    // long as nothing was recorded yet.
    function startRecorder() {
        while (mimes.length) {
            mime = mimes.shift();
            var stream = canvas.captureStream(10);
            recOut.stream.getAudioTracks().forEach(function (t) { stream.addTrack(t); });
            // MP4 data comes out one key frame at a time, by default only every
            // 10 s in Chrome: a key frame a second, where the browser takes it.
            var opt = { videoBitsPerSecond: 1500000, videoKeyFrameIntervalDuration: 1000 };
            if (mime) opt.mimeType = mime;
            try { mr = new MediaRecorder(stream, opt); }
            catch (err) { mr = null; continue; }
            chunks = [];
            var mine = mr;
            mine.ondataavailable = function (e) { if (mine === mr && e.data && e.data.size) chunks.push(e.data); };
            mine.onerror = function () {
                if (mine !== mr) return;
                if (!chunks.length && nextFormat()) return;
                finishVideo('The video recording stopped on an error; what was captured is saved.');     // an error part-way saves what was captured
            };
            mine.onstop = function () { if (mine === mr) finishVideo(''); };
            try { mine.start(1000); } catch (err) { mr = null; continue; }
            clearTimeout(emptyTimer);
            emptyTimer = setTimeout(function () { if (mine === mr && kind === 'video' && !chunks.length) { if (!nextFormat()) { kind = ''; clearInterval(timer); cleanupVideo(); api.onState(false, 'This browser gave no video to record.'); } } }, mime.indexOf('mp4') >= 0 ? 15000 : 4000);     // MP4's first data can take 10 s: at 4 s it was given up for WebM
            return true;
        }
        return false;
    }
    function nextFormat() {
        var old = mr;
        mr = null;
        try { if (old && old.state !== 'inactive') old.stop(); } catch (err) {}
        return startRecorder();
    }

    function fail(text) { kind = ''; clearInterval(timer); if (worker) { worker.terminate(); worker = null; } api.onState(false, text); }
    function cleanupVideo() {
        clearInterval(drawTimer);
        if (dest && node) { try { node.disconnect(dest); } catch (e) {} }
        clearTimeout(emptyTimer);
        if (recCtx) { try { recCtx.close(); } catch (e) {} }
        dest = null; mr = null; canvas = null; recCtx = null; recOut = null;
    }
    function finishVideo(text) {
        if (!mr) return;
        var type = (mime || 'video/webm').split(';')[0];
        if (chunks.length) save(new Blob(chunks, { type: type }), type.indexOf('mp4') >= 0 ? 'mp4' : 'webm');
        else if (!text) text = 'Nothing was recorded: the browser gave no video.';
        chunks = [];
        cleanupVideo();
        if (text) api.onState(false, text);
    }

    api.stop = function () {
        if (!kind) return;
        var k = kind;
        kind = '';
        clearInterval(timer);
        if (k === 'audio' && worker) worker.postMessage({ k: 'end' });
        if (k === 'video' && mr && mr.state !== 'inactive') mr.stop();
        api.onState(false, 'Recording saved to your downloads folder.');
    };

    // Every audio frame received (Int16Array at opts.rate), played or not.
    api.feed = function (pcm) {
        if (kind === 'audio' && worker) worker.postMessage({ k: 'pcm', pcm: new Int16Array(pcm) });
    };

    // One video frame. Filled tiles and light, low-saturation colours: thin
    // saturated outlines smear in the encoder.
    function tile(g, x, y, w, h, bg, fg, text, font) {
        g.fillStyle = bg; g.beginPath(); g.roundRect(x, y, w, h, 6); g.fill();
        g.fillStyle = fg; g.font = font; g.textAlign = 'center'; g.textBaseline = 'middle';
        g.fillText(text, x + w / 2, y + h / 2 + 1);
    }
    function draw() {
        var v = api.view();
        if (!canvas || !v) return;
        var g = canvas.getContext('2d'), W = 1280, mono = '"DejaVu Sans Mono", Consolas, monospace', ui = 'system-ui, "Segoe UI", Arial, sans-serif';
        g.fillStyle = '#0a0d10'; g.fillRect(0, 0, W, 720);
        g.fillStyle = '#11161b'; g.fillRect(0, 0, W, 108);
        g.fillStyle = '#25303a'; g.fillRect(0, 108, W, 2);
        var f = String(Math.round(v.hz)).padStart(7, '0');
        g.fillStyle = '#fff'; g.font = '700 54px ' + mono; g.textAlign = 'left'; g.textBaseline = 'middle';
        var ftxt = f.slice(0, -6) + '.' + f.slice(-6, -3) + '.' + f.slice(-3);
        g.fillText(ftxt, 28, 56);
        var fx = 28 + g.measureText(ftxt).width + 10;
        g.fillStyle = '#8a97a3'; g.font = '700 20px ' + mono; g.fillText('MHz', fx, 66);
        fx += 70;
        [v.mode, (v.width >= 1000 ? (v.width / 1000) + ' kHz' : v.width + ' Hz'), v.rows.length + ' RECEIVER' + (v.rows.length === 1 ? '' : 'S')].forEach(function (t) {
            g.font = '700 19px ' + ui;
            var w = g.measureText(t).width + 28;
            tile(g, fx, 36, w, 40, '#1c2630', '#cfe6f5', t, '700 19px ' + ui);
            fx += w + 14;
        });
        var d = new Date(), p = function (n) { return String(n).padStart(2, '0'); };
        g.textAlign = 'right'; g.fillStyle = '#fff'; g.font = '700 22px ' + mono;
        g.fillText(p(d.getUTCHours()) + ':' + p(d.getUTCMinutes()) + ':' + p(d.getUTCSeconds()) + ' UTC', W - 170, 42);
        g.fillStyle = '#aab6c1'; g.font = '17px ' + ui;
        g.fillText(d.getUTCDate() + ' ' + ['Jan', 'Feb', 'Mar', 'Apr', 'May', 'Jun', 'Jul', 'Aug', 'Sep', 'Oct', 'Nov', 'Dec'][d.getUTCMonth()] + ' ' + d.getUTCFullYear() + (v.callsign ? ' · ' + v.callsign : ''), W - 170, 72);
        tile(g, W - 150, 36, 122, 40, '#b3262b', '#fff', '● ' + elapsed(), '700 17px ' + ui);

        g.fillStyle = '#0d2733'; g.beginPath(); g.roundRect(28, 128, W - 56, 90, 8); g.fill();
        g.textAlign = 'left'; g.fillStyle = '#8fb9cf'; g.font = '700 14px ' + ui; g.fillText('PLAYING NOW', 50, 150);
        g.fillStyle = '#bfe8ff'; g.font = '700 36px ' + ui;
        var hn = v.heard ? v.heard.name : '—';
        if (hn.length > 26) hn = hn.slice(0, 25) + '…';
        g.fillText(hn, 50, 188);
        var hx = Math.max(330, 50 + g.measureText(hn).width + 30);
        if (v.heard) {
            g.fillStyle = '#cfe6f5'; g.font = '19px ' + ui;
            g.fillText(v.heard.kind + (v.heard.pool > 1 ? ' · one of ' + v.heard.pool + ' at its site' : ''), hx, 158);
            g.fillText((v.heard.snr !== undefined ? Math.round(v.heard.snr) + ' dB signal to noise' : 'no voice now') + (v.heard.s ? ' · ' + v.heard.s : ''), hx, 188);
            g.textAlign = 'right'; g.fillStyle = '#a9c3d1'; g.font = '17px ' + ui;
            g.fillText('played for ' + v.heardFor + ' s', W - 50, 158);
            // The level of what is played: -60 .. 0 dB below full scale, peak as a line.
            var mx = W - 250, mw = 200, my = 176, mh = 14, fx = function (d) { return mw * Math.max(0, Math.min(1, (d + 60) / 60)); };
            g.fillStyle = '#0a1318'; g.fillRect(mx, my, mw, mh);
            var lw2 = fx(v.levelDb), a2 = fx(-12), r2 = fx(-3);
            g.fillStyle = '#8fd9ae'; g.fillRect(mx, my, Math.min(lw2, a2), mh);
            if (lw2 > a2) { g.fillStyle = '#f3e2a0'; g.fillRect(mx + a2, my, Math.min(lw2, r2) - a2, mh); }
            if (lw2 > r2) { g.fillStyle = '#ffb3b3'; g.fillRect(mx + r2, my, lw2 - r2, mh); }
            if (v.peakDb > -60) { g.fillStyle = '#ffffff'; g.fillRect(mx + Math.min(mw - 3, fx(v.peakDb)), my, 3, mh); }
        }

        g.textAlign = 'left'; g.fillStyle = '#8a97a3'; g.font = '700 14px ' + ui; g.fillText('THE VOTE · LAST MINUTE', 28, 244);
        var rowH = 26, gap = 20, y0 = 262, bg = { h: '#9fdcff', v: '#1d4a2e', w: '#4a3f12', q: '#232b33', e: '#4a1717' }, fg = { h: '#06202c', v: '#b9efc9', w: '#f3e2a0', q: '#aab6c1', e: '#ffc9c9' };
        var rows = v.rows.slice(0, 7);
        rows.forEach(function (r, i) {
            var y = y0 + i * (rowH + gap);
            g.textAlign = 'left'; g.fillStyle = '#e6e9ec'; g.font = '700 19px ' + ui; g.textBaseline = 'middle';
            g.fillText(r.name.length > 15 ? r.name.slice(0, 14) + '…' : r.name, 28, y + rowH / 2);
            tile(g, 200, y - 1, 104, rowH + 2, bg[r.cls] || bg.q, fg[r.cls] || fg.q, r.state, '700 13px ' + ui);
            g.textAlign = 'right'; g.fillStyle = '#e6e9ec'; g.font = '700 19px ' + mono;
            g.fillText(r.snr !== undefined ? String(Math.round(r.snr)) : '–', 362, y + rowH / 2);
        });
        v.paintLanes(g, 380, y0, W - 28 - 380, rowH, gap, rows, 0, '', { text: '#e6e9ec', lane: '#141a20', heard: '#9fdcff', heardVoice: '#2f7fa8', voice: '#3f7a55', dry: '#f3e2a0' });
        var ay = y0 + rows.length * (rowH + gap) - 4;
        g.fillStyle = '#8a97a3'; g.font = '13px ' + mono; g.textBaseline = 'middle';
        ['−60 s', '−45', '−30', '−15', 'now'].forEach(function (t, i) {
            g.textAlign = i === 0 ? 'left' : i === 4 ? 'right' : 'center';
            g.fillText(t, 380 + (W - 28 - 380) * i / 4, ay);
        });
        var ey = Math.max(ay + 34, 560);
        if (ey < 640 && v.events.length) {
            g.textAlign = 'left'; g.fillStyle = '#8a97a3'; g.font = '700 14px ' + ui; g.fillText('WHAT HAPPENED', 28, ey);
            g.font = '15px ' + mono;
            v.events.slice().reverse().slice(0, Math.floor((676 - ey - 26) / 24) + 1).forEach(function (line, i) {
                var sp = line.indexOf(' ');
                g.fillStyle = '#8a97a3'; g.fillText(line.slice(0, sp), 28, ey + 26 + i * 24);
                g.fillStyle = '#c3ccd4'; g.fillText(line.slice(sp + 1, sp + 118), 118, ey + 26 + i * 24);
            });
        }
        g.textAlign = 'left'; g.font = '14px ' + ui; g.textBaseline = 'middle';
        var lx = 28;
        [['#9fdcff', 'played'], ['#2f7fa8', 'voice in what was played'], ['#3f7a55', 'voice heard there'], ['#f3e2a0', 'audio stopped']].forEach(function (k) {
            g.fillStyle = k[0]; g.fillRect(lx, 697, 22, 12);
            g.fillStyle = '#aab6c1'; g.fillText(k[1], lx + 30, 704);
            lx += 30 + g.measureText(k[1]).width + 26;
        });
        g.fillText('numbers = signal to noise, dB', lx, 704);
    }

    return api;
})();
