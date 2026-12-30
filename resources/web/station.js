// The start page and "one operator, one radio" (server: src/webstation.cpp).
// Only on a server with several radios, each behind the same page: the server
// marks the page <body class="station">. A tab is on the start page, or on
// one radio (sessionStorage wfStation, kept over reloads), operating it
// (wfStationOp) or listening to whoever does.
var stationMode = document.body.classList.contains('station');
var stationState = null;            // {user, mine, listening, may, take} of the radio this tab is on
var stationAskTake = false;         // TAKE OVER pressed on the start page: ask once connected
var stationLeaving = false;
var stationFails = 0;               // connections in a row that did not come up
var stationRows = {}, stationSlimTimer = null, stationTakeTimer = null, stationTakeUntil = 0;

function stationGet(k) { try { return sessionStorage.getItem(k) || ''; } catch (e) { return ''; } }
function stationSet(k, v) { try { if (v) sessionStorage.setItem(k, v); else sessionStorage.removeItem(k); } catch (e) {} }
function stationName() { return stationMode ? stationGet('wfStation') : ''; }
// Page requests go to the FlexWeb of the radio this tab is on.
function stationUrl(path) {
    var n = stationName();
    return n ? path + (path.indexOf('?') < 0 ? '?' : '&') + 'radio=' + encodeURIComponent(n) : path;
}
function stationWsPath() {
    var n = stationName();
    return n ? '/?radio=' + encodeURIComponent(n) + '&op=' + (stationGet('wfStationOp') === '1' ? 1 : 0) : '/?standby=1';
}
function stationEl(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined) e.textContent = text;
    return e;
}
function stationText(el, text) { if (el.textContent !== text) el.textContent = text; }
function stationThe(name) { return /^(my|the)\s|'s\s/i.test(name) ? name : 'the ' + name; }

// ---- The start page ----------------------------------------------------
function stationLobby(msg) {
    stationFails = 0;
    setWebUser(msg.webUser);
    webRole = msg.role || '';
    webLoginOn = !!msg.webLogin;
    if (msg.version) {
        if (serverVersion && serverVersion !== msg.version) { location.reload(); return; }
        serverVersion = msg.version;
        var v = document.getElementById('splashVersion');
        if (v) stationText(v, 'FlexWeb v. ' + msg.version);
    }
    radioList = msg.radios || [];
    stationText(document.getElementById('stationUser'), !webUser ? ''
        : webUser === 'guest' ? 'Guest' : 'Signed in as ' + webUser);
    document.getElementById('stationWho').style.visibility = webUser ? 'visible' : 'hidden';
    stationRender();
}
// What to say about a radio: its state, what it is, and what can be done.
function stationAbout(r) {
    var may = !webLoginOn || webRole === 'admin' || webRole === 'operator';
    var o = { cls: 'free', state: 'Free', act: may ? 'OPERATE' : 'LISTEN', take: false };
    if (r.user) {
        o.cls = 'busy';
        o.state = 'In use by ' + (r.mine ? 'you' : r.user) + (r.mins > 0 ? ', ' + stationTime(r.mins) : '');
        if (!r.mine) { o.act = 'LISTEN'; o.take = webRole === 'admin'; }
    } else if (!r.up) {
        o.cls = 'wait'; o.state = 'Starting'; o.act = '';
    } else if (r.reach === 'down') {
        o.cls = 'off'; o.state = 'Offline'; o.act = '';
    } else if (!webLoginOn && r.on > 0) {
        o.cls = 'busy'; o.state = 'In use';
    } else if (r.reach === 'checking') {
        o.cls = 'wait'; o.state = 'Checking';
    }
    var d = [];
    if (r.freq && (r.user || r.on > 0)) d.push((r.freq / 1e6).toFixed(3) + ' MHz' + (r.mode ? ' ' + r.mode : ''));
    else {
        if (r.model && r.model.toLowerCase() !== r.name.toLowerCase()) d.push(r.model);
        if (r.type === 'smartlink') d.push('Over SmartLink');
        if (r.amp || r.tuner) d.push(r.amp && r.tuner ? 'amplifier and tuner' : r.amp ? 'amplifier' : 'tuner');
        if (r.power === 'off') d.push('switched off when last used');
    }
    d = d.join(' \u00b7 ');
    o.about = d ? d.charAt(0).toUpperCase() + d.slice(1) : '\u00a0';
    return o;
}
function stationTime(mins) {
    return mins < 60 ? mins + ' min' : Math.floor(mins / 60) + ' h' + (mins % 60 ? ' ' + mins % 60 + ' min' : '');
}
// In place: the list is told anew many times a second while somebody tunes,
// and a button taken away under a finger loses the tap.
function stationRender() {
    var box = document.getElementById('stationList');
    if (!box) return;
    var kind = function (r) { return r.type === 'icomlan' ? 'Icom' : 'Flex'; };
    var shown = radioList.filter(function (r) { return !r.hidden; });
    var sorted = shown.filter(function (r) { return kind(r) === 'Flex'; }).concat(shown.filter(function (r) { return kind(r) === 'Icom'; }));
    var key = sorted.map(function (r) { return r.name; }).join('\n');
    if (box.dataset.key !== key) {
        box.dataset.key = key;
        box.textContent = '';
        stationRows = {};
        var last = '', both = sorted.some(function (r) { return kind(r) !== kind(sorted[0]); });
        sorted.forEach(function (r) {
            if (both && kind(r) !== last) box.appendChild(stationEl('div', 'st-group', last = kind(r)));
            var row = stationEl('div', 'st-row'), left = stationEl('div'), state = stationEl('div', 'st-state'), right = stationEl('div');
            var w = { row: row, about: stationEl('div', 'st-about'), state: stationEl('span'), btn: stationEl('button', 'st-btn'), take: stationEl('button', 'st-take', 'Take over') };
            row.dataset.radio = r.name;
            left.appendChild(stationEl('div', 'st-name', r.name)); left.appendChild(w.about);
            state.appendChild(stationEl('span', 'st-dot')); state.appendChild(w.state);
            right.appendChild(w.btn); right.appendChild(w.take);
            row.appendChild(left); row.appendChild(state); row.appendChild(right);
            w.btn.onclick = function () { stationGo(r.name, w.btn.textContent === 'OPERATE'); };
            w.take.onclick = function () { stationAskTakeOver(r.name); };
            box.appendChild(row);
            stationRows[r.name] = w;
        });
        if (!sorted.length) box.appendChild(stationEl('div', 'st-none', 'No radio is set up for your sign-in.'));
    }
    sorted.forEach(function (r) {
        var w = stationRows[r.name], a = stationAbout(r);
        if (w.row.className !== 'st-row ' + a.cls) w.row.className = 'st-row ' + a.cls;
        stationText(w.about, a.about);
        stationText(w.state, a.state);
        stationText(w.btn, a.act || 'OPERATE');
        w.btn.className = 'st-btn ' + (!a.act ? 'no' : a.act === 'OPERATE' ? 'go' : 'li');
        w.btn.disabled = !a.act;
        w.take.hidden = !a.take;
    });
    document.getElementById('stationAmp').hidden = !shown.some(function (r) { return r.amp || r.tuner; });
}
// From the start page to a radio, in this same tap: the sound needs it.
function stationGo(name, operate, take) {
    stationSet('wfStation', name);
    stationSet('wfStationOp', operate ? '1' : '');
    stationAskTake = !!take;
    stationState = null;
    stationWaiting = true;
    document.getElementById('startupOverlay').style.display = 'none';
    radioList.forEach(function (r, i) { if (r.name === name) radioIndex = i; });
    if (reconnectTimer) { clearTimeout(reconnectTimer); reconnectTimer = null; }
    connect();
    setTimeout(focusCwInput, 100);
    if (!audioCtx) { audioCtx = createRxAudioCtx(); audioStartPending = true; }
}
var stationWaiting = false;         // the radio's first answer has not come yet
function stationAskTakeOver(name) {
    var r = radioList.filter(function (x) { return x.name === name; })[0] || {};
    if (!r.user) { stationGo(name, true); return; }
    stationBox(document.getElementById('stationAsk'), 'Take over ' + stationThe(name) + '?',
        r.user + ' is using it. ' + r.user + ' gets a 30 second warning, then can only listen.',
        [['CANCEL', 'no', stationAskClose], ['TAKE OVER', 'rd', function () { stationAskClose(); stationGo(name, false, true); }]]);
    document.getElementById('stationShade').hidden = false;
}
function stationAskClose() { document.getElementById('stationShade').hidden = true; }

function stationBox(box, title, text, buttons, cls, slim) {
    var key = JSON.stringify([title, text, buttons.map(function (b) { return b[0].replace(/\d+/, '#') + b[1]; }), cls]);
    if (box.dataset.key !== key) {
        box.dataset.key = key;
        box.className = 'st-box ' + (cls || '');
        box.textContent = '';
        var t = stationEl('div', 'st-words');
        t.appendChild(stationEl('b', '', title));
        t.appendChild(stationEl('p', '', text));
        if (slim) t.appendChild(stationEl('span', 'st-slim', slim));
        box.appendChild(t);
        var two = stationEl('div', 'st-two');
        buttons.forEach(function (b) { two.appendChild(stationEl(b[2] ? 'button' : 'span', 'st-btn ' + b[1])); });
        box.appendChild(two);
    }
    [].forEach.call(box.querySelectorAll('.st-btn'), function (e, i) { stationText(e, buttons[i][0]); if (buttons[i][2]) e.onclick = buttons[i][2]; });
}

// ---- On a radio --------------------------------------------------------
function stationInfo(s) {
    if (!stationMode || sessionClosed || stationLeaving) return;
    var had = stationState;
    stationState = s;
    stationFails = 0;
    if (s.mine) stationSet('wfStationOp', '1');
    else if (s.user) stationSet('wfStationOp', '');
    if (stationAskTake) {
        stationAskTake = false;
        if (!s.mine) send({ cmd: s.user ? 'takeOver' : 'operate' });
    }
    if (had && had.mine && !s.mine) stationQuiet();
    if (s.take) {
        stationTakeUntil = Date.now() + s.take.secs * 1000;
        if (!stationTakeTimer) stationTakeTimer = setInterval(stationBanner, 250);
    } else { clearInterval(stationTakeTimer); stationTakeTimer = null; }
    if (!had || had.user !== s.user || had.mine !== s.mine) stationBig();
    stationBanner();
}
// The radio is somebody else's now: nothing here goes on sending.
function stationQuiet() {
    if (pttLatched) { pttLatched = false; clearTimeout(pttLatchTimer); pttLatchTimer = null; }
    if (pttReleaseTimer) { clearTimeout(pttReleaseTimer); pttReleaseTimer = null; }
    spacebarPTTActive = false;
    micTxWanted = false;
    try { haltDigiTx(); } catch (e) {}
    try { if (cwKeyer) cwKeyer.stop(); } catch (e) {}
    if (talkOn) try { toggleTalk(); } catch (e) {}
    if (micEnabled || micStarting) stopMic();
}
// The whole message for a while, then one line.
function stationBig() {
    clearTimeout(stationSlimTimer);
    document.getElementById('stationCard').classList.remove('slim');
    document.body.classList.remove('station-slim');
    stationSlimTimer = setTimeout(function () { document.body.classList.add('station-slim'); }, 10000);
}
function stationBanner() {
    var box = document.getElementById('stationCard'), s = stationState, name = stationName();
    if (!box) return;
    var the = stationThe(name), left = Math.max(0, Math.ceil((stationTakeUntil - Date.now()) / 1000));
    var secs = left === 1 ? '1 second' : left + ' seconds';
    if (stationFails >= 3) {
        stationBox(box, name + ' cannot be reached', 'Trying again every few seconds.', [['OTHER RADIOS', 'no', stationHome]], 'am');
    } else if (!s || sessionClosed) {
        box.hidden = true;
        return;
    } else if (s.take && s.mine) {
        stationBox(box, s.take.by + ' is taking over this radio', 'You can keep listening. If you are transmitting, it waits until you stop.',
            [[left ? secs : 'WAITING', 'li'], ['LET GO NOW', 'go', function () { send({ cmd: 'letGo' }); }]], 'am big');
    } else if (s.take && s.take.mine) {
        stationBox(box, 'Taking over ' + the, left ? s.user + ' has been warned.' : s.user + ' is transmitting. It is yours when they stop.',
            [[left ? secs : 'WAITING', 'li'], ['CANCEL', 'no', function () { send({ cmd: 'takeOverCancel' }); }]], 'am big');
    } else if (s.listening && s.user) {
        stationBox(box, 'Listening only', s.user + ' is operating ' + the + '. The controls are locked until ' + s.user + ' disconnects.',
            [['LEAVE', 'no', disconnectSession], ['OTHER RADIOS', 'no', stationHome]], '', s.user + ' is operating');
    } else if (s.listening && s.may) {
        stationBox(box, 'Nobody is operating ' + the, 'You are listening.',
            [['OPERATE', 'go', function () { send({ cmd: 'operate' }); }], ['OTHER RADIOS', 'no', stationHome]]);
    } else {
        box.hidden = true;
        return;
    }
    box.hidden = false;
}
// Leaves the radio (free for the next one when it was this user's), then go().
function stationLeave(go) {
    if (stationLeaving) return;
    stationLeaving = true;
    window.pagePrefsFlush();
    stationQuiet();
    var done = false, end = function () { if (done) return; done = true; leaveWaiter = null; go(); };
    if (!stationState || !stationState.mine) { end(); return; }
    leaveWaiter = end;
    send({ cmd: 'leaveSession' });
    setTimeout(end, 2000);
}
// A clean page each time: a Flex's panels must not carry over to an Icom.
function stationHome() { stationSwitch('', false); }
function stationSwitch(name, operate) {
    if (isTransmitting && !txOtherBy && !guestView) { guestNotice('Not while transmitting - unkey first', 4000); return; }
    stationLeave(function () {
        stationSet('wfStation', name);
        stationSet('wfStationOp', operate ? '1' : '');
        location.reload();
    });
}
function stationPick(i) {
    var r = radioList[i];
    if (!r || r.hidden) return false;
    if (r.name === stationName() && !sessionClosed) return false;
    var a = stationAbout(r);
    if (!a.act) { guestNotice(r.name + ' is ' + a.state.toLowerCase(), 3000); return false; }
    stationSwitch(r.name, a.act === 'OPERATE');
    return true;
}
// FUNC > RADIO
function stationRadioPanel(body) {
    var grid = stationEl('div', 'overlay-grid');
    radioList.forEach(function (r, i) {
        if (r.hidden) return;
        var a = stationAbout(r), cur = r.name === stationName();
        var b = makeFuncBtn(r.name, cur && r.mine ? 'YOURS' : a.state.toUpperCase(), cur,
            function () { if (cur || stationPick(i)) setPanel('default'); });
        b.querySelector('.btn-state').classList.add('st-' + ({ free: 'ok', off: 'bad' }[a.cls] || 'wait'));
        grid.appendChild(b);
    });
    grid.appendChild(makeFuncBtn('START PAGE', 'ALL RADIOS', false, stationHome));
    body.appendChild(grid);
    body.appendChild(stationEl('div', 'nnr-note', 'Choosing another radio leaves this one free for someone else. Nobody else is moved.'));
}
// Power-off, Disconnected: the way to the other radios.
function stationChoices(box) {
    box.innerHTML = '';
    if (box.closest('#startupOverlay')) return;
    box.classList.add('many');
    var b = stationEl('button', '', 'OTHER RADIOS');
    b.onclick = function (e) { e.stopPropagation(); if (sessionClosed) stationState = null; stationHome(); };
    box.appendChild(b);
}
function stationOpened() { stationFails = 0; stationBanner(); }
function stationClosed() {
    if (!stationMode || sessionClosed || !stationName()) return;
    ++stationFails;
    stationBanner();
}
// A page that reloaded while on a radio goes on with it. Browsers that want a
// tap before they play sound get the old start button.
function stationResume() {
    var name = stationName();
    if (!name) return;
    if (!audioCtx) { audioCtx = createRxAudioCtx(); audioStartPending = true; }
    var ctx = audioCtx;
    setTimeout(function () {
        if (audioCtx !== ctx || ctx.state === 'running') return;
        var so = document.getElementById('startupOverlay');
        so.classList.add('tap');
        stationText(document.getElementById('stationTapName'), name);
        so.style.display = 'flex';
        document.getElementById('stationTap').onclick = function () {
            so.style.display = 'none';
            so.classList.remove('tap');
            if (audioCtx) audioCtx.resume();
        };
    }, 800);
}
function stationSignOut() { if (stationName()) stationLeave(function () { location.href = '/logout'; }); else location.href = '/logout'; }
