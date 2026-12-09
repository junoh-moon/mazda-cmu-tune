// Offline check for patches/list2_wrap.py: run the real _showFocus and _handleMC* of the stock and
// patched List2Ctrl.js on a fake control (real dataList item shape, real scroll chain from _scrollTo
// down to _setTopListItem, DOM items like the control's own). The knob wraps: one more step down
// from the last item goes to the first enabled item, one more step up from the first goes to the
// last enabled one; the list jumps with it. Held tilt auto-scroll (_handleMCDown/Up(true), the way
// the stock interval calls them) never wraps; it stops at the end as stock does. Letter index and
// list reorder are stock. Touch scrolling is not touched by the patch and not tested here.
// The real-app sections drive the actual phone and USB app code of this firmware out of its rootfs
// (the third argument): the app's own request, reply, error, timeout and select callbacks run on
// the patched control, with only the framework around them faked. The requests the apps send are
// recorded together with the bound reply callback, so a test injects the reply the way
// appsdk/dbapi would and the rows the app itself builds are the ones the wrap has to load. The
// fake DB answers from the offset and limit the request itself carries and consumes each
// request's callback exactly once (review 4). A calls page whose request failed or timed out is
// never asked for again by the wrap: the wrap simply does not reach the end until the screen is
// entered again, and the list stays where the stock control leaves it (the retry the 3rd review
// asked for brought the late-reply double-count race back).
// Usage: node list2_wrap_test.js <stock List2Ctrl.js> <patched List2Ctrl.js> <firmware root>
'use strict';
const fs = require('fs');
const vm = require('vm');
const path = require('path');

const FUNCS = ['_showFocus', '_handleMCDown', '_handleMCUp', '_handleMCCW', '_handleMCCCW',
  '_getFocussedIndex', '_getRelativeFocussedIndex', '_realToRelativeIndex', '_relativeToRealIndex',
  '_scrollTo', '_performScroll', '_animateScroll', '_setTopListItem', '_getSnapPosition',
  '_scrollDownOne', '_scrollUpOne', '_getNearestEnabledItemByDirection', '_hideFocus', 'hasDataList',
  '_checkScrollable', '_scrollerAnimationEnd', '_displayWithoutText', 'handleControllerEvent',
  '_requestMore', '_needDataTimeoutCallback'];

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
// empty, a normal itemStyle); opts.emptyRows lists the calls rows (itemStyle 'empty', no text1);
// opts.uiaId/opts.tabsGroup set the app identity the wrap blocks branch on; opts.inLoading marks
// a page request already in flight; opts.noScrollDuringLoading is the stock default the apps
// set. _requestMore is the real stock code and its needDataCallback index is recorded in
// _dataRequests. handleControllerEvent and the stock scheduling around it are the real code; the
// methods it calls for effects the tests do not check are stubs on the control.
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
      requestSize: 20, needDataTimeout: 5000,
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
    _dataRequests: [],              // the indexes the real _requestMore asks data for, recorded
    _setLoading(show) { this._inLoading = show; },
    getEmptyRange() { return []; },
  };
  ctrl.properties.needDataCallback = function(index) { ctrl._dataRequests.push(index); };
  if (opts && opts.uiaId) ctrl.uiaId = opts.uiaId;
  if (opts && opts.tabsGroup) ctrl.properties.tabsButtonConfig = { tabsGroup: opts.tabsGroup };
  if (opts && opts.noScrollDuringLoading) ctrl.properties.scrollingDuringLoading = false;
  for (let i = 0; i < n; i++) {
    if (opts && opts.unloaded && opts.unloaded.indexOf(i) >= 0)
      ctrl.dataList.items.push({ disabled: false, text1: '', itemStyle: 'style01' });
    else if (opts && opts.emptyRows && opts.emptyRows.indexOf(i) >= 0)
      ctrl.dataList.items.push({ disabled: false, itemStyle: 'empty' });   // the calls rows: no text1
    else
      ctrl.dataList.items.push({ disabled: disabled.indexOf(i) >= 0, text1Id: 'item' + i });
    ctrl.items.push({ ref: i, domElt: element() });
  }
  for (const f of FUNCS) ctrl[f] = vm.runInContext('List2Ctrl.prototype.' + f, ctx);
  // the patch's calls-page helper (a file-end append): stock has none
  if (src.indexOf('List2Ctrl.prototype._cmutuneRequestCallPage = function') >= 0) {
    vm.runInContext(extract(src, '_cmutuneRequestCallPage'), ctx);
    ctrl._cmutuneRequestCallPage = vm.runInContext('List2Ctrl.prototype._cmutuneRequestCallPage', ctx);
  }
  // _maxScrollY as the stock set-up computes it: mask.offsetHeight - scroller.offsetHeight
  ctrl._maxScrollY = -Math.max(0, n - visibleItems) * ctrl.properties.itemHeight;
  ctrl._checkScrollable();
  if (focus != null) ctrl._showFocus(focus);
  if (opts && opts.inLoading) ctrl._inLoading = true;   // a page request already in flight
  ctrl._timers = timers;
  return ctrl;
}

const at = (c) => c._getFocussedIndex();

let bad = 0;
const ok = (c, m) => { console.log((c ? 'ok   ' : 'FAIL ') + m); if (!c) bad++; };
const stockPath = process.argv[2], patPath = process.argv[3], fwRoot = process.argv[4];
if (!fwRoot) { console.log('FAIL the firmware root (the stock rootfs with the app files) is required'); process.exit(1); }

// A control the way the app files see it: the real stock control code (setDataList, updateItems,
// _requestMore, _needDataTimeoutCallback, the public setLoading) runs out of the patched file with
// the patched calls-page append over it, and only the DOM/pool effects the app paths do not check
// are stubbed. dataList starts empty: the apps build it with their own replies. The stock
// topItem/focussedItem/inLoading getters and the topItem setter (a scroll) are the stock ones.
const FULL_FUNCS = FUNCS.concat(['setDataList', 'hasDataList', 'updateItems', 'setLoading', '_setLoading']);

function buildFull(path, opts, timers) {
  const src = fs.readFileSync(path, 'latin1');
  // the old calls-page append (the dropped retry, 8e76f0ba) also puts a _cmutuneSetLoading copy
  // of _setLoading on the prototype and wraps _setLoading over it: its wrapper needs the copy on
  // the rebuilt control, so copy it when the file has it. The new append defines none.
  const copies = FULL_FUNCS.concat(['_cmutuneRequestCallPage', '_cmutuneUpdateItems']);
  if (src.indexOf('List2Ctrl.prototype._cmutuneSetLoading') >= 0) copies.push('_cmutuneSetLoading');
  timers = timers || fakeTimers();
  const ctx = { log: { debug() {}, info() {}, warn() {}, error() {}, addSrcFile() {} },
    console: { assert() {}, warn() {}, error() {} },
    setTimeout: timers.setTimeout, clearTimeout: timers.clearTimeout,
    setInterval: timers.setInterval, clearInterval: timers.clearInterval };
  vm.createContext(ctx);
  vm.runInContext('function List2Ctrl() {}', ctx);
  vm.runInContext(FULL_FUNCS.map((f) => extract(src, f)).join('\n'), ctx);
  // the file-end append of the patch, over the stock _setLoading/updateItems it wraps
  const tail = src.indexOf('List2Ctrl.prototype._cmutuneRequestCallPage = function');
  if (tail < 0) throw new Error('patched file has no calls-page append');
  vm.runInContext(src.slice(tail), ctx);
  const ctrl = {
    m: { min: Math.min, max: Math.max, abs: Math.abs },
    _hasFocus: true, _inputMode: 'controller', _reorderTouchElt: null, _inLoading: false,
    _reorderCurrentIndex: -1, _inListReorder: false, _inLetterIndexMulticontroller: false,
    _inSecondaryMulticontroller: false, _currentSecondaryMulticontrollerItem: -1,
    _showFocusAnimation: false, _lastItemWithFocus: 0, _prevTopItem: 0, _scrollNature: '',
    _inScroll: false, _VENDOR: 'webkit', scrollerAnimationEndCallback: null,
    _topItem: 0, _isScrollable: false, _inDrag: false, _lastControllerEvent: '',
    _itemsWithNoText: ['style28'], _hasFill: false, _needDataTimeoutId: null,
    _secondaryRequestCount: 0, _appIsAtSpeed: false, _loadingData: {},
    _EVENTS: { DATALIST_CHANGE: 'dataListChange' },
    properties: { itemHeight: 79, visibleItems: opts.visibleItems, itemsBefore: 5, itemsAfter: 9,
      requestSize: opts.requestSize, needDataTimeout: 3000,
      loadingOverlayEnabled: false, showLoadingOverlayTimeout: 0, hideLoadingOverlayTimeout: 0,
      scrollingDuringLoading: false, enableSecondaryItemRequest: true, secondaryRequestLimit: 5,
      protectDataList: false, focussedItem: 0, scrollTo: -1, tabsButtonConfig: {},
      autoscrollTier1Timeout: 1500, autoscrollTier1Interval: 300 },
    dataList: null,
    mask: { get offsetHeight() { return ctrl.properties.visibleItems * ctrl.properties.itemHeight; } },
    scroller: { offsetTop: 0, style: {}, addEventListener() {}, removeEventListener() {},
      get offsetHeight() {
        return ((ctrl.dataList && ctrl.dataList.itemCount) || 0) * ctrl.properties.itemHeight; } },
    items: [],
    _maxScrollY: -Math.max(0, opts.items - opts.visibleItems) * opts.itemHeight || 0,
    _getDOMItem(i) { return this.items[i] ? this.items[i].domElt : null; },
    // the DOM/pool effects: the fill marks _hasFill (the rows are rendered) and the scrollable
    // check the real _fill/_updateDisplay end with; the empty-DOM check finds nothing (so no
    // secondary request), letter index and reorder are not exercised here
    _fill(first, last) { this._hasFill = true; this._checkScrollable(); },
    _updateDisplay(first, last) { this._checkScrollable(); },
    _updateRange() {},
    setTitle() {},
    _prepareItems() {}, _localizeItems() {}, _updateModifiedTimestamps() {},
    _getEmptyDOMElement() { return null; },
    _canGainFocus(i) { return i; }, _manageFocus() {},
    _listEvent() {}, _setScrollerHeight() {}, _emptyScroller() {},
    _scrollIndicatorReset() {}, _scrollIndicatorBuild() {}, setLineNumbers() {},
    getEmptyRange() { return []; }, _updateScrollIndicator() {}, _setLetterIndexPosition() {},
    _itemRemoveHit() {}, _indexRemoveHit() {}, _beep() {}, _scheduleLetterIndexSelect() {},
    _scrollDownPage() {}, _scrollUpPage() {}, _reorderItemDown() {}, _reorderItemUp() {},
    _showFocusLetterIndex() {}, _getFocussedLetterIndex() { return 0; },
    _dataRequests: [],
  };
  for (let i = 0; i < opts.items; i++) ctrl.items.push({ ref: i, domElt: element() });
  for (const f of copies) {
    ctrl[f] = vm.runInContext('List2Ctrl.prototype.' + f, ctx);
  }
  Object.defineProperty(ctrl, 'topItem', { get() { return ctrl._topItem; }, set(v) { ctrl._scrollTo(v, 0); } });
  Object.defineProperty(ctrl, 'focussedItem', { get() { return ctrl._getFocussedIndex(); }, set(v) { ctrl._manageFocus(v); } });
  Object.defineProperty(ctrl, 'inLoading', { get() { return ctrl._inLoading; } });
  if (opts.uiaId) ctrl.uiaId = opts.uiaId;
  if (opts.tabsGroup) ctrl.properties.tabsButtonConfig = { tabsGroup: opts.tabsGroup };
  ctrl._timers = timers;
  return ctrl;
}

// The app the way the framework sees it: the whole real app file of this firmware runs in a context
// with only the framework around it faked. The requests it sends are recorded together with the
// bound reply callback, so the test injects the reply the way appsdk/dbapi would.
function loadApp(root, rel, ctor, uiaId, rec, timers) {
  const src = fs.readFileSync(path.join(root, 'jci/gui/apps', rel), 'latin1');
  const ctx = { log: { debug() {}, info() {}, warn() {}, error() {}, addSrcFile() {} },
    utility: { formatTime() { return '12:00'; }, formatDate() { return '12/09'; }, loadScript() {} },
    framework: { debugMode: false, registerAppLoaded() {},
      sendEventToMmui(uiaId, evt, params, fromVui) { rec.events.push({ evt: evt, params: params, fromVui: fromVui }); },
      sendRequestToDbapi(uiaId, cb, bus, req, params) { rec.reqs.push({ bus: bus, req: req, params: params, cb: cb }); },
      sendRequestToAppsdk(uiaId, cb, bus, req, params) { rec.reqs.push({ bus: bus, req: req, params: params, cb: cb }); } },
    baseApp: { init(app, id) { app.uiaId = id; } },
    setTimeout: timers.setTimeout, clearTimeout: timers.clearTimeout,
    setInterval: timers.setInterval, clearInterval: timers.clearInterval };
  vm.createContext(ctx);
  vm.runInContext(src, ctx, { filename: rel });
  const app = new ctx[ctor](uiaId);
  app.appInit();
  return app;
}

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
  ok(p._dataRequests.length === 1 && p._dataRequests[0] === 0,
    'patched: the unloaded wrap target below asked for its data');
  p.dataList.items[0].text1 = 'Contact 0';           // the data arrived
  p._handleMCCW();
  ok(at(p) === 0 && p._topItem === 0, 'patched: the next step down wraps to the filled row');
  const u = build(patPath, 20, 6, [], 0, { unloaded: [19] });
  u._handleMCCCW();                                  // rotate ccw: the wrap target 19 is unloaded
  ok(at(u) === 0 && u._topItem === 0, 'patched: an unloaded wrap target above is not entered yet');
  ok(u._dataRequests.length === 1 && u._dataRequests[0] === 19,
    'patched: the unloaded wrap target above asked for its data with the unadjusted index (finding 6)');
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

// 3d. the USB song lists along the real app code (uiaId 'usbaudio'): the wrap up into the
//     not-yet-loaded last row asks for it with the plain index ('middle'), and the app's own -1
//     (_requestMoreDataCallback) turns that into BrowseContext offset row-1: 98 for the last song
//     row of FolderAllSongs, 99 for FolderSongs where the app keeps an 'All songs' row on top
//     (its last row is 100). The app's real reply callback fills the rows out of the range the
//     request really carried, the next step selects the last row, and its click sends the real
//     PlaySongIndex payload for song 99 (review4: both screens).
// Every fake DB answer comes from the request the app really sent (its own offset, limit and
// count against the list total), and every request's callback is consumed exactly once (review4,
// the regression scope of the reply helpers: the old helpers replayed a chosen offset into the
// newest callback, so a request that had already been answered could be answered again).
const once = (req) => {
  if (req.done) throw new Error('this request was already answered');
  req.done = true;
  return req;
};
const answerBrowse = (req, total, itemType) => {
  once(req);
  const bc = req.params.browseContext, count = Math.min(bc.count, total - bc.offset);
  req.cb({ msgType: 'methodResponse', params: { browseContextReply: { result: 0, totalCount: total,
    itemList: Array.from({ length: count }, (x, i) => ({ itemName: 'Song ' + (bc.offset + i), itemId: bc.offset + i,
      itemType: itemType })) } } });
};
{
  for (const [name, path, target, topItem] of [
    ['FolderAllSongs', 'FolderAllSongs', 99, 95],
    ['FolderSongs', 'FolderSongs', 100, 96] ]) {
  const rec = { events: [], reqs: [] };
  const timers = fakeTimers();
  const ctrl = buildFull(patPath, { items: target + 1, visibleItems: 5, requestSize: 20, uiaId: 'usbaudio' }, timers);
  const app = loadApp(fwRoot, 'usbaudio/js/usbaudioApp.js', 'usbaudioApp', 'usbaudio', rec, timers);
  app._currentContext = { ctxtId: 'Folders', params: { payload: { folderId: 1, folderName: '/', path: path } } };
  app._currentContextTemplate = { list2Ctrl: ctrl };
  ctrl.properties.needDataCallback = (index) => { ctrl._dataRequests.push(index); app._requestMoreDataCallback(index); };
  // the ready path places the configured focus (properties.focussedItem 0) before the first reply
  ctrl.items[0].domElt.classList.add('focus');
  app._FoldersContextReady();                        // the real ready path: BrowseContext offset 0
  ok(rec.reqs.length >= 1 && rec.reqs[0].req === 'BrowseContext' && rec.reqs[0].params.browseContext.offset === 0,
    name + ': the Folders ready path asks BrowseContext for offset 0');
  answerBrowse(rec.reqs[0], 100, app._itemType.USBMS_ItemType_PlayableFile);
  ok(ctrl.dataList && ctrl.dataList.itemCount === target + 1
     && (name === 'FolderSongs' ? ctrl.dataList.items[0].text1Id === 'AllSongs' : true)
     && ctrl.dataList.items[name === 'FolderSongs' ? 1 : 0].text1 === 'Song 0'
     && ctrl.dataList.items[name === 'FolderSongs' ? 21 : 20].itemStyle === 'empty',
    name + ': the reply fills the first 20 song rows through _populateList, the rest stays empty');
  ctrl._handleMCCCW();                               // rotate ccw at row 0: the wrap target row is empty
  ok(at(ctrl) === 0 && ctrl._inLoading, name + ': the wrap up into the last row stays on row 0 and loads');
  const browse = rec.reqs.filter((r) => r.req === 'BrowseContext').pop();
  ok(browse.params.browseContext.offset === target - 1 && browse.params.browseContext.count === 20,
    name + ': the wrap asked BrowseContext offset ' + (target - 1) + ' (the app\'s index-1 of the \'middle\' ' + target + ')');
  answerBrowse(browse, 100, app._itemType.USBMS_ItemType_PlayableFile);
  ok(ctrl.dataList.items[target].text1 === 'Song 99' && ctrl.dataList.items[target].appData.id === 99
     && !ctrl._inLoading, name + ': the app\'s real reply callback filled the last row ' + target + ' with song 99');
  ctrl._handleMCCCW();
  ok(at(ctrl) === target && ctrl._topItem === topItem, name + ': the next step up selects the last row ' + target);
  app._listItemClickCallback(ctrl, ctrl.dataList.items[target].appData, { itemIndex: target });
  const play = rec.events.pop();
  ok(play.evt === 'PlaySongIndex' && play.params.payload.objectId === 99,
    name + ': clicking row ' + target + ' sends PlaySongIndex objectId 99');
  }
}

// 3e. finding 8: a tilt press while a page is loading must not leave a press mark behind; the
//     first rotation after the reply wraps into the filled target.
{
  const c = build(patPath, 20, 6, [], 19, { unloaded: [0], noScrollDuringLoading: true });
  c._handleMCCW();                                   // the wrap asks for the target, loading begins
  ok(c._dataRequests.join(',') === '0' && c._inLoading, 'patched: the wrap target page is in flight');
  c.handleControllerEvent('downStart');              // a quick tilt down while it loads
  c.handleControllerEvent('down');
  ok(at(c) === 19 && c._dataRequests.length === 1,
    'patched: the tilt press during loading neither moves nor asks again');
  c._inLoading = false;                              // the reply arrived
  c.dataList.items[0].text1 = 'Contact 0';
  c._handleMCCW();
  ok(at(c) === 0 && c._topItem === 0,
    'patched: the first rotation after the reply wraps into the filled row');
  c._handleMCCW();
  ok(at(c) === 1, 'patched: the next rotation moves on from the filled row');
}

// 3f. the phone calls tabs along the real app code (uiaId 'phone', tabsGroup 'phone'): the wrap
//     up into the empty rows asks for the first unloaded page (the calls app fills from an
//     accumulated count, so a lone reply for the target row would leave every row before it
//     empty), one page per reply, driven from the patched updateItems, until the target row is
//     loaded; the click then calls the number the app's own reply carried.
function phoneCallsSetup(tab) {
  const rec = { events: [], reqs: [] };
  const timers = fakeTimers();
  const ctrl = buildFull(patPath, { items: 50, visibleItems: 5, requestSize: 6, uiaId: 'phone', tabsGroup: 'phone' }, timers);
  const app = loadApp(fwRoot, 'phone/js/phoneApp.js', 'phoneApp', 'phone', rec, timers);
  app._currentContext = { ctxtId: 'RecentCalls', params: { payload: {} } };
  app._currentContextTemplate = { list2Ctrl: ctrl };
  app._callHistoryDbOpenStatus = true;               // the DB is open: the real state after the open reply
  app._cachedRecentTab = tab;
  ctrl.properties.needDataCallback = (index) => { ctrl._dataRequests.push(index); app._RecentCallsNeedDataCallback(index); };
  // the ready path places the configured focus (properties.focussedItem 0) before the first reply
  ctrl.items[0].domElt.classList.add('focus');
  return { rec: rec, timers: timers, ctrl: ctrl, app: app };
}
const callRec = (i, category) => ({ id: i, displayName: 'Caller ' + i, number: '5550000' + i, category: category, timestamp: 0 });
// the call-history answer to the request the app really sent (its own offset, limit and the
// records' category), against the list total
const answerCalls = (req, total, category) => {
  once(req);
  const p = req.params, count = Math.min(p.limit, total - p.offset);
  req.cb({ msgContent: { params: { eCode: 0, count: count, totalCount: total, offset: p.offset,
    callHistories: Array.from({ length: count }, (x, k) => callRec(p.offset + k, category)) } } });
};
const callReqs = (rec) => rec.reqs.filter((r) => r.req === 'GetCallHistory');
// the contacts answer to the request the app really sent (its own offset and limit)
const answerContacts = (req, total) => {
  once(req);
  const p = req.params, count = Math.min(p.limit, total - p.offset);
  req.cb({ msgContent: { params: { eCode: 0, count: count, totalCount: total, offset: p.offset,
    contacts: Array.from({ length: count }, (x, i) => ({ displayName: 'Contact ' + (p.offset + i),
      contactId: p.offset + i, ctoPath: null })) } } });
};

{
  const s = phoneCallsSetup(1);
  s.app._RecentCallsNeedDataCallback(0);             // the real initial request
  ok(callReqs(s.rec).length === 1 && s.rec.reqs[0].params.offset === 0 && s.rec.reqs[0].params.limit === 10
     && s.rec.reqs[0].params.category === 'LastAll',
    'phone calls: the need-data callback asks GetCallHistory offset 0, limit 10');
  answerCalls(s.rec.reqs[0], 50, 'Received');
  ok(s.ctrl.dataList.itemCount === 50 && s.ctrl.dataList.items[9].text1 === 'Caller 9'
     && s.ctrl.dataList.items[10].itemStyle === 'empty',
    'phone calls: the first reply fills rows 0..9, the control pads 10..49 empty');
  s.ctrl._handleMCCCW();                             // rotate ccw at row 0: the target 49 is empty
  ok(at(s.ctrl) === 0 && s.ctrl._inLoading && s.ctrl._dataRequests.join(',') === '10',
    'phone calls: the wrap asks for the first unloaded page (10), not for the target row');
  ok(callReqs(s.rec).length === 2 && callReqs(s.rec)[1].params.offset === 10 && callReqs(s.rec)[1].params.limit === 10,
    'phone calls: the page request really went out for offset 10, limit 10');
  answerCalls(callReqs(s.rec)[1], 50, 'Received');
  ok(s.ctrl._dataRequests.join(',') === '10,20',
    'phone calls: the reply drives the next page (20) through the patched updateItems');
  answerCalls(callReqs(s.rec)[2], 50, 'Received');
  answerCalls(callReqs(s.rec)[3], 50, 'Received');
  answerCalls(callReqs(s.rec)[4], 50, 'Received');
  ok(s.ctrl._dataRequests.join(',') === '10,20,30,40' && s.ctrl.dataList.items[49].text1 === 'Caller 49',
    'phone calls: pages 20,30,40 follow one per reply and the target row 49 is filled');
  s.ctrl._handleMCCCW();
  ok(at(s.ctrl) === 49 && s.ctrl._topItem === 45,
    'phone calls: the next step up wraps into the filled target row');
  s.app._listItemClickCallback(s.ctrl, s.ctrl.dataList.items[49].appData, { itemIndex: 49 });
  const ev = s.rec.events.pop();
  ok(ev.evt === 'CallRecent' && ev.params.payload.phoneNumber === '555000049',
    'phone calls: clicking row 49 calls the number the real reply carried');
}

// 3g. review 4: a page request that fails (the app's error reply clears the loading) is not
//     asked for again by the wrap: more rotations send no further request, raise no exception
//     and leave the focus where the stock control keeps it, with no row filled wrongly. The
//     wrap reaches the end only when the screen is entered again.
{
  const s = phoneCallsSetup(1);
  s.app._RecentCallsNeedDataCallback(0);
  answerCalls(s.rec.reqs[0], 50, 'Received');
  s.ctrl._handleMCCCW();                             // the wrap asks page 10
  ok(callReqs(s.rec).length === 2 && callReqs(s.rec)[1].params.offset === 10,
    'phone calls: the wrap asked page 10');
  once(callReqs(s.rec)[1]).cb({ msgContent: { params: { eCode: 1 } } });   // the DB error reply
  ok(!s.ctrl._inLoading, 'phone calls: the error reply ended the loading');
  s.ctrl._handleMCCCW();                             // more rotations after the failure
  s.ctrl._handleMCCCW();
  ok(callReqs(s.rec).length === 2,
    'phone calls: after the error the wrap sends no further request on more rotations');
  ok(at(s.ctrl) === 0 && s.ctrl._topItem === 0,
    'phone calls: after the error the focus stays where the stock control leaves it');
  ok(s.ctrl.dataList.items[49].itemStyle === 'empty' && !s.ctrl.dataList.items[49].text1,
    'phone calls: after the error no row was filled wrongly');
}

// 3h. review 4: a page request that times out (the stock need-data timeout clears the loading,
//     the reply never comes) sends no further request on more rotations either.
{
  const s = phoneCallsSetup(1);
  s.app._RecentCallsNeedDataCallback(0);
  answerCalls(s.rec.reqs[0], 50, 'Received');
  s.ctrl._handleMCCCW();                             // the wrap asks page 10 and schedules the stock timeout
  const timeout = s.timers.pending.filter((t) => !t.cleared && !t.interval && t.ms === 3000);
  ok(timeout.length === 1, 'phone calls: the page request scheduled the stock need-data timeout');
  timeout[0].fn();                                   // the reply never comes: the timeout clears the loading
  ok(!s.ctrl._inLoading, 'phone calls: the timeout ended the loading');
  s.ctrl._handleMCCCW();                             // more rotations after the timeout
  s.ctrl._handleMCCCW();
  ok(callReqs(s.rec).length === 2,
    'phone calls: after the timeout the wrap sends no further request on more rotations');
  ok(at(s.ctrl) === 0 && s.ctrl.dataList.items[49].itemStyle === 'empty',
    'phone calls: after the timeout the focus and the unloaded list stay as the stock control left them');
}

// 3i. the missed-calls tab along the real app code: the pages go through the tab-2 request and
//     its own accumulator, and the wrap lands on the filled row.
{
  const s = phoneCallsSetup(2);
  s.app._RecentCallsNeedDataCallback(0);
  ok(s.rec.reqs[0].params.category === 'Missed', 'phone missed: the tab-2 need-data callback asks Missed');
  answerCalls(s.rec.reqs[0], 50, 'Missed');
  ok(s.ctrl.dataList.itemCount === 50 && s.ctrl.dataList.items[9].text1 === 'Caller 9',
    'phone missed: the missed callback filled rows 0..9');
  s.ctrl._handleMCCCW();
  ok(callReqs(s.rec).length === 2 && callReqs(s.rec)[1].params.offset === 10,
    'phone missed: the wrap asked page 10');
  answerCalls(callReqs(s.rec)[1], 50, 'Missed');
  answerCalls(callReqs(s.rec)[2], 50, 'Missed');
  answerCalls(callReqs(s.rec)[3], 50, 'Missed');
  answerCalls(callReqs(s.rec)[4], 50, 'Missed');
  ok(s.ctrl._dataRequests.join(',') === '10,20,30,40' && s.ctrl.dataList.items[49].text1 === 'Caller 49',
    'phone missed: the pages follow one per reply through the missed callback');
  s.ctrl._handleMCCCW();
  ok(at(s.ctrl) === 49, 'phone missed: the wrap lands on the filled row 49');
}

// 3j. the phone contacts list along the real app code (uiaId 'phone', no tabsGroup): the wrap
//     target is a placeholder row of the app's own first reply (style01, no text), not an 'empty'
//     one, so the wrap asks for it with the stock 'up' direction and the control's requestSize 6:
//     max(99-6+1, 0) = 94; the app fills rows 94..99 from its own reply and the landing page shows
//     real names.
{
  const rec = { events: [], reqs: [] };
  const timers = fakeTimers();
  const ctrl = buildFull(patPath, { items: 100, visibleItems: 5, requestSize: 6, uiaId: 'phone' }, timers);
  const app = loadApp(fwRoot, 'phone/js/phoneApp.js', 'phoneApp', 'phone', rec, timers);
  app._currentContext = { ctxtId: 'ChoosePhoneContact', params: { payload: {} } };
  app._currentContextTemplate = { list2Ctrl: ctrl };
  app._contactsDbOpenStatus = true;                  // the DB is open: the real state after the open reply
  app._DbResponse = true;
  ctrl.properties.needDataCallback = (index) => { ctrl._dataRequests.push(index); app._choosePhoneContactsNeedDataCallback(index); };
  // the ready path places the configured focus (properties.focussedItem 0) before the first reply
  ctrl.items[0].domElt.classList.add('focus');
  app._choosePhoneContactsNeedDataCallback(0);
  ok(rec.reqs.length === 1 && rec.reqs[0].req === 'GetContacts' && rec.reqs[0].params.offset === 0
     && rec.reqs[0].params.limit === 20,
    'contacts: the need-data callback asks GetContacts offset 0, limit 20');
  answerContacts(rec.reqs[0], 100);
  ok(ctrl.dataList.itemCount === 100 && ctrl.dataList.items[19].text1 === 'Contact 19'
     && ctrl.dataList.items[20].text1 === '' && ctrl.dataList.items[20].itemStyle === 'style01',
    'contacts: the first reply fills 0..19 and leaves the app\'s own placeholders 20..99');
  ctrl._handleMCCCW();                               // rotate ccw at row 0: the target 99 is a placeholder
  ok(at(ctrl) === 0 && ctrl._inLoading && ctrl._dataRequests.join(',') === '94',
    'contacts: the wrap asked offset 94 (\'up\' with requestSize 6), not the plain 99');
  ok(rec.reqs[1].params.offset === 94 && rec.reqs[1].params.limit === 20,
    'contacts: GetContacts went out for offset 94');
  answerContacts(rec.reqs[1], 100);
  ok(ctrl.dataList.items[94].text1 === 'Contact 94'
     && ctrl.dataList.items[95].text1 === 'Contact 95' && ctrl.dataList.items[96].text1 === 'Contact 96'
     && ctrl.dataList.items[97].text1 === 'Contact 97' && ctrl.dataList.items[98].text1 === 'Contact 98'
     && ctrl.dataList.items[99].text1 === 'Contact 99',
    'contacts: the reply filled rows 94..99 and the five landing rows 95..99 carry the real names');
  ctrl._handleMCCCW();
  ok(at(ctrl) === 99 && ctrl._topItem === 95, 'contacts: the next step up lands on the filled row 99');
  app._listItemClickCallback(ctrl, ctrl.dataList.items[99].appData, { itemIndex: 99 });
  const sel = rec.reqs.pop();
  ok(sel.req === 'GetContactDetails' && sel.params.contactId === 99,
    'contacts: clicking row 99 asks the details of the selected contact');
}

// 3k. review 5: a pending calls chain does not survive a list replacement. After a page 20 that
//     times out (the stock need-data timeout) or fails (the app's DB error reply), the stock
//     DbGreyOut refresh of the same tab resets the app's lists and its fresh page-0 reply
//     replaces the control's dataList (a new object, rows 0..9 again). The chain the wrap
//     started on the old list ends with it: no page request follows without a new rotation, the
//     late reply of the timed-out page raises no exception and the chain it was already bound to
//     stays ended, and a new rotation starts a fresh chain that fills the target row again.
//     (Which list a late reply fills is the stock callback's own runtime choice - review 5
//     finding 2, the same race stock touch scrolling has - so the tests put no per-request guard
//     on it.)
const pendingCall = (rec, offset) =>
  callReqs(rec).filter((r) => !r.done && r.params.offset === offset).pop();
const refreshScenario = (tab, fail) => {
  const label = (tab === 1 ? 'phone calls' : 'phone missed') + ' + ' + fail + ' refresh';
  const category = tab === 1 ? 'Received' : 'Missed';
  const s = phoneCallsSetup(tab);
  s.app._RecentCallsNeedDataCallback(0);
  answerCalls(s.rec.reqs[0], 50, category);          // page 0: rows 0..9 filled
  s.ctrl._handleMCCCW();                             // the wrap asks page 10
  answerCalls(pendingCall(s.rec, 10), 50, category); // the chain asks page 20
  ok(callReqs(s.rec).length === 3 && callReqs(s.rec)[2].params.offset === 20,
    label + ': the chain asked page 20');
  if (fail === 'timeout')
  {
    const t = s.timers.pending.filter((x) => !x.cleared && !x.interval && x.ms === 3000);
    ok(t.length === 1, label + ': page 20 scheduled the stock need-data timeout');
    t[0].fn();                                       // page 20 never answers
  }
  else
  {
    once(callReqs(s.rec)[2]).cb({ msgContent: { params: { eCode: 1 } } });   // the DB error reply
  }
  ok(!s.ctrl._inLoading, label + ': the failed page 20 ended the loading');
  const oldList = s.ctrl.dataList;
  s.app._DbGreyOutMsgHandler({ params: { payload: { ContactsDb: true, CallHistoryDb: false } } });
  const n = callReqs(s.rec).length;
  ok(n === 4 && callReqs(s.rec)[3].params.offset === 0,
    label + ': the stock refresh asked page 0 again');
  answerCalls(pendingCall(s.rec, 0), 50, category);  // the fresh page 0: a new dataList
  ok(s.ctrl.dataList !== oldList && s.ctrl.dataList.items[9].text1 === 'Caller 9'
     && s.ctrl.dataList.items[49].itemStyle === 'empty',
    label + ': the refresh rebuilt the list (a new dataList, rows 0..9 again, 49 empty)');
  ok(s.ctrl._cmutuneCallPage === null && callReqs(s.rec).length === n,
    label + ': the replacement ended the pending chain - no page request without a new rotation');
  const beforeRot = callReqs(s.rec).length;
  s.ctrl._handleMCCCW();                             // a new rotation after the refresh
  ok(callReqs(s.rec).length === beforeRot + 1 && pendingCall(s.rec, 10),
    label + ': a new rotation after the refresh starts a fresh chain (asks page 10 again)');
  answerCalls(pendingCall(s.rec, 10), 50, category); // the fresh chain's page 10
  ok(s.ctrl.dataList.items[19].text1 === 'Caller 19',
    label + ': the fresh chain filled rows 10..19 again');
  if (fail === 'timeout')
  {
    let threw = null;                                // the late reply of the timed-out page 20
    try { answerCalls(callReqs(s.rec)[2], 50, category); } catch (e) { threw = e; }
    ok(threw === null, label + ': the late reply of the timed-out page raised no exception');
    ok(s.ctrl.dataList.items[29].text1 === 'Caller 29' && pendingCall(s.rec, 30),
      label + ': the late reply filled rows 20..29 and the fresh chain went on to page 30');
  }
  else
  {
    answerCalls(pendingCall(s.rec, 20), 50, category);
  }
  answerCalls(pendingCall(s.rec, 30), 50, category);
  answerCalls(pendingCall(s.rec, 40), 50, category);
  ok(s.ctrl.dataList.items[49].text1 === 'Caller 49',
    label + ': the fresh chain filled the target row 49 again');
  s.ctrl._handleMCCCW();
  ok(at(s.ctrl) === 49 && s.ctrl._topItem === 45,
    label + ': a rotation after the fresh chain lands on row 49');
};
for (const tab of [1, 2]) for (const fail of ['timeout', 'dberror']) refreshScenario(tab, fail);

// 4. disabled targets (patched): the wrap lands on the first/last enabled item, never on a
//    disabled one; if every item is disabled nothing moves. The arrival leaves one row of
//    screen travel free past the arrival (finding 7), so reversing the direction does not
//    spend its first step on scrolling.
{
  const a = build(patPath, 20, 6, [0], 19);
  a._handleMCCW();
  ok(at(a) === 1 && a._topItem === 0, 'patched: wrap down lands on the first enabled item (1), the screen at the top');
  a._handleMCCCW();
  ok(at(a) === 19 && a._topItem === 14, 'patched: the first rotate up after that wrap goes back to the last');
  const b = build(patPath, 20, 6, [0, 1, 2, 3, 4, 5], 19);
  b._handleMCCW();
  ok(at(b) === 6 && b._topItem === 5, 'patched: wrap down skips the whole disabled head');
  const c = build(patPath, 20, 6, [19], 0);
  c._handleMCCCW();
  ok(at(c) === 18 && c._topItem === 14, 'patched: wrap up lands on the last enabled item (18) one row short of the end');
  c._handleMCCW();
  ok(at(c) === 0 && c._topItem === 0, 'patched: the first rotate down after that wrap goes back to the first');
  const d = build(patPath, 20, 6, Array.from({ length: 20 }, (x, i) => i), 19);
  d._handleMCCW();
  ok(at(d) === 19 && d._topItem === 14, 'patched: wrap down with every item disabled: nothing moves');
  const e = build(patPath, 20, 6, Array.from({ length: 20 }, (x, i) => i), 0);
  e._handleMCCCW();
  ok(at(e) === 0 && e._topItem === 0, 'patched: wrap up with every item disabled: nothing moves');
  // the stock iAP menu: 8 items, item 7 (Apple Music Radio) disabled, 5 visible
  const r = build(patPath, 8, 5, [7], 0);
  r._handleMCCCW();
  ok(at(r) === 6 && r._topItem === 3, 'patched: wrap up to 6 leaves the screen one row short of the end');
  r._handleMCCW();
  ok(at(r) === 0 && r._topItem === 0, 'patched: the first rotate down after the wrap goes back to 0');
  r._handleMCCW();
  ok(at(r) === 1 && r._topItem === 0, 'patched: the next rotate down moves on to 1 (no step eaten)');
}

// 5. the wiring: only the known edits exist in the patched file.
{
  const stock = fs.readFileSync(stockPath, 'latin1'), pat = fs.readFileSync(patPath, 'latin1');
  const count = (t, s) => t.split(s).length - 1;
  ok(count(pat, "this._showFocus('down', undefined, undefined, undefined, autoScroll, (true === autoScroll) ? null : 'down')") === 2
     && count(pat, "this._showFocus('up', undefined, undefined, undefined, autoScroll, (true === autoScroll) ? null : 'up')") === 2,
    'patched: the four tilt _showFocus calls pass the flag and the press mark');
  ok(count(stock, 'this._cmutunePress') === 0 && count(pat, 'this._cmutunePress') === 0,
    'no wrap press field anywhere: the press mark travels as a call argument');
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
  const head = 'List2Ctrl.prototype._showFocus = function(item, allowOffscreen, simulationMode, abortMode, autoScroll, pressMark)';
  ok(pat.indexOf(head) >= 0, 'patched: _showFocus takes the auto-scroll flag and the press mark');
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
      add: ["                    this._showFocus('" + dir.toLowerCase() + "', undefined, undefined, undefined, autoScroll, (true === autoScroll) ? null : '" + dir.toLowerCase() + "');"] },
    { del: ["                    this._showFocus('" + dir.toLowerCase() + "');"],
      add: ["                    this._showFocus('" + dir.toLowerCase() + "', undefined, undefined, undefined, autoScroll, (true === autoScroll) ? null : '" + dir.toLowerCase() + "');"] },
  ];
  const downBlock = [
    '                // cmu-tune: nothing enabled below -> the knob wraps to the first enabled item (G3-2)',
    '                if (true !== autoScroll && this.dataList.itemCount > 1)',
    '                {',
    '                    var cmutunePress = pressMark;',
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
    "                            if (cmutuneItem.itemStyle === 'empty' || (cmutuneItem.text1 == '' && this._displayWithoutText(cmutuneItem)))",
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
    '                                this._scrollTo(this.m.max(cmutuneTarget - 1, 0), 0);   // the item at the top of the screen',
    '                            }',
    '                        }',
    '                    }',
    '                }'];
  const upBlock = [
    '                // cmu-tune: nothing enabled above -> the knob wraps to the last enabled item (G3-2)',
    '                if (true !== autoScroll && this.dataList.itemCount > 1)',
    '                {',
    '                    var cmutunePress = pressMark;',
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
    "                            if (cmutuneItem.itemStyle === 'empty' || (cmutuneItem.text1 == '' && this._displayWithoutText(cmutuneItem)))",
    '                            {',
    "                                if (this.uiaId === 'phone' && this.properties.tabsButtonConfig.tabsGroup === 'phone' && cmutuneItem.itemStyle === 'empty')",
    '                                {',
    '                                    // cmu-tune: the calls pages start at the first unloaded row, on this list',
    '                                    this._cmutuneCallPage = cmutuneTarget;',
    '                                    this._cmutuneCallPageList = this.dataList;',
    '                                    this._cmutuneRequestCallPage();',
    '                                }',
    '                                else',
    '                                {',
    '                                    // cmu-tune: not loaded yet: ask for its data and stay until it',
    '                                    // arrives. The phone app fills its lists from the requested',
    "                                    // offset on, so the page before the target row is asked for",
    "                                    // too ('up'); the other apps adjust the row themselves and",
    "                                    // keep the plain index ('middle')",
    "                                    if (this.uiaId === 'phone')",
    '                                    {',
    "                                        this._requestMore(cmutuneTarget, 'up');",
    '                                    }',
    '                                    else',
    '                                    {',
    "                                        this._requestMore(cmutuneTarget, 'middle');",
    '                                    }',
    '                                }',
    '                            }',
    "                            else if (cmutunePress === 'up')",
    '                            {',
    '                                // cmu-tune: the press waits for the release; a hold keeps the end',
    "                                this._cmutuneWrapPending = 'up';",
    '                            }',
    '                            else',
    '                            {',
    '                                nextRealFocussedIndex = cmutuneTarget;',
    '                                this._scrollTo(this.m.min(cmutuneTarget + 1, this.dataList.itemCount - 1) + 1 - this.properties.visibleItems, 0);   // the item at the bottom of the screen',
    '                            }',
    '                        }',
    '                    }',
    '                }'];
  const callsPage = [
    'List2Ctrl.prototype._cmutuneRequestCallPage = function()',
    '{',
    '    // cmu-tune: the calls app fills from an accumulated count, so the pages are asked for from',
    '    // the first unloaded row on, one per reply, until the wrap target itself is loaded. The',
    '    // chain belongs to the dataList it started on: when the app replaces the list (the stock',
    '    // DbGreyOut refresh), the chain ends here - no further page request without a new rotation.',
    '    var target = this._cmutuneCallPage;',
    "    if (typeof target !== 'number') { return; }",
    '    if (this.dataList !== this._cmutuneCallPageList)',
    '    {',
    '        this._cmutuneCallPage = null;',
    '        this._cmutuneCallPageLast = null;',
    '        return;',
    '    }',
    '    var items = this.dataList.items;',
    "    if (!items[target] || items[target].itemStyle !== 'empty')",
    '    {',
    '        this._cmutuneCallPage = null;',
    '        this._cmutuneCallPageLast = null;',
    '        return;',
    '    }',
    '    for (var cmutuneI = 0; cmutuneI <= target; cmutuneI++)',
    '    {',
    "        if (items[cmutuneI].itemStyle === 'empty')",
    '        {',
    '            if (!this._inLoading && this._cmutuneCallPageLast !== cmutuneI)',
    '            {',
    '                this._cmutuneCallPageLast = cmutuneI;',
    "                this._requestMore(cmutuneI, 'middle');",
    '            }',
    '            return;',
    '        }',
    '    }',
    '};',
    'List2Ctrl.prototype._cmutuneUpdateItems = List2Ctrl.prototype.updateItems;',
    'List2Ctrl.prototype.updateItems = function(first, last)',
    '{',
    '    this._cmutuneUpdateItems(first, last);',
    '    this._cmutuneRequestCallPage();',
    '};'];
  const want = [].concat(
    hold('Down'), rel('Down'),
    hold('Up'), rel('Up'),
    sig('Down'), knob('Down'),
    sig('Up'), knob('Up'),
    [{ del: [sl.find((l) => l.startsWith('List2Ctrl.prototype._showFocus = function'))],
       add: ['List2Ctrl.prototype._showFocus = function(item, allowOffscreen, simulationMode, abortMode, autoScroll, pressMark)'] }],
    [{ del: [], add: downBlock }, { del: [], add: upBlock }, { del: [], add: callsPage }]);
  const firstBad = got.findIndex((g, k) => JSON.stringify(g) !== JSON.stringify(want[k]));
  ok(firstBad < 0,
    'patched: exactly the known edits changed the file (' + got.length + ' hunks at stock line '
      + hunks(sl, pl).map((h) => sl.indexOf(h.del[0]) + 1).join(',') + ')'
      + (firstBad < 0 ? '' : '; first wrong hunk ' + firstBad + ' got '
        + JSON.stringify(got[firstBad]) + ' want ' + JSON.stringify(want[firstBad])));
}

process.exit(bad ? 1 : 0);
