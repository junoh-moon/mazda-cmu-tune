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
  '_checkScrollable', '_scrollerAnimationEnd', '_displayWithoutText', 'handleControllerEvent'];

// the setTimeout/setInterval of the stock tilt-hold scheduling, recorded so a test can fire a
// hold (its first step and its interval) or see a timer cancelled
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
// opts.unloaded lists placeholder rows like the phone book's not-yet-loaded contacts (text1
// empty, a normal itemStyle). handleControllerEvent and the stock scheduling around it are the
// real code; the methods it calls for effects the tests do not check are stubs on the control.
function build(path, n, visibleItems, disabled, focus, opts) {
  const src = fs.readFileSync(path, 'latin1');
  const timers = fakeTimers();
  const ctx = { log: { debug() {}, info() {}, warn() {}, error() {} },
    setTimeout: timers.setTimeout, clearTimeout: timers.clearTimeout,
    setInterval: timers.setInterval, clearInterval: timers.clearInterval };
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
    _inDrag: false, _inSecondaryMulticontroller: false, _lastControllerEvent: '',
    _itemsWithNoText: ['style28'],
    properties: { itemHeight: 79, visibleItems: visibleItems, scrollingDuringLoading: true,
      enableItemRequestOnScroll: false,
      autoscrollTier1Timeout: 1500, autoscrollTier1Interval: 300,
      autoscrollTier2Timeout: 3000, autoscrollTier2Interval: 100 },
    dataList: { items: [], itemCount: n, itemCountKnown: true },
    scroller: { offsetTop: 0, style: {}, addEventListener() {}, removeEventListener() {} },
    items: [],
    _getDOMItem(i) { return this.items[i] ? this.items[i].domElt : null; },
    _setLetterIndexPosition() {},   // letter index mode is stock and not exercised here
    _updateScrollIndicator() {},    // the scrollbar drawing
    _updateRange() {},              // the DOM window refill
    _itemRemoveHit() {}, _indexRemoveHit() {}, _beep() {}, _scheduleLetterIndexSelect() {},
    _scrollDownPage() {}, _scrollUpPage() {}, _reorderItemDown() {}, _reorderItemUp() {},
    _showFocusLetterIndex() {}, _getFocussedLetterIndex() { return 0; },
    _requestMoreCalls: [],   // the ask for a not-yet-loaded row's data, recorded
    _requestMore(i, d) { this._requestMoreCalls.push([i, d]); },
  };
  for (let i = 0; i < n; i++) {
    if (opts && opts.unloaded && opts.unloaded.indexOf(i) >= 0)
      ctrl.dataList.items.push({ disabled: false, text1: '', itemStyle: 'style01' });
    else
      ctrl.dataList.items.push({ disabled: disabled.indexOf(i) >= 0, text1Id: 'item' + i });
    ctrl.items.push({ ref: i, domElt: element() });
  }
  for (const f of FUNCS) ctrl[f] = vm.runInContext('List2Ctrl.prototype.' + f, ctx);
  // _maxScrollY as the stock set-up computes it: mask.offsetHeight - scroller.offsetHeight
  ctrl._maxScrollY = -Math.max(0, n - visibleItems) * ctrl.properties.itemHeight;
  ctrl._checkScrollable();
  if (focus != null) ctrl._showFocus(focus);
  ctrl._timers = timers;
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
  s3.handleControllerEvent('downStart'); s3.handleControllerEvent('down');
  ok(at(s3) === 19, 'stock: single tilt down at the last item stays there');
  p3.handleControllerEvent('downStart'); p3.handleControllerEvent('down');
  ok(at(p3) === 0 && p3._topItem === 0, 'patched: single tilt down at the last item wraps to the first');
  const s4 = build(stockPath, 20, 6, [], 0), p4 = build(patPath, 20, 6, [], 0);
  s4.handleControllerEvent('upStart'); s4.handleControllerEvent('up');
  ok(at(s4) === 0, 'stock: single tilt up at the first item stays there');
  p4.handleControllerEvent('upStart'); p4.handleControllerEvent('up');
  ok(at(p4) === 19 && p4._topItem === 14, 'patched: single tilt up at the first item wraps to the last');
}

// 3. a tilt press at an end defers its wrap to the release (G3-2 review): a quick release wraps,
//    a tilt held past the stock tier-1 threshold keeps the end. The held auto-scroll itself (the
//    stock first step and the interval) never wraps, so a long hold cannot go round for ever.
const fire = (c, ms) => {   // a held tilt: the stock tier-1 timeout fires once...
  for (const t of c._timers.pending) if (!t.cleared && !t.interval && t.ms === ms) t.fn();
  return c;
};
const ticks = (c, ms, k) => {   // ...and its interval steps k times
  for (const t of c._timers.pending) if (!t.cleared && t.interval && t.ms === ms)
    for (let i = 0; i < k; i++) t.fn();
  return c;
};
{
  const q = build(patPath, 20, 6, [], 19);
  q.handleControllerEvent('downStart');              // the press
  ok(at(q) === 19, 'patched: the press of a tilt at the end does not move yet');
  q.handleControllerEvent('down');                   // the release, before the hold threshold
  ok(at(q) === 0 && q._topItem === 0, 'patched: a quick release after the press wraps to the first');
  const q2 = build(patPath, 20, 6, [], 0);
  q2.handleControllerEvent('upStart');
  ok(at(q2) === 0, 'patched: the press of a tilt up at the first item does not move yet');
  q2.handleControllerEvent('up');
  ok(at(q2) === 19 && q2._topItem === 14, 'patched: a quick release up wraps to the last item');
  const h = build(patPath, 20, 6, [], 19);
  h.handleControllerEvent('downStart');
  ok(at(h) === 19, 'patched: the press of a held tilt at the end does not move yet');
  fire(h, 1500);                                     // held: the stock tier-1 first step
  ticks(h, 300, 40);                                 // and the interval that follows
  ok(at(h) === 19 && h._topItem === 14, 'patched: a tilt held past the threshold keeps the end');
  h.handleControllerEvent('down');                   // released after the hold
  ok(at(h) === 19 && h._topItem === 14, 'patched: releasing after the hold still keeps the end');
  const m = build(patPath, 20, 6, [], 10);
  m.handleControllerEvent('downStart');
  fire(m, 1500); ticks(m, 300, 40);
  ok(at(m) === 19 && m._topItem === 14, 'patched: a held tilt from the middle scrolls to the last item and stops');
}

// 3b. finding 2: a wrap target that is in the list but not loaded yet (the phone book's
//     placeholder rows) is asked for its data, and the focus stays until it arrives; the next
//     step then wraps into the filled row.
{
  const p = build(patPath, 20, 6, [], 19, { unloaded: [0] });
  p._handleMCCW();                                   // rotate cw: the wrap target 0 is unloaded
  ok(at(p) === 19 && p._topItem === 14, 'patched: an unloaded wrap target below is not entered yet');
  ok(p._requestMoreCalls.length === 1 && p._requestMoreCalls[0][0] === 0 && p._requestMoreCalls[0][1] === 'down',
    'patched: the unloaded wrap target below asked for its data');
  p.dataList.items[0].text1 = 'Contact 0';           // the data arrived
  p._handleMCCW();
  ok(at(p) === 0 && p._topItem === 0, 'patched: the next step down wraps to the filled row');
  const u = build(patPath, 20, 6, [], 0, { unloaded: [19] });
  u._handleMCCCW();                                  // rotate ccw: the wrap target 19 is unloaded
  ok(at(u) === 0 && u._topItem === 0, 'patched: an unloaded wrap target above is not entered yet');
  ok(u._requestMoreCalls.length === 1 && u._requestMoreCalls[0][0] === 19 && u._requestMoreCalls[0][1] === 'up',
    'patched: the unloaded wrap target above asked for its data');
  u.dataList.items[19].text1 = 'Contact 19';
  u._handleMCCCW();
  ok(at(u) === 19 && u._topItem === 14, 'patched: the next step up wraps to the filled row');
}

// 3c. finding 3: the wrap fires when no enabled item remains in the direction, not only at the
//     index ends; the target is the first/last enabled item at the other end; a list with one
//     enabled item does not move.
{
  const a = build(patPath, 20, 6, [17, 18, 19], 16);
  a._handleMCCW();                                   // rotate down: 17..19 disabled, nothing below
  ok(at(a) === 0 && a._topItem === 0, 'patched: rotate down from the last enabled item wraps to the first');
  const b = build(patPath, 20, 6, [0, 1, 2, 3], 4);
  b._handleMCCCW();                                  // rotate up: 0..3 disabled, nothing above
  ok(at(b) === 19 && b._topItem === 14, 'patched: rotate up from the first enabled item wraps to the last');
  const g = build(patPath, 20, 6, [17, 18], 16);
  g._handleMCCW();
  ok(at(g) === 19 && g._topItem === 14, 'patched: an enabled item below a disabled gap is reached as stock does');
  const one = build(patPath, 20, 6, [0, 1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19], 4);
  one._handleMCCW();
  ok(at(one) === 4, 'patched: rotate down with one enabled item stays on it');
  one._handleMCCCW();
  ok(at(one) === 4, 'patched: rotate up with one enabled item stays on it');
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
  ok(count(pat, "\n                this._showFocus('down');\n") === count(stock, "\n                this._showFocus('down');\n")
     && count(pat, "\n                this._showFocus('up');\n") === count(stock, "\n                this._showFocus('up');\n"),
    'the rotate _showFocus calls stay as stock (wrap is the default there)');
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
  const got = hunks(sl, pl).map((h) => ({ del: h.del, add: h.add }));
  const hold = (dir) => dir === 'Down' ? [
    { del: ['                            this._handleMCDown();                                                       // do the first scroll down'],
      add: ['                            this._handleMCDown(true);                                                   // do the first scroll down'] },
    { del: ['                            this._tiltHoldIntervalId = setInterval(this._handleMCDown.bind(this), this.properties.autoscrollTier1Interval); // schedule auto scroll down for first tier'],
      add: ['                            this._tiltHoldIntervalId = setInterval(this._handleMCDown.bind(this, true), this.properties.autoscrollTier1Interval); // schedule auto scroll down for first tier'] },
  ] : [
    { del: ['                            this._handleMCUp();                                                       // do the first scroll up'],
      add: ['                            this._handleMCUp(true);                                                   // do the first scroll up'] },
    { del: ['                            this._tiltHoldIntervalId = setInterval(this._handleMCUp.bind(this), this.properties.autoscrollTier1Interval); // schedule auto scroll up for first tier'],
      add: ['                            this._tiltHoldIntervalId = setInterval(this._handleMCUp.bind(this, true), this.properties.autoscrollTier1Interval); // schedule auto scroll up for first tier'] },
  ];
  const rel = (dir) => [
    { del: [], add: [
      '                    // cmu-tune: a quick release performs the wrap its press deferred (G3-2)',
      "                    if (this._cmutuneWrapPending === '" + dir.toLowerCase() + "')",
      '                    {',
      '                        this._cmutuneWrapPending = null;',
      "                        this._showFocus('" + dir.toLowerCase() + "');",
      '                    }',
      ''] }];
  const sig = (fn) => [
    { del: ['List2Ctrl.prototype._handleMC' + fn + ' = function()'],
      add: ['List2Ctrl.prototype._handleMC' + fn + ' = function(autoScroll)'] },
    { del: [], add: ['    if (true === autoScroll) { this._cmutuneWrapPending = null; }   // cmu-tune: a held tilt keeps the end'] },
  ];
  const knob = (dir) => [
    { del: ["                    this._showFocus('" + dir.toLowerCase() + "');"],
      add: ["                    this._cmutunePress = (true === autoScroll) ? null : '" + dir.toLowerCase() + "';",
            "                    this._showFocus('" + dir.toLowerCase() + "', undefined, undefined, undefined, autoScroll);"] },
    { del: ["                    this._showFocus('" + dir.toLowerCase() + "');"],
      add: ["                    this._cmutunePress = (true === autoScroll) ? null : '" + dir.toLowerCase() + "';",
            "                    this._showFocus('" + dir.toLowerCase() + "', undefined, undefined, undefined, autoScroll);"] },
  ];
  const downBlock = [
    '                // cmu-tune: nothing enabled below -> the knob wraps to the first enabled item (G3-2)',
    '                if (true !== autoScroll && this.dataList.itemCount > 1)',
    '                {',
    '                    var cmutunePress = this._cmutunePress;',
    '                    this._cmutunePress = null;',
    '                    var cmutuneScan = -1;',
    '                    var cmutuneI;',
    '                    for (cmutuneI = lastFocussedIndex+1; cmutuneI < this.dataList.itemCount; cmutuneI++)',
    '                    {',
    '                        if (this.dataList.items[cmutuneI] && !this.dataList.items[cmutuneI].disabled) { cmutuneScan = cmutuneI; break; }',
    '                    }',
    '                    if (cmutuneScan < 0)',
    '                    {',
    '                        var cmutuneTarget = -1;',
    '                        for (cmutuneI = 0; cmutuneI < this.dataList.itemCount; cmutuneI++)',
    '                        {',
    '                            if (this.dataList.items[cmutuneI] && !this.dataList.items[cmutuneI].disabled) { cmutuneTarget = cmutuneI; break; }',
    '                        }',
    '                        if (cmutuneTarget >= 0 && cmutuneTarget !== lastFocussedIndex)',
    '                        {',
    '                            var cmutuneItem = this.dataList.items[cmutuneTarget];',
    "                            if (cmutuneItem.text1 == '' && this._displayWithoutText(cmutuneItem))",
    '                            {',
    '                                // cmu-tune: not loaded yet: ask for its data and stay until it arrives',
    "                                this._requestMore(cmutuneTarget, 'down');",
    '                            }',
    "                            else if (cmutunePress === 'down')",
    '                            {',
    '                                // cmu-tune: the press waits for the release; a hold keeps the end',
    "                                this._cmutuneWrapPending = 'down';",
    '                            }',
    '                            else',
    '                            {',
    '                                nextRealFocussedIndex = cmutuneTarget;',
    '                                this._scrollTo(cmutuneTarget, 0);   // the item at the top of the screen',
    '                            }',
    '                        }',
    '                    }',
    '                }'];
  const upBlock = [
    '                // cmu-tune: nothing enabled above -> the knob wraps to the last enabled item (G3-2)',
    '                if (true !== autoScroll && this.dataList.itemCount > 1)',
    '                {',
    '                    var cmutunePress = this._cmutunePress;',
    '                    this._cmutunePress = null;',
    '                    var cmutuneScan = -1;',
    '                    var cmutuneI;',
    '                    for (cmutuneI = lastFocussedIndex-1; cmutuneI >= 0; cmutuneI--)',
    '                    {',
    '                        if (this.dataList.items[cmutuneI] && !this.dataList.items[cmutuneI].disabled) { cmutuneScan = cmutuneI; break; }',
    '                    }',
    '                    if (cmutuneScan < 0)',
    '                    {',
    '                        var cmutuneTarget = -1;',
    '                        for (cmutuneI = this.dataList.itemCount-1; cmutuneI >= 0; cmutuneI--)',
    '                        {',
    '                            if (this.dataList.items[cmutuneI] && !this.dataList.items[cmutuneI].disabled) { cmutuneTarget = cmutuneI; break; }',
    '                        }',
    '                        if (cmutuneTarget >= 0 && cmutuneTarget !== lastFocussedIndex)',
    '                        {',
    '                            var cmutuneItem = this.dataList.items[cmutuneTarget];',
    "                            if (cmutuneItem.text1 == '' && this._displayWithoutText(cmutuneItem))",
    '                            {',
    '                                // cmu-tune: not loaded yet: ask for its data and stay until it arrives',
    "                                this._requestMore(cmutuneTarget, 'up');",
    '                            }',
    "                            else if (cmutunePress === 'up')",
    '                            {',
    '                                // cmu-tune: the press waits for the release; a hold keeps the end',
    "                                this._cmutuneWrapPending = 'up';",
    '                            }',
    '                            else',
    '                            {',
    '                                nextRealFocussedIndex = cmutuneTarget;',
    '                                this._scrollTo(cmutuneTarget + 1 - this.properties.visibleItems, 0);   // the item at the bottom of the screen',
    '                            }',
    '                        }',
    '                    }',
    '                }'];
  const want = [].concat(
    hold('Down'), rel('Down'),
    hold('Up'), rel('Up'),
    sig('Down'), knob('Down'),
    sig('Up'), knob('Up'),
    [{ del: [sl.find((l) => l.startsWith('List2Ctrl.prototype._showFocus = function'))],
       add: ['List2Ctrl.prototype._showFocus = function(item, allowOffscreen, simulationMode, abortMode, autoScroll)'] }],
    [{ del: [], add: downBlock }, { del: [], add: upBlock }]);
  const firstBad = got.findIndex((g, k) => JSON.stringify(g) !== JSON.stringify(want[k]));
  ok(firstBad < 0,
    'patched: exactly the known edits changed the file (' + got.length + ' hunks at stock line '
      + hunks(sl, pl).map((h) => sl.indexOf(h.del[0]) + 1).join(',') + ')'
      + (firstBad < 0 ? '' : '; first wrong hunk ' + firstBad + ' got '
        + JSON.stringify(got[firstBad]) + ' want ' + JSON.stringify(want[firstBad])));
}

process.exit(bad ? 1 : 0);
