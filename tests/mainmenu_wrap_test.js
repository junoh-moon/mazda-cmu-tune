// Offline check for patches/mainmenu_wrap.py: run the real _offsetFocus and _fastTiltStep of the
// stock and patched MainMenuCtrl.js on a fake control. One more turn cw from the last coin goes to
// the first, one more turn ccw from the first goes to the last. Held fast tilt (_fastTiltStep, the
// way the stock interval calls it) still stops at the ends instead of cycling. Touch is not touched
// by the patch and not tested here.
// Usage: node mainmenu_wrap_test.js <stock MainMenuCtrl.js> <patched MainMenuCtrl.js>
'use strict';
const fs = require('fs');
const vm = require('vm');

const FUNCS = ['_getFocus', '_setFocus', '_offsetFocus', '_fastTiltStep'];

function extract(src, name) {
  const head = 'MainMenuCtrl.prototype.' + name + ' = function';
  const s = src.indexOf(head);
  if (s < 0) throw new Error('missing ' + name);
  const e = src.indexOf('\n};', s);
  if (e < 0) throw new Error('no body end for ' + name);
  return src.slice(s, e + 3);
}

function build(path) {
  const src = fs.readFileSync(path, 'latin1');
  const ctx = { log: { debug() {}, info() {}, warn() {}, error() {} } };
  vm.createContext(ctx);
  vm.runInContext('function MainMenuCtrl() {}', ctx);
  vm.runInContext(FUNCS.map((f) => extract(src, f)).join('\n'), ctx);
  const ctrl = {
    _coins: [], _fastTiltDirection: 0,
    // highlight as the test sees it (the real one drives the DOM)
    _highlight: -1,
    _setHighlight(index) { this._highlight = index; },
  };
  for (let i = 0; i < 5; i++) ctrl._coins.push({ hasFocus: false });
  for (const f of FUNCS) ctrl[f] = vm.runInContext('MainMenuCtrl.prototype.' + f, ctx);
  ctrl._setFocus(2); ctrl._setHighlight(2);
  return ctrl;
}

const at = (c) => c._getFocus();

let bad = 0;
const ok = (c, m) => { console.log((c ? 'ok   ' : 'FAIL ') + m); if (!c) bad++; };
const stockPath = process.argv[2], patPath = process.argv[3];

// 1. ordinary moves are unchanged (both files)
for (const [name, path] of [['stock', stockPath], ['patched', patPath]]) {
  const c = build(path);
  c._offsetFocus(-1);
  ok(at(c) === 1 && c._highlight === 1, name + ': ccw from 2 goes to 1');
  c._offsetFocus(1); c._offsetFocus(1);
  ok(at(c) === 3 && c._highlight === 3, name + ': cw twice goes to 3');
  // held fast tilt sweeps and stops at the ends, no cycling
  const f = build(path);
  f._fastTiltDirection = 1; f._setFocus(0);
  for (let i = 0; i < 10; i++) f._fastTiltStep();
  ok(at(f) === 4, name + ': fast tilt right stops at the last coin');
  const g = build(path);
  g._fastTiltDirection = -1; g._setFocus(4);
  for (let i = 0; i < 10; i++) g._fastTiltStep();
  ok(at(g) === 0, name + ': fast tilt left stops at the first coin');
}

// 2. the knob wraps (patched only)
const put = (c, f) => { c._setFocus(f); c._setHighlight(f); };
{
  const s = build(stockPath), p = build(patPath);
  put(s, 4); s._offsetFocus(1);
  ok(at(s) === 4 && s._highlight === 4, 'stock: cw at the last coin stays there');
  put(p, 4); p._offsetFocus(1);
  ok(at(p) === 0 && p._highlight === 0, 'patched: cw at the last coin goes to the first');
  const s2 = build(stockPath), p2 = build(patPath);
  put(s2, 0); s2._offsetFocus(-1);
  ok(at(s2) === 0 && s2._highlight === 0, 'stock: ccw at the first coin stays there');
  put(p2, 0); p2._offsetFocus(-1);
  ok(at(p2) === 4 && p2._highlight === 4, 'patched: ccw at the first coin goes to the last');
}

// 3. held fast tilt never cycles (patched): the press of a held tilt wraps once, then the sweep
//    walks back to the same end and stops there, so a long hold cannot go round for ever.
{
  const h = build(patPath);
  h._fastTiltDirection = 1; h._setFocus(4);
  h._offsetFocus(h._fastTiltDirection);           // leftStart/rightStart: the single step wraps
  ok(at(h) === 0, 'patched: the press of a held fast tilt at the end wraps once');
  for (let i = 0; i < 10; i++) h._fastTiltStep(); // the interval that follows
  ok(at(h) === 4, 'patched: the held fast tilt sweep ends at the last coin again');
  const k = build(patPath);
  k._fastTiltDirection = -1; k._setFocus(0);
  k._offsetFocus(k._fastTiltDirection);
  ok(at(k) === 4, 'patched: the press of a held fast tilt at the start wraps once');
  for (let i = 0; i < 10; i++) k._fastTiltStep();
  ok(at(k) === 0, 'patched: the held fast tilt sweep ends at the first coin again');
}

// 4. the wiring: a line diff (LCS) of stock and patched consists of exactly the known edits.
{
  const stock = fs.readFileSync(stockPath, 'latin1'), pat = fs.readFileSync(patPath, 'latin1');
  const sl = stock.split('\n'), pl = pat.split('\n');
  const hunks = (a, b) => {
    const n = a.length, m = b.length, w = m + 1, L = new Uint32Array((n + 1) * w);
    for (let i = n - 1; i >= 0; i--)
      for (let j = m - 1; j >= 0; j--)
        L[i * w + j] = a[i] === b[j] ? L[(i + 1) * w + j + 1] + 1 : Math.max(L[(i + 1) * w + j], L[i * w + j + 1]);
    const out = []; let i = 0, j = 0, cur = null;
    const flush = () => { if (cur) out.push(cur); cur = null; };
    while (i < n || j < m) {
      if (i < n && j < m && a[i] === b[j]) { flush(); i++; j++; }
      else if (j < m && (i === n || L[i * w + j + 1] >= L[(i + 1) * w + j])) { (cur = cur || { del: [], add: [] }).add.push(b[j++]); }
      else { (cur = cur || { del: [], add: [] }).del.push(a[i++]); }
    }
    flush();
    return out;
  };
  const D = '        // cmu-tune: ';
  const got = hunks(sl, pl).map((h) => ({ del: h.del, add: h.add }));
  const want = [
    { del: ['    if (index < 0)'], add: [D + 'one turn ccw from the first coin goes to the last (the knob wraps)', '    if (index < 0)'] },
    { del: ['        index = 0;'], add: ['        index = 4;'] },
    { del: ['    if (index > 4)'], add: [D + 'one turn cw from the last coin goes to the first (the knob wraps)', '    if (index > 4)'] },
    { del: ['        index = 4;'], add: ['        index = 0;'] },
    { del: [sl.find((l) => l.startsWith('MainMenuCtrl.prototype._fastTiltStep = function'))],
      add: ['MainMenuCtrl.prototype._fastTiltStep = function()',
        '    // cmu-tune: fast tilt stops at the ends instead of cycling',
        '    if ((this._fastTiltDirection === -1 && this._getFocus() <= 0) ||',
        '        (this._fastTiltDirection === 1 && this._getFocus() >= 4))',
        '    {',
        '        return;',
        '    }'] },
  ];
  ok(JSON.stringify(got) === JSON.stringify(want),
    'patched: exactly the known edits changed the file (' + got.length + ' hunks at stock line '
      + hunks(sl, pl).map((h) => sl.indexOf(h.del[0]) + 1).join(',') + ')');
  const count = (t, s) => t.split(s).length - 1;
  ok(count(pat, 'this._offsetFocus(-1)') === count(stock, 'this._offsetFocus(-1)')
     && count(pat, 'this._offsetFocus(1)') === count(stock, 'this._offsetFocus(1)'),
    'the ccw/cw call sites stay as stock (wrap is the default there)');
  ok(count(pat, 'this._offsetFocus(this._fastTiltDirection);') === 3,
    'the tilt start and fast tilt call sites stay as stock');
}

process.exit(bad ? 1 : 0);
