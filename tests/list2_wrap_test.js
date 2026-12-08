// Offline check for patches/list2_wrap.py: run the real _showFocus and _handleMC* of the stock and
// patched List2Ctrl.js on a fake control (real dataList item shape, real scroll chain from _scrollTo
// down to _setTopListItem, DOM items like the control's own). The knob wraps: one more step down
// from the last item goes to the first enabled item, one more step up from the first goes to the
// last enabled one; the list jumps with it. Held tilt auto-scroll (_handleMCDown/Up(true), the way
// the stock interval calls them) never wraps; it stops at the end as stock does. Letter index and
// list reorder are stock. Touch scrolling is not touched by the patch and not tested here.
// Usage: node list2_wrap_test.js <stock List2Ctrl.js> <patched List2Ctrl.js>
'use strict';
const fs = require('fs');
const vm = require('vm');

const FUNCS = ['_showFocus', '_handleMCDown', '_handleMCUp', '_handleMCCW', '_handleMCCCW',
  '_getFocussedIndex', '_getRelativeFocussedIndex', '_realToRelativeIndex', '_relativeToRealIndex',
  '_scrollTo', '_performScroll', '_animateScroll', '_setTopListItem', '_getSnapPosition',
  '_scrollDownOne', '_scrollUpOne', '_getNearestEnabledItemByDirection', '_hideFocus', 'hasDataList',
  '_checkScrollable', '_scrollerAnimationEnd'];

function extract(src, name) {
  const head = 'List2Ctrl.prototype.' + name + ' = function';
  const s = src.indexOf(head);
  if (s < 0) throw new Error('missing ' + name);
  const e = src.indexOf('\n};', s);
  if (e < 0) throw new Error('no body end for ' + name);
  return src.slice(s, e + 3);
}

function element() {
  const cls = {};
  return { classList: { add(k) { cls[k] = 1; }, remove(k) { delete cls[k]; }, contains(k) { return !!cls[k]; } } };
}

// A control as the stock file sees it: n items, the disabled ones in `disabled`, initial focus
// placed the way a real move places it (absolute _showFocus, which also scrolls it on screen).
function build(path, n, visibleItems, disabled, focus) {
  const src = fs.readFileSync(path, 'latin1');
  const ctx = { log: { debug() {}, info() {}, warn() {}, error() {} } };
  vm.createContext(ctx);
  vm.runInContext('function List2Ctrl() {}', ctx);
  vm.runInContext(FUNCS.map((f) => extract(src, f)).join('\n'), ctx);
  const ctrl = {
    m: { min: Math.min, max: Math.max },
    _hasFocus: true, _inputMode: 'controller', _reorderTouchElt: null, _inLoading: false,
    _reorderCurrentIndex: -1, _inListReorder: false, _inLetterIndexMulticontroller: false,
    _showFocusAnimation: false, _lastItemWithFocus: null, _prevTopItem: 0, _scrollNature: '',
    _inScroll: false, _VENDOR: 'webkit', scrollerAnimationEndCallback: null,
    _topItem: 0, _isScrollable: false,   // set up as the real control does before the first paint
    properties: { itemHeight: 79, visibleItems: visibleItems, scrollingDuringLoading: true,
      enableItemRequestOnScroll: false },
    dataList: { items: [], itemCount: n, itemCountKnown: true },
    scroller: { offsetTop: 0, style: {}, addEventListener() {}, removeEventListener() {} },
    items: [],
    _getDOMItem(i) { return this.items[i] ? this.items[i].domElt : null; },
    _setLetterIndexPosition() {},   // letter index mode is stock and not exercised here
    _updateScrollIndicator() {},    // the scrollbar drawing
    _updateRange() {},              // the DOM window refill
  };
  for (let i = 0; i < n; i++) {
    ctrl.dataList.items.push({ disabled: disabled.indexOf(i) >= 0, text1Id: 'item' + i });
    ctrl.items.push({ ref: i, domElt: element() });
  }
  for (const f of FUNCS) ctrl[f] = vm.runInContext('List2Ctrl.prototype.' + f, ctx);
  // _maxScrollY as the stock set-up computes it: mask.offsetHeight - scroller.offsetHeight
  ctrl._maxScrollY = -Math.max(0, n - visibleItems) * ctrl.properties.itemHeight;
  ctrl._checkScrollable();
  if (focus != null) ctrl._showFocus(focus);
  return ctrl;
}

const at = (c) => c._getFocussedIndex();

let bad = 0;
const ok = (c, m) => { console.log((c ? 'ok   ' : 'FAIL ') + m); if (!c) bad++; };
const stockPath = process.argv[2], patPath = process.argv[3];

// 1. ordinary moves are unchanged (both files)
for (const [name, path] of [['stock', stockPath], ['patched', patPath]]) {
  const c = build(path, 20, 6, [5, 6], 4);
  c._handleMCCW();                                   // rotate cw: down, skipping the disabled ones
  ok(at(c) === 7 && c._topItem === 3, name + ': rotate down skips disabled 5,6 to item 7 and scrolls to 3');
  c._handleMCCCW();
  ok(at(c) === 4 && c._topItem === 3, name + ': rotate up goes back to item 4, list stays at 3');
  const t = build(path, 20, 6, [], 10);
  t._handleMCDown();
  ok(at(t) === 11, name + ': single tilt down from 10 goes to 11');
  t._handleMCUp();
  ok(at(t) === 10, name + ': single tilt up goes back to 10');
  for (let i = 0; i < 40; i++) t._handleMCDown(true);   // held tilt: the stock interval call
  ok(at(t) === 19 && t._topItem === 14, name + ': held tilt down stops at the last item, no wrap');
  const u = build(path, 20, 6, [], 10);
  u._handleMCUp();
  for (let i = 0; i < 40; i++) u._handleMCUp(true);
  ok(at(u) === 0 && u._topItem === 0, name + ': held tilt up stops at the first item, no wrap');
  const one = build(path, 1, 6, [], 0);
  one._handleMCCW(); one._handleMCCCW(); one._handleMCDown(); one._handleMCUp();
  ok(at(one) === 0 && one._topItem === 0, name + ': a 1-item list never moves');
  const zero = build(path, 0, 6, [], null);
  zero._handleMCCW(); zero._handleMCCCW(); zero._handleMCDown(); zero._handleMCUp();
  ok(at(zero) === null && zero._topItem === 0, name + ': a 0-item list never moves');
  const all = build(path, 20, 6, Array.from({ length: 20 }, (x, i) => i), 19);
  all._handleMCCW();
  ok(at(all) === 19 && all._topItem === 14, name + ': every item disabled: nothing moves (stock skip)');
}

// 2. the knob wraps (patched only)
{
  const s = build(stockPath, 20, 6, [], 19), p = build(patPath, 20, 6, [], 19);
  s._handleMCCW();
  ok(at(s) === 19 && s._topItem === 14, 'stock: rotate down at the last item stays there');
  p._handleMCCW();
  ok(at(p) === 0 && p._topItem === 0, 'patched: rotate down at the last item goes to the first, list jumps to the top');
  const s2 = build(stockPath, 20, 6, [], 0), p2 = build(patPath, 20, 6, [], 0);
  s2._handleMCCCW();
  ok(at(s2) === 0 && s2._topItem === 0, 'stock: rotate up at the first item stays there');
  p2._handleMCCCW();
  ok(at(p2) === 19 && p2._topItem === 14, 'patched: rotate up at the first item goes to the last, list jumps to the bottom');
  const s3 = build(stockPath, 20, 6, [], 19), p3 = build(patPath, 20, 6, [], 19);
  s3._handleMCDown();
  ok(at(s3) === 19, 'stock: single tilt down at the last item stays there');
  p3._handleMCDown();
  ok(at(p3) === 0 && p3._topItem === 0, 'patched: single tilt down at the last item wraps to the first');
  const s4 = build(stockPath, 20, 6, [], 0), p4 = build(patPath, 20, 6, [], 0);
  s4._handleMCUp();
  ok(at(s4) === 0, 'stock: single tilt up at the first item stays there');
  p4._handleMCUp();
  ok(at(p4) === 19 && p4._topItem === 14, 'patched: single tilt up at the first item wraps to the last');
}

// 3. held tilt auto-scroll never wraps (patched): it may cross once (the press was a single step),
//    but the interval that follows never wraps again, so a long hold cannot go round for ever.
{
  const h = build(patPath, 20, 6, [], 19);
  h._handleMCDown();                                 // downStart: the single step wraps to 0
  ok(at(h) === 0, 'patched: the press of a held tilt at the end wraps once');
  const seen = [];
  for (let i = 0; i < 40; i++) { h._handleMCDown(true); seen.push(at(h)); }
  ok(seen[seen.length - 1] === 19, 'patched: the held tilt auto-scroll ends at the last item again');
  ok(seen.indexOf(0) < 0, 'patched: the interval never wraps back to the first item');
}

// 4. disabled targets (patched): the wrap lands on the first/last enabled item, never on a
//    disabled one; if every item is disabled nothing moves.
{
  const a = build(patPath, 20, 6, [0], 19);
  a._handleMCCW();
  ok(at(a) === 1 && a._topItem === 1, 'patched: wrap down lands on the first enabled item (1), not on disabled 0');
  const b = build(patPath, 20, 6, [0, 1, 2, 3, 4, 5], 19);
  b._handleMCCW();
  ok(at(b) === 6 && b._topItem === 6, 'patched: wrap down skips the whole disabled head');
  const c = build(patPath, 20, 6, [19], 0);
  c._handleMCCCW();
  ok(at(c) === 18 && c._topItem === 13, 'patched: wrap up lands on the last enabled item (18) at the bottom row');
  const d = build(patPath, 20, 6, Array.from({ length: 20 }, (x, i) => i), 19);
  d._handleMCCW();
  ok(at(d) === 19 && d._topItem === 14, 'patched: wrap down with every item disabled: nothing moves');
  const e = build(patPath, 20, 6, Array.from({ length: 20 }, (x, i) => i), 0);
  e._handleMCCCW();
  ok(at(e) === 0 && e._topItem === 0, 'patched: wrap up with every item disabled: nothing moves');
}

// 5. the wiring: only the known edits exist in the patched file.
{
  const stock = fs.readFileSync(stockPath, 'latin1'), pat = fs.readFileSync(patPath, 'latin1');
  const count = (t, s) => t.split(s).length - 1;
  ok(count(pat, "this._showFocus('down', undefined, undefined, undefined, autoScroll)") === 2
     && count(pat, "this._showFocus('up', undefined, undefined, undefined, autoScroll)") === 2,
    'patched: the four tilt _showFocus calls pass the auto-scroll flag');
  ok(count(pat, 'this._handleMCDown(true)') === 1 && count(pat, 'this._handleMCUp(true)') === 1
     && count(pat, 'this._handleMCDown.bind(this, true)') === 1
     && count(pat, 'this._handleMCUp.bind(this, true)') === 1,
    'patched: the four held auto-scroll call sites pass the flag');
  ok(count(stock, 'this._handleMCDown(true)') === 0 && count(stock, 'this._handleMCDown.bind(this, true)') === 0,
    'stock has none of the flag call sites');
  ok(count(pat, "_showFocusLetterIndex('down')") === count(stock, "_showFocusLetterIndex('down')")
     && count(pat, '_reorderItemDown()') === count(stock, '_reorderItemDown()')
     && count(pat, '_reorderItemUp()') === count(stock, '_reorderItemUp()'),
    'letter index and list reorder call sites are untouched');
  ok(count(pat, "_showFocus('down');") === count(stock, "_showFocus('down');"),
    'the rotate and secondary _showFocus calls stay as stock (wrap is the default there)');
  const head = 'List2Ctrl.prototype._showFocus = function(item, allowOffscreen, simulationMode, abortMode, autoScroll)';
  ok(pat.indexOf(head) >= 0, 'patched: _showFocus takes the auto-scroll flag');
  ok(count(pat, 'true !== autoScroll') === 2, 'patched: both wrap blocks are gated on the flag');
  // a line diff (LCS) of stock and patched consists of exactly the known edits, in order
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
  const sl = stock.split('\n'), pl = pat.split('\n');
  const D = '                // cmu-tune: one more step ';
  const got = hunks(sl, pl).map((h) => ({ del: h.del, add: h.add }));
  const want = [
    { del: [sl.find((l) => l.startsWith('List2Ctrl.prototype._showFocus = function'))],
      add: ['List2Ctrl.prototype._showFocus = function(item, allowOffscreen, simulationMode, abortMode, autoScroll)'] },
    { del: ['                var nextRealFocussedIndex = this.m.min(lastFocussedIndex+1, this.dataList.itemCount-1);'],
      add: ['                var nextRealFocussedIndex = this.m.min(lastFocussedIndex+1, this.dataList.itemCount-1);',
        D + 'down from the last item goes to the first enabled item (the knob wraps)',
        '                if (true !== autoScroll && this.dataList.itemCount > 1 && lastFocussedIndex+1 > this.dataList.itemCount-1)',
        '                {',
        '                    var cmutuneFirst = 0;',
        '                    while (this.dataList.items[cmutuneFirst].disabled)',
        '                    {',
        '                        if (cmutuneFirst >= this.dataList.itemCount-1) { cmutuneFirst = -1; break; }',
        '                        cmutuneFirst++;',
        '                    }',
        '                    if (cmutuneFirst >= 0)',
        '                    {',
        '                        nextRealFocussedIndex = cmutuneFirst;',
        '                        this._scrollTo(cmutuneFirst, 0);   // the item at the top of the screen',
        '                    }',
        '                }'] },
    { del: ['                var nextRealFocussedIndex = this.m.max(lastFocussedIndex-1, 0);'],
      add: ['                var nextRealFocussedIndex = this.m.max(lastFocussedIndex-1, 0);',
        D + 'up from the first item goes to the last enabled item (the knob wraps)',
        '                if (true !== autoScroll && this.dataList.itemCount > 1 && lastFocussedIndex-1 < 0)',
        '                {',
        '                    var cmutuneLast = this.dataList.itemCount-1;',
        '                    while (this.dataList.items[cmutuneLast].disabled)',
        '                    {',
        '                        if (cmutuneLast <= 0) { cmutuneLast = -1; break; }',
        '                        cmutuneLast--;',
        '                    }',
        '                    if (cmutuneLast >= 0)',
        '                    {',
        '                        nextRealFocussedIndex = cmutuneLast;',
        '                        this._scrollTo(cmutuneLast + 1 - this.properties.visibleItems, 0);   // the item at the bottom of the screen',
        '                    }',
        '                }'] },
    { del: ['List2Ctrl.prototype._handleMCDown = function()'],
      add: ['List2Ctrl.prototype._handleMCDown = function(autoScroll)'] },
    { del: ["                    this._showFocus('down');"], add: ["                    this._showFocus('down', undefined, undefined, undefined, autoScroll);"] },
    { del: ["                    this._showFocus('down');"], add: ["                    this._showFocus('down', undefined, undefined, undefined, autoScroll);"] },
    { del: ['                            this._handleMCDown();                                                       // do the first scroll down'],
      add: ['                            this._handleMCDown(true);                                                   // do the first scroll down'] },
    { del: ['                            this._tiltHoldIntervalId = setInterval(this._handleMCDown.bind(this), this.properties.autoscrollTier1Interval); // schedule auto scroll down for first tier'],
      add: ['                            this._tiltHoldIntervalId = setInterval(this._handleMCDown.bind(this, true), this.properties.autoscrollTier1Interval); // schedule auto scroll down for first tier'] },
    { del: ['List2Ctrl.prototype._handleMCUp = function()'],
      add: ['List2Ctrl.prototype._handleMCUp = function(autoScroll)'] },
    { del: ["                    this._showFocus('up');"], add: ["                    this._showFocus('up', undefined, undefined, undefined, autoScroll);"] },
    { del: ["                    this._showFocus('up');"], add: ["                    this._showFocus('up', undefined, undefined, undefined, autoScroll);"] },
    { del: ['                            this._handleMCUp();                                                       // do the first scroll up'],
      add: ['                            this._handleMCUp(true);                                                   // do the first scroll up'] },
    { del: ['                            this._tiltHoldIntervalId = setInterval(this._handleMCUp.bind(this), this.properties.autoscrollTier1Interval); // schedule auto scroll up for first tier'],
      add: ['                            this._tiltHoldIntervalId = setInterval(this._handleMCUp.bind(this, true), this.properties.autoscrollTier1Interval); // schedule auto scroll up for first tier'] },
  ];
  ok(JSON.stringify(got) === JSON.stringify(want),
    'patched: exactly the known edits changed the file (' + got.length + ' hunks at stock line '
      + hunks(sl, pl).map((h) => sl.indexOf(h.del[0]) + 1).join(',') + ')');
}

process.exit(bad ? 1 : 0);
