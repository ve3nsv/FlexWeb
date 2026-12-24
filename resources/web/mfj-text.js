// Why the server refused an MFJ-998 command ({type:'tunerRefused', reason}),
// in words: one list for the radio page and the tuner page (amp.html).
(function (root) {
'use strict';
var TEXT = {
    disabled: 'Tuner TUNE is off in settings ([Tuner] Mfj998AllowTune)',
    norf: 'Key a carrier first (TUNE) - the MFJ-998 tunes only with RF',
    tuning: 'The tuner is already tuning',
    offline: 'The tuner is not connected',
    busy: 'The tuner is busy with the last command - wait a moment',
    nocontrol: 'Tuner L / C controls are off in settings ([Tuner] Mfj998AllowControl)',
    lcunknown: 'L / C not read from the tuner yet - wait for the next read',
    nosaved: 'RESTORE not available: nothing was saved at BYPASS',
    bypassed: 'Already in bypass (L 0 / C 0) - nothing to keep',
    notbypass: 'RESTORE works only from bypass: the tuner reads engaged',
    storezero: 'Not stored: L and C read 0 (bypass) - the tuner would keep the bypass for this frequency',
    untested: 'Only the three tested telemetry settings (00 02, 10 01, 30 05) are allowed',
    power: '20 W or more at the tuner: on-carrier L / C, STORE and TUNE need under 20 W',
    powerunknown: 'Power unknown (no fresh reading, or a garbled tuner report) - nothing is changed until it is known',
    lowpower: 'Under 5 W at the tuner: on-carrier L / C, STORE and TUNE need 5 W up to (not including) 20 W',
    peak: 'A peak of 20 W or more in the last 1.2 s: use a steady carrier under 20 W',
    tunepower: 'Over 100 W at the tuner: TUNE needs 5 to 100 W (MFJ-998 manual, with foldback)',
    notsteady: 'No steady carrier at the tuner: TUNE and on-air L / C need the radio\'s TUNE carrier for half a second, not speech',
    tuneswr: 'Over 75 W with SWR over 3.0: the tuner would stop the tune - lower the power',
    relayauto: 'Set the tuner to SEMI first: Amplifier Bypass Control must stay ON in AUTO (MFJ-998 manual)',
    autorelay: 'Turn Amplifier Bypass Control ON first: AUTO needs it (MFJ-998 manual)',
    storenorf: 'STORE needs a steady carrier of 5-20 W (the tuner stores for the frequency it measures)',
    storebypassed: 'Not stored: the tuner is in bypass',
    swrunknown: 'Not stored: no SWR reading from the tuner yet',
    swr: 'Not stored: SWR over 3.0',
    locked: 'Tuner controls are locked: a command got no reply - wait for the next read to confirm the tuner\'s state',
    frontpanel: 'The power report rate is set on the tuner\'s front panel only',
    rf: 'Unkey first: the tuner is changed only with no RF on the line (and 1.5 s after it - it sleeps in every SSB pause)',
    transmitting: 'Unkey first: the tuner is changed only while the radio receives',
    range: 'Out of range (L 0-24.99 uH, C 0-3999 pF)',
    nousers: 'Tuner controls need web login (no users are set up)',
    signin: 'Sign in to use the tuner controls'
};
root.mfjRefusedText = function (reason) {
    var r = String(reason || '');
    if (r.indexOf('tx:') === 0) return 'Tuner controls are locked while ' + r.slice(3) + ' transmits';
    return Object.prototype.hasOwnProperty.call(TEXT, r) ? TEXT[r] : 'Tuner command refused';
};
// The tuner's own words for a refused tune, an error reply and its overload notice.
root.mfjTuneRefused = function (lt) {
    var r = lt && String(lt.result || '');
    if (!r || r.indexOf('failed') !== 0) return '';
    return r.indexOf('increase') > 0 ? 'TUNE REFUSED: not enough power - raise it and tune again'
        : r.indexOf('decrease') > 0 ? 'TUNE REFUSED: too much power - lower it and tune again'
        : r.indexOf('overload') > 0 ? 'TUNE REFUSED: overload - far too much power at the tuner'
        : 'TUNE REFUSED by the tuner';
};
root.mfjErrorText = function (code) {
    var n = Number(code);
    var what = n === 1 ? 'unknown function' : n === 2 ? 'unknown item' : n === 3 ? 'value not accepted'
        : n === 5 ? 'checksum error' : 'error ' + ('0' + n.toString(16).toUpperCase()).slice(-2);
    return 'Tuner replied: ' + what;
};
root.MFJ_OVERLOAD = 'OVERLOAD: the tuner reported too much power - it bypasses itself; lower the power';
root.MFJ_LEFT_BYPASSED = 'The tuner was put in BYPASS when you disconnected: it is being restored - press RESTORE, or TUNE, if it stays in bypass';
root.mfjRestoreDiffers = function (t) {
    return t && t.restoreDiffers ? 'RESTORE brought back a different setting: ' + t.restoreDiffers + '. TUNE before you transmit' : '';
};
})(window);
