// Audit 8.2 / 8.4: the start page and the RADIO overlay say each radio's
// state in words and colour, and every button stays clickable. The page's
// own functions from resources/web/index.html against a fake DOM.
import { readFileSync } from 'node:fs';
import vm from 'node:vm';

const html = readFileSync(new URL('../resources/web/index.html', import.meta.url), 'utf8');
const grab = (from, to) => {
    const a = html.indexOf(from), b = html.indexOf(to, a);
    if (a < 0 || b < 0) throw new Error('not found: ' + from);
    return html.slice(a, b);
};
let fails = 0;
const check = (ok, what) => { if (!ok) { console.log('FAIL ' + what); fails++; } };

const node = (tag) => {
    const n = { tag, children: [], textContent: '', className: '', title: '', disabled: false, listeners: {},
        appendChild(c) { this.children.push(c); }, addEventListener(e, f) { this.listeners[e] = f; },
        classList: { list: [], add(c) { this.list.push(c); }, toggle() {} } };
    Object.defineProperty(n, 'innerHTML', { set() { this.children = []; } });
    return n;
};
const box = node('div'), body = node('div');
const picked = [], made = [];
const sb = {
    document: { querySelectorAll: () => [box], getElementById: () => body, createElement: node },
    radioList: [], radioIndex: 0, ampConfigured: false, sessionClosed: false, lanConnected: false,
    radioBarred: false, radioListStyle: '', stationMode: false,
    radioHolder: () => '', pickRadio: (i) => { picked.push(i); return true; }, setPanel() {},
    RADIO_TYPE_LABEL: { flex: 'FLEX LAN' },
    makeFuncBtn(label, state, active, fn) {
        const b = node('button'), st = node('span');
        b.querySelector = () => st;
        made.push({ label, state, active, fn, st, b });
        return b;
    },
};
vm.createContext(sb);
vm.runInContext(grab('function radioCount()', '\n', ) , sb);
vm.runInContext(grab('function renderRadioChoices()', 'function showRadioSwitching('), sb);

const cases = [
    [{ reach: 'up' }, 'ready', 'ok'],
    [{ reach: 'down', reachWhy: 'no answer' }, 'no answer', 'bad'],
    [{ reach: 'down', reachWhy: 'refused' }, 'refused', 'bad'],
    [{ reach: 'down', reachWhy: 'no address' }, 'no address', 'bad'],
    [{ reach: 'checking' }, 'checking', 'wait'],
    [{ reach: 'none' }, 'not checked', 'wait'],
    [{ reach: 'up', power: 'off' }, 'off when last used', 'wait'],
    [{ reach: 'down', reachWhy: 'no answer', power: 'off' }, 'no answer', 'bad'],
];
sb.radioList = cases.map((c, i) => ({ name: 'R' + i, type: 'flex', ...c[0] }));
sb.radioIndex = 0;
vm.runInContext('renderRadioChoices(); renderRadioOverlay();', sb);
const buttons = box.children.filter((c) => c.tag === 'button');
cases.forEach(([, text, cls], i) => {
    const w = buttons[i].children[0];
    check(w && w.textContent === text && w.className === 'radio-state ' + cls, 'start page ' + i + ': ' + (w && w.textContent));
    check(!buttons[i].disabled, 'button ' + i + ' disabled');
    buttons[i].listeners.click({ stopPropagation() {} });
    const m = made[i];
    check(m.state === (i === 0 ? 'IN USE · ' : '') + text.toUpperCase() && m.st.classList.list.includes('st-' + cls),
          'overlay ' + i + ': ' + m.state);
});
check(picked.length === cases.length, 'every radio can be chosen whatever its state');

// The connected radio, switched off: known now, not remembered.
sb.lanConnected = true; sb.radioIndex = 6;
vm.runInContext('renderRadioChoices();', sb);
check(box.children.filter((c) => c.tag === 'button')[6].children[0].textContent === 'off', 'connected and off');
// Disconnected from the server: nothing is checked for this page any more.
sb.sessionClosed = true;
vm.runInContext('renderRadioChoices();', sb);
check(box.children.filter((c) => c.tag === 'button').every((b) => b.children.length === 0), 'no old words once disconnected');

// Radio access: a radio that is not this user's is an empty place - no button
// for it, and the others keep their own numbers.
sb.sessionClosed = false; sb.lanConnected = false; sb.radioIndex = 0; picked.length = 0;
sb.radioList = [{ name: 'Flex', type: 'flex', reach: 'up' }, { hidden: true }, { name: 'IC', type: 'icomlan', reach: 'up' }];
sb.radioListStyle = 'stacked';
vm.runInContext('renderRadioChoices();', sb);
let shown = box.children.filter((c) => c.tag === 'button');
check(shown.length === 2 && shown[1].textContent === 'IC', 'a hidden radio has no button');
shown[1].listeners.click({ stopPropagation() {} });
check(picked.length === 1 && picked[0] === 2, 'the radio after a hidden one keeps its number');
check(box.children.filter((c) => c.className === 'radio-group').map((c) => c.textContent).join() === 'FLEX,ICOM',
      'stacked: Flex and Icom under their own heading');
sb.radioList = [{ hidden: true }, { name: 'IC', type: 'icomlan', reach: 'up' }];
sb.radioBarred = true;
vm.runInContext('renderRadioChoices();', sb);
check(box.children.some((c) => c.className === 'radio-barred') && box.children.filter((c) => c.tag === 'button').length === 1,
      'barred: told so, and offered the one radio that is theirs');

if (fails) process.exit(1);
console.log('radio states: all checks passed');
