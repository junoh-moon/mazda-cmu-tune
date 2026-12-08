// Offline check for patches/mainmenu_wrap.py: run the real _offsetFocus and _fastTiltStep of the
// stock and patched MainMenuCtrl.js on a fake control. One more turn cw from the last coin goes to
// the first, one more turn ccw from the first goes to the last. Held fast tilt (_fastTiltStep, the
// way the stock interval calls it) still stops at the ends instead of cycling. Touch is not touched
// by the patch and not tested here.
// Usage: node mainmenu_wrap_test.js <stock MainMenuCtrl.js> <patched MainMenuCtrl.js>
'use strict';
const fs = require('fs');
const vm = require('vm');

const FUNCS = ['_getFocus', '_setFocus', '_offsetFocus', '_fastTiltStep',
  'handleControllerEvent', '_startTiltHoldTimer', '_cancelFastTilt', '_startFastTiltInterval'];

// the setTimeout/setInterval of the stock tilt-hold scheduling and of the wrap's cancel timer,
// recorded so a test can fire a hold or see a timer cancelled
function fakeTimers() {
  const pending = [];
  return {
    pending: pending,
    setTimeout(fn, ms) { pending.push({ fn: fn, ms: ms, cleared: false }); return pending.length; },
    clearTimeout(id) { if (pending[id - 1]) pending[id - 1].cleared = true; },
    setInterval(fn, ms) { pending.push({ fn: fn, ms: ms, interval: true, cleared: false }); return pending.length; },
    clearInterval(id) { if (pending[id - 1]) pending[id - 1].cleared = true; },
  };
}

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
  const timers = fakeTimers();
  const ctx = { log: { debug() {}, info() {}, warn() {}, error() {} },
    framework: { common: { beep() {} } },
    setTimeout: timers.setTimeout, clearTimeout: timers.clearTimeout,
    setInterval: timers.setInterval, clearInterval: timers.clearInterval };
  vm.createContext(ctx);
  vm.runInContext('function MainMenuCtrl() {}', ctx);
  vm.runInContext(FUNCS.map((f) => extract(src, f)).join('\n'), ctx);
  const ctrl = {
    _coins: [], _fastTiltDirection: 0,
    // highlight as the test sees it (the real one drives the DOM)
    _highlight: -1,
    _setHighlight(index) { this._highlight = index; },
    _allowInput: true, _prvFocus: -1, _lastControllerStartEvent: '',
    properties: { tiltHoldTime: 1500, tiltStepTime: 100 },
  };
  for (let i = 0; i < 5; i++) ctrl._coins.push({ hasFocus: false });
  for (const f of FUNCS) ctrl[f] = vm.runInContext('MainMenuCtrl.prototype.' + f, ctx);
  ctrl._setFocus(2); ctrl._setHighlight(2);
  ctrl._timers = timers;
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

// 3. a tilt press at an end defers its wrap to the release (G3-2 review): a quick release wraps,
//    a tilt held past the stock tiltHoldTime keeps the end (the press's cancel timer runs then).
//    A press away from the ends keeps the stock single step and hold.
const fire = (c, ms) => {   // fire the not-yet-cleared one-shot timers of this duration
  for (const t of c._timers.pending) if (!t.cleared && !t.interval && t.ms === ms) t.fn();
  return c;
};
{
  const p = build(patPath);
  put(p, 4);
  p.handleControllerEvent('rightStart');             // the press
  ok(at(p) === 4, 'patched: the press of a tilt at the last coin does not move yet');
  p.handleControllerEvent('right');                  // the quick release
  ok(at(p) === 0 && p._highlight === 0, 'patched: a quick release wraps to the first coin');
  const p2 = build(patPath);
  put(p2, 0);
  p2.handleControllerEvent('leftStart');
  ok(at(p2) === 0, 'patched: the press of a tilt at the first coin does not move yet');
  p2.handleControllerEvent('left');
  ok(at(p2) === 4 && p2._highlight === 4, 'patched: a quick release left wraps to the last coin');
  const h = build(patPath);
  put(h, 4);
  h.handleControllerEvent('rightStart');
  fire(h, 1500);                                     // held past tiltHoldTime: the cancel timer
  ok(at(h) === 4, 'patched: a tilt held past the threshold keeps the last coin');
  h.handleControllerEvent('right');                  // released after the hold
  ok(at(h) === 4, 'patched: releasing after the hold still keeps the end');
  const m = build(patPath);
  put(m, 2);
  m.handleControllerEvent('rightStart');
  ok(at(m) === 3, 'patched: a press away from the ends steps as stock');
  m.handleControllerEvent('right');
  ok(at(m) === 3, 'patched: the release away from the ends does not wrap');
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
  const R = '                // cmu-tune: ';
  const defer = (dir, pend, clamp) => [
    D + 'one turn ' + (dir === -1 ? 'ccw from the first coin goes to the last' : 'cw from the last coin goes to the first') + ' (the knob wraps);',
    '        // a tilt press defers its wrap to the release, a hold past the threshold keeps it',
    '        if (this._lastControllerStartEvent === "' + (dir === -1 ? 'leftStart' : 'rightStart') + '")',
    '        {',
    '            this._cmutuneWrapPending = ' + pend + ';',
    '            clearTimeout(this._cmutuneWrapTimerId);',
    '            this._cmutuneWrapTimerId = setTimeout(function() { this._cmutuneWrapPending = null; }.bind(this), this.properties.tiltHoldTime);',
    '            index = this._getFocus();   // the press stays; the release performs the wrap',
    '        }',
    '        else',
    '        {',
    '            index = ' + clamp + ';',
    '        }'];
  const perform = (pend, step) => [
    R + 'the release performs the wrap a press at the end deferred (G3-2)',
    '                if (this._cmutuneWrapPending === ' + pend + ')',
    '                {',
    '                    this._cmutuneWrapPending = null;',
    '                    clearTimeout(this._cmutuneWrapTimerId);',
    '                    this._cmutuneWrapTimerId = null;',
    '                    this._lastControllerStartEvent = "";   // the stock line below sets it as well',
    '                    this._offsetFocus(' + step + ');',
    '                }'];
  const got = hunks(sl, pl).map((h) => ({ del: h.del, add: h.add }));
  const want = [
    { del: ['        index = 0;'], add: defer(-1, -1, 4) },
    { del: ['        index = 4;'], add: defer(1, 1, 0) },
    { del: [], add: [
      '    // cmu-tune: fast tilt stops at the ends instead of cycling',
      '    if ((this._fastTiltDirection === -1 && this._getFocus() <= 0) ||',
      '        (this._fastTiltDirection === 1 && this._getFocus() >= 4))',
      '    {',
      '        return;',
      '    }'] },
    { del: [], add: perform(-1, -1) },
    { del: [], add: perform(1, 1) },
  ];
  ok(JSON.stringify(got) === JSON.stringify(want),
    'patched: exactly the known edits changed the file (' + got.length + ' hunks at stock line '
      + hunks(sl, pl).map((h) => sl.indexOf(h.del[0]) + 1).join(',') + ')');
  const count = (t, s) => t.split(s).length - 1;
  ok(count(pat, 'this._offsetFocus(-1)') === count(stock, 'this._offsetFocus(-1)') + 1
     && count(pat, 'this._offsetFocus(1)') === count(stock, 'this._offsetFocus(1)') + 1,
    'the ccw/cw call sites stay as stock, one perform added to each release');
  ok(count(pat, 'this._offsetFocus(this._fastTiltDirection);') === 3,
    'the tilt start and fast tilt call sites stay as stock');
}

process.exit(bad ? 1 : 0);
