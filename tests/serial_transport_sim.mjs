// The Standalone build's Web Serial transport against a fake IC-7300 port
// (tests/test_serial_transport.py). Real time, about 10 s.
import fs from 'fs';
import path from 'path';
import vm from 'vm';
import { fileURLToPath } from 'url';

const web = path.join(path.dirname(fileURLToPath(import.meta.url)), '..', 'resources');
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
let failed = 0;
function check(ok, what) { console.log((ok ? 'ok   ' : 'FAIL ') + what); if (!ok) failed++; }

const hex = (a) => Array.from(a).map((b) => b.toString(16).padStart(2, '0')).join('');
const bcdFreq = (hz) => { const s = String(hz).padStart(10, '0'); return [8, 6, 4, 2, 0].map((i) => parseInt(s.substr(i, 2), 16)); };

class FakeRig {
    constructor() {
        this.opened = false; this.plugged = true; this.ptt = false; this.log = [];
        this.vfo = 0; this.freq = [14200000, 7100000]; this.mods = { '0066': 0, '0067': 1 };
        this._readable = null; this.writable = null; this.locked = false;
    }
    get readable() {
        if (!this.opened || !this.plugged) return null;
        if (!this._readable) this._readable = new ReadableStream({ start: (c) => { this.ctl = c; } });
        return this._readable;
    }
    async open() {
        if (this.opened) throw new Error('The port is already open.');
        if (!this.plugged) throw new Error('Failed to open serial port.');
        this.opened = true; this._readable = null;
        this.writable = new WritableStream({ write: (d) => { if (!this.plugged) throw new Error('The device has been lost.'); this.frame(d); } });
    }
    async close() {
        if ((this._readable && this._readable.locked) || (this.writable && this.writable.locked)) throw new Error('Cannot close a locked port');
        this.opened = false; this._readable = null; this.writable = null;
    }
    readError(name) { const c = this.ctl; this._readable = null; c.error(Object.assign(new Error(name), { name })); }
    unplug() { this.plugged = false; this.readError('NetworkError'); }
    say(p) { if (this.opened && this.plugged && this.readable) this.ctl.enqueue(Uint8Array.from([0xfe, 0xfe, 0xe0, 0x94, ...p, 0xfd])); }
    frame(d) {
        const b = Array.from(d); const p = b.slice(4, -1); const h = hex(p);
        this.log.push(h);
        if (h === '1900') return this.say([0x19, 0, 0x94]);
        if (h === '1c0001') { this.ptt = true; return this.say([0xfb]); }
        if (h === '1c0000') { this.ptt = false; return this.say([0xfb]); }
        if (h === '1c00') return this.say([0x1c, 0, this.ptt ? 1 : 0]);
        if (h === '0700' || h === '0701') { this.vfo = p[1]; return this.say([0xfb]); }
        if (h === '03') return this.say([3, ...bcdFreq(this.freq[this.vfo])]);
        if (h === '2500' || h === '2501') return this.say([0x25, p[1], ...bcdFreq(this.freq[p[1] ? 1 - this.vfo : this.vfo])]);
        if (p[0] === 5) { this.freq[this.vfo] = Number(p.slice(1).reverse().map((x) => x.toString(16).padStart(2, '0')).join('')); return this.say([0xfb]); }
        if (h.startsWith('1a05')) {
            const k = h.substr(4, 4);
            if (!(k in this.mods)) return this.say([0xfa]);
            if (p.length === 4) return this.say([...p, this.mods[k]]);
            this.mods[k] = p[4]; return this.say([0xfb]);
        }
    }
}

const store = new Map([['directInitialDefaultsApplied', '1']]);
let devices = [];
const sinks = [];
class FakeCtx {
    constructor() { this.state = 'running'; this.destination = {}; this.audioWorklet = { addModule: async () => {} }; }
    async setSinkId(id) { this.sinkId = id; }
    async resume() {} async close() { this.state = 'closed'; }
}
class FakeNode {
    constructor(ctx) { this.port = { postMessage: (m) => { if (m.pcm) sinks.push(ctx.sinkId || '(default)'); } }; }
    connect() {} disconnect() {}
}
const quiet = { ...console, log() {}, warn() {}, error() {} };
const g = {
    console: quiet, setTimeout, clearTimeout, setInterval, clearInterval, performance, Promise, EventTarget, Event,
    CustomEvent: global.CustomEvent || class extends Event { constructor(t, o) { super(t); this.detail = o && o.detail; } },
    URL: { createObjectURL: () => 'blob:x', revokeObjectURL() {} }, Blob, AudioContext: FakeCtx, AudioWorkletNode: FakeNode,
    localStorage: { getItem: (k) => (store.has(k) ? store.get(k) : null), setItem: (k, v) => store.set(k, String(v)), removeItem: (k) => store.delete(k) },
    navigator: { mediaDevices: { enumerateDevices: async () => devices } },
    Uint8Array, Int16Array, Float32Array, ArrayBuffer, DataView,
};
g.window = g; g.globalThis = g;
vm.createContext(g);
for (const f of ['web-shared/transport/rig-transport.js', 'web-standalone/civ/icom.js', 'web-standalone/civ/rig-caps.js',
    'web-standalone/transport/serial-transport.js']) vm.runInContext(fs.readFileSync(path.join(web, f), 'utf8'), g, { filename: f });

const rig = new FakeRig();
g.navigator.serial = { getPorts: async () => [rig], requestPort: async () => rig };
const t = new g.SerialRigTransport({ onProgress() {} });
// The page's view: what applyVfoFreqMessage keeps.
const page = { A: 0, B: 0, tx: false, errors: [] };
let closes = 0;
t.addEventListener('close', () => { closes++; });
t.addEventListener('message', (e) => {
    const m = e.detail;
    if (m.vfoAFrequency !== undefined) page.A = m.vfoAFrequency;
    if (m.vfoBFrequency !== undefined) page.B = m.vfoBFrequency;
    if (m.transmitting !== undefined) page.tx = m.transmitting;
    if (m.type === 'txAudioError') page.errors.push(m.reason);
});
const until = async (f, ms) => { const end = Date.now() + ms; while (Date.now() < end) { if (f()) return true; await sleep(20); } return f(); };

await t.connect();
check(t.isOpen(), 'connected');
await until(() => rig.mods['0066'] === 3 && rig.mods['0067'] === 3 && page.A && page.B, 3000);
const usb = rig.mods['0066'];
check(usb === 3 && rig.mods['0067'] === 3, 'the modulation input is set to USB for the session');

// VFO B
t.sendCommand({ cmd: 'selectVFO', value: 'B' });
await sleep(150);
const seenB = [];
const watch = (e) => { if (e.detail.vfoBFrequency !== undefined) seenB.push(e.detail.vfoBFrequency); };
t.addEventListener('message', watch);
t.sendCommand({ cmd: 'setFrequency', value: 7074000 });
await sleep(200);
check(rig.freq[1] === 7074000 && rig.freq[0] === 14200000, 'VFO B tuned on the radio');
check(page.B === 7074000, 'VFO B shows its new frequency');
check(page.A === 14200000, 'VFO A keeps its own (' + page.A + ')');
check(seenB.every((hz) => hz === 7074000), 'VFO B does not jump back');
t.sendCommand({ cmd: 'selectVFO', value: 'A' });

// TX audio
const chunk = () => { const b = new ArrayBuffer(6 + 960 * 2); new DataView(b).setUint8(0, 3); return b; };
const speak = async () => { for (let i = 0; i < 8; i++) { t.sendAudioFrame(chunk()); await sleep(10); } };
devices = [{ kind: 'audiooutput', deviceId: 'default', label: 'Built-in speakers' }];
await speak();
check(sinks.length === 0, 'no radio output: nothing goes to the speakers');
check(page.errors.length === 1, 'and the page is told once (' + page.errors.length + ')');
devices.push({ kind: 'audiooutput', deviceId: 'rig', label: 'USB Audio CODEC' });
store.set('directTxAudioId', 'gone');
t._txAudio.failedAt = undefined;
await speak();
check(sinks.length > 0 && sinks.every((s) => s === 'rig'), 'with it back, TX audio goes to the radio');

// A small read error on the air
t.sendCommand({ cmd: 'setPTT', value: true });
await until(() => rig.ptt, 1000);
rig.readError('FramingError');
await sleep(300);
check(t.isOpen() && closes === 0, 'a framing error does not end the link');
t.sendCommand({ cmd: 'setPTT', value: false });
check(await until(() => !rig.ptt, 1000), 'PTT off still gets through after it');

// The cable is pulled on the air, and put back
t.sendCommand({ cmd: 'setPTT', value: true });
await until(() => rig.ptt, 1000);
rig.unplug();
await sleep(100);
check(!t.isOpen() && closes === 1 && !page.tx, 'unplugged: link closed, TX not shown');
const n = rig.log.length;
rig.plugged = true;
check(await until(() => t.isOpen(), 6000), 'the port is opened again by itself');
await until(() => !rig.ptt, 1000);
check(!rig.ptt, 'and the radio is unkeyed');
check(rig.log.slice(n).filter((h) => h !== '1900')[0] === '1c0000', 'before anything else');
check(!rig.log.slice(n).includes('1c0001'), 'never keyed again');

// A close while transmitting
await sleep(300);
t.sendCommand({ cmd: 'setPTT', value: true });
await until(() => rig.ptt, 1000);
await t.close();
check(!rig.ptt, 'close while transmitting unkeys');
check(rig.mods['0066'] === 0 && rig.mods['0067'] === 1, 'close puts the modulation inputs back');
check(!rig.opened, 'and closes the port');
await t.connect();
check(t.isOpen(), 'it can be connected again');
await t.close();
console.log(failed ? failed + ' failed' : 'all ok');
process.exit(failed ? 1 : 0);
