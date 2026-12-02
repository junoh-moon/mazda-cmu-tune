// Offline checks for the Meters GUI (meters/gui/_cmumeters): ES5-only syntax for Opera Presto 2.12,
// the Applications entry and MMUI routing of cmumetersHook.js against a fake framework, and the
// dashboard template against a fake canvas, WebSocket and clock.
// Usage: node tests/meters_gui_test.js
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const ROOT = path.join(__dirname, '..', 'meters', 'gui', '_cmumeters');
const FILES = ['js/cmumetersHook.js', 'js/_cmumetersApp.js', 'templates/CmuMeters/js/CmuMetersTmplt.js'];
let fails = 0;
function check(cond, what) {
  console.log((cond ? 'ok   ' : 'FAIL ') + what);
  if (!cond) fails++;
}

// ---------- ES5 syntax ----------
const FORBIDDEN = [
  [/=>/, 'arrow function'], [/\blet\s/, 'let'], [/\bconst\s/, 'const'], [/`/, 'template string'],
  [/\bclass\s+[A-Za-z]/, 'class'], [/\.\.\.[A-Za-z_[(]/, 'spread'], [/\basync\s+function|\bawait\s/, 'async'],
  [/for\s*\([^)]*\bof\b/, 'for-of'], [/\bPromise\b/, 'Promise'], [/\.(includes|startsWith|endsWith|padStart|find)\(/, 'ES6 method'],
];
for (const f of FILES) {
  const src = fs.readFileSync(path.join(ROOT, f), 'utf8');
  const code = src.replace(/\/\*[\s\S]*?\*\//g, '').replace(/\/\/[^\n]*/g, '');
  const bad = FORBIDDEN.filter(([re]) => re.test(code)).map(([, n]) => n);
  check(bad.length === 0, `${f}: ES5 only${bad.length ? ' (found ' + bad.join(', ') + ')' : ''}`);
  try { new vm.Script(src, { filename: f }); check(true, `${f}: parses`); } catch (e) { check(false, `${f}: parses (${e.message})`); }
  check(!/[^\x00-\x7f]/.test(src.replace(/\\u[0-9a-f]{4}/g, '')), `${f}: ASCII source (non-ASCII as \\u escapes)`);
}

// ---------- hook ----------
function makeFramework() {
  const sent = { mmui: [], routed: [], selected: [], ctrl: [] };
  const sys = {
    uiaId: 'system',
    _masterApplicationDataList: { items: [{ appData: { appName: 'androidauto', isVisible: false, mmuiEvent: 'SelectAndroidAuto' } }] },
    _applicationsCtxtWiseAppNames: { Applications: ['ecoenergy', 'androidauto'], VehicleStatusMonitor: [] },
    _contextTable: { Applications: { controlProperties: { List2Ctrl: { selectCallback(l, appData, params) {
      sent.selected.push(appData.mmuiEvent);
      fw.sendEventToMmui('system', appData.mmuiEvent, {}, params && params.fromVui);
    } } } } },
    _updateApplicationStructure() { this._applicationsCtxtWiseAppNames = { Applications: ['ecoenergy', 'androidauto'], VehicleStatusMonitor: [] }; },
  };
  let current = 'system';
  const fw = {
    getAppInstance(id) { return id === 'system' ? sys : null; },
    getCurrentApp() { return current; },
    getCurrCtxtId() { return 'X'; },
    routeMmuiMsg(m) { sent.routed.push(JSON.parse(JSON.stringify(m))); },
    sendEventToMmui(uiaId, eventId) { sent.mmui.push(['orig', uiaId, eventId]); },
    websockets: { sendEventMsg(uiaId, eventId, params, fromVui, cu, cc) { sent.mmui.push(['ws', uiaId, eventId, cu, cc]); } },
    debug: { triggerEvtToMmuiCallbacks() {} },
    common: { _contextCategory: { _contextCategoryTable: {} }, handleControllerEvent(e) { sent.ctrl.push(e); } },
  };
  return { fw, sys, sent, setCurrent(c) { current = c; } };
}

{
  const env = makeFramework();
  let clock = 1000000;
  const ctx = { framework: env.fw, log: { info() {}, debug() {}, error() {}, addSrcFile() {} }, setTimeout() {},
    Date: function () { return { getTime: () => clock }; } };
  ctx.window = ctx;
  vm.createContext(ctx);
  const src = fs.readFileSync(path.join(ROOT, 'js/cmumetersHook.js'), 'utf8');
  vm.runInContext(src, ctx);
  vm.runInContext(src, ctx);   // a second load must not add a second entry
  const items = env.sys._masterApplicationDataList.items.filter((i) => i.appData.appName === '_cmumeters');
  check(items.length === 1 && items[0].text1 === 'Meters' && items[0].appData.isVisible && !items[0].disabled,
    'one visible, enabled "Meters" entry');
  check(items[0].appData.mmuiEvent === 'SelectDriveRecord', 'entry sends the Drive Record event');
  check(env.sys._applicationsCtxtWiseAppNames.Applications.indexOf('_cmumeters') >= 0, 'listed in the Applications context');
  env.sys._updateApplicationStructure();
  check(env.sys._applicationsCtxtWiseAppNames.Applications.indexOf('_cmumeters') >= 0, 'still listed after the structure is rebuilt');
  check(env.fw.common._contextCategory._contextCategoryTable['_cmumeters.*'] === 'Applications', 'context category set');

  // a Drive Record screen nobody asked for through our entry is left alone
  env.fw.routeMmuiMsg({ msgType: 'ctxtChg', uiaId: 'vdt', ctxtId: 'DriveChartDetails' });
  check(env.sent.routed.pop().uiaId === 'vdt', 'unrequested vdt context passes through');

  // select our entry -> MMUI gets SelectDriveRecord -> its context change becomes ours
  env.sys._contextTable.Applications.controlProperties.List2Ctrl.selectCallback({}, items[0].appData, {});
  check(env.sent.selected.pop() === 'SelectDriveRecord', 'selecting sends SelectDriveRecord');
  clock += 800;
  env.fw.routeMmuiMsg({ msgType: 'ctxtChg', uiaId: 'vdt', ctxtId: 'DriveChartDetails' });
  let m = env.sent.routed.pop();
  check(m.uiaId === '_cmumeters' && m.ctxtId === 'Start', 'the answering vdt context becomes _cmumeters/Start');
  env.fw.routeMmuiMsg({ msgType: 'focusStack', appIdList: [{ id: 'vdt' }, { id: 'system' }] });
  m = env.sent.routed.pop();
  check(m.appIdList[0].id === '_cmumeters', 'focus stack entry renamed while shown');
  env.fw.routeMmuiMsg({ msgType: 'msg', uiaId: 'vdt', msgId: 'X' });
  check(env.sent.routed.pop().uiaId === '_cmumeters', 'messages for vdt reach us while shown');
  env.fw.routeMmuiMsg({ msgType: 'alert', uiaId: 'vdt', alertId: 'A' });
  check(env.sent.routed.pop().uiaId === 'vdt', 'alerts keep the vdt id (acknowledged to MMUI as such)');
  // reverse camera and back: still ours
  env.fw.routeMmuiMsg({ msgType: 'ctxtChg', uiaId: 'vdt', ctxtId: 'DriveChartDetails' });
  check(env.sent.routed.pop().uiaId === '_cmumeters', 'returning to the proxy context while active stays ours');
  // events sent while our app is current report the proxy app and context
  env.setCurrent('_cmumeters');
  env.fw.sendEventToMmui('common', 'Global.GoBack', {}, false);
  const ev = env.sent.mmui.pop();
  check(ev[0] === 'ws' && ev[1] === 'common' && ev[3] === 'vdt' && ev[4] === 'DriveChartDetails', 'BACK reported as from vdt/DriveChartDetails');
  // BACK with a panel open closes the panel instead of reaching the stock handling (Global.GoBack)
  let panelOpen = true;
  ctx.CMUMETERS = { interceptBack() { if (!panelOpen) return false; panelOpen = false; return true; } };
  env.fw.common.handleControllerEvent('goBack', false);
  check(env.sent.ctrl.length === 0 && !panelOpen, 'BACK with the panel open: panel closed, stock BACK not run');
  env.fw.common.handleControllerEvent('goBack', false);
  check(env.sent.ctrl[0] === 'goBack', 'BACK without a panel: stock handling');
  env.fw.common.handleControllerEvent('cw', false);
  check(env.sent.ctrl[1] === 'cw', 'other keys: stock handling');
  env.fw.sendEventToMmui('_cmumeters', 'Something', {}, false);
  check(env.sent.mmui.pop()[1] === 'vdt', 'events to our own uiaId go to vdt');
  // left (focus stack without us) -> later vdt screens are not ours
  env.setCurrent('system');
  env.fw.routeMmuiMsg({ msgType: 'focusStack', appIdList: [{ id: 'system' }] });
  env.sent.routed.pop();
  env.fw.routeMmuiMsg({ msgType: 'ctxtChg', uiaId: 'vdt', ctxtId: 'DriveChartDetails' });
  check(env.sent.routed.pop().uiaId === 'vdt', 'after leaving, vdt screens pass through again');
  env.fw.sendEventToMmui('system', 'SelectX', {}, false);
  check(env.sent.mmui.pop()[0] === 'orig', 'other apps use the stock sendEventToMmui');
  // MMUI may send the focus stack before the context change: both orders open Meters
  env.sys._contextTable.Applications.controlProperties.List2Ctrl.selectCallback({}, items[0].appData, {});
  clock += 300;
  env.fw.routeMmuiMsg({ msgType: 'focusStack', appIdList: [{ id: 'vdt' }, { id: 'system' }] });
  check(env.sent.routed.pop().appIdList[0].id === '_cmumeters', 'stack first: our selection claims the vdt entry');
  env.fw.routeMmuiMsg({ msgType: 'ctxtChg', uiaId: 'vdt', ctxtId: 'DriveChartDetails' });
  m = env.sent.routed.pop();
  check(m.uiaId === '_cmumeters' && m.ctxtId === 'Start', 'stack first, then context: shown as Meters');
  env.fw.routeMmuiMsg({ msgType: 'focusStack', appIdList: [{ id: 'system' }] });
  env.sent.routed.pop();
  // a selection that MMUI never answered expires
  env.sys._contextTable.Applications.controlProperties.List2Ctrl.selectCallback({}, items[0].appData, {});
  clock += 11000;
  env.fw.routeMmuiMsg({ msgType: 'ctxtChg', uiaId: 'vdt', ctxtId: 'DriveChartDetails' });
  check(env.sent.routed.pop().uiaId === 'vdt', 'stale selection (over 10 s) does not capture a later vdt screen');
}

// ---------- hook diagnostics ----------
// Each selection of the entry leaves lines in the daemon log (one short WebSocket to .../hook per
// line): the tap, then either what MMUI answered and which app is shown 3 s later, or a timeout.
{
  const env = makeFramework();
  let clock = 2000000;
  const timers = [], socks = [], notes = [];
  let wsThrows = false;
  function advance(ms) {
    const end = clock + ms;
    for (;;) {
      const due = timers.filter((t) => t.at <= end).sort((a, b) => a.at - b.at)[0];
      if (!due) break;
      timers.splice(timers.indexOf(due), 1);
      clock = due.at; due.f();
    }
    clock = end;
    for (const w of socks.splice(0)) { if (w.onopen) w.onopen(); }   // the daemon accepts
  }
  const ctx = { framework: env.fw, log: { info() {} }, setTimeout(f, ms) { timers.push({ at: clock + ms, f }); },
    Date: function () { return { getTime: () => clock }; },
    WebSocket: function (url) { if (wsThrows) throw new Error('no socket'); this.url = url; this.send = (t) => notes.push([url, t]); socks.push(this); } };
  ctx.window = ctx;
  vm.createContext(ctx);
  vm.runInContext(fs.readFileSync(path.join(ROOT, 'js/cmumetersHook.js'), 'utf8'), ctx);
  const item = env.sys._masterApplicationDataList.items.filter((i) => i.appData.appName === '_cmumeters')[0];
  const tap = () => env.sys._contextTable.Applications.controlProperties.List2Ctrl.selectCallback({}, item.appData, {});
  const texts = () => notes.splice(0).map((n) => n[1]);

  // opened: the tap at once, the result 3 s after MMUI's context change
  tap(); advance(0);
  check(notes.length === 1 && notes[0][0] === 'ws://127.0.0.1:52764/hook' && notes[0][1] === 'tap n=1 app=system active=0 top=-',
    `diagnostics: the tap is reported at once (${JSON.stringify(notes)})`);
  notes.length = 0;
  advance(300);
  env.fw.routeMmuiMsg({ msgType: 'focusStack', appIdList: [{ id: 'vdt' }, { id: 'system' }] });
  advance(200);
  env.fw.routeMmuiMsg({ msgType: 'ctxtChg', uiaId: 'vdt', ctxtId: 'DriveChartDetails' });
  check(env.sent.routed.pop().uiaId === '_cmumeters', 'diagnostics: the screen still opens');
  env.setCurrent('_cmumeters');
  advance(2900);
  check(notes.length === 0, 'diagnostics: the result waits 3 s for the screen');
  advance(100);
  let t = texts();
  check(t.length === 1 && t[0] === 'open ms=500 app=_cmumeters seen=300:f:vdt,500:c:vdt.DriveChartDetails',
    `diagnostics: opened, with what MMUI sent and the app shown (${t})`);
  advance(10000);
  check(texts().length === 0, 'diagnostics: no timeout line after an opened selection');
  // a Back while our screen is current: when it came, from the context change that opened it
  env.fw.common.handleControllerEvent('goBack', false); advance(0);
  t = texts();
  check(t.length === 1 && t[0] === 'back ms=13000', `diagnostics: a Back on our screen is reported with its time (${t})`);
  check(env.sent.ctrl.pop() === 'goBack', 'diagnostics: and the Back goes on to the stock handling as before');

  // MMUI does not answer: timeout after 10 s, with whatever else arrived
  env.setCurrent('system');
  env.fw.routeMmuiMsg({ msgType: 'focusStack', appIdList: [{ id: 'system' }] });
  tap(); advance(1000);
  env.fw.routeMmuiMsg({ msgType: 'ctxtChg', uiaId: 'system', ctxtId: 'Applications' });
  env.fw.routeMmuiMsg({ msgType: 'msg', uiaId: 'audio', msgId: 'Noise' });      // other apps' messages are not listed
  env.fw.routeMmuiMsg({ msgType: 'msg', uiaId: 'vdt', msgId: 'Bad "id"\n' });    // the proxy app's are, made log-safe
  advance(8999);
  t = texts();
  check(t.length === 1 && t[0] === 'tap n=2 app=system active=0 top=system', `diagnostics: second tap counted (${t})`);
  advance(1);
  t = texts();
  check(t.length === 1 && t[0] === 'timeout app=system seen=1000:c:system.Applications,1000:m:Bad??id?? held=- seq=-/-',
    `diagnostics: timeout after 10 s with the messages seen (${t})`);
  env.fw.routeMmuiMsg({ msgType: 'ctxtChg', uiaId: 'system', ctxtId: 'Applications' });
  advance(20000);
  check(texts().length === 0, 'diagnostics: nothing more after the timeout');

  // a second tap before the first one resolved closes the first report
  tap(); advance(2000); tap(); advance(0);
  t = texts();
  check(t.length === 3 && t[0] === 'tap n=3 app=system active=0 top=system' && t[1] === 'again ms=2000 app=system seen=- held=- seq=-/-' &&
    t[2] === 'tap n=4 app=system active=0 top=system', `diagnostics: a repeated tap ends the earlier report (${t})`);
  // many messages: 8 are listed, the rest counted
  for (let k = 0; k < 15; k++) env.fw.routeMmuiMsg({ msgType: 'ctxtChg', uiaId: 'system', ctxtId: 'C' + k });
  advance(10000);
  t = texts();
  check(t.length === 1 && t[0].split(',').length === 8 && /C7\+7 held=- seq=-\/-$/.test(t[0]), `diagnostics: at most 8 messages listed (${t})`);
  // a failed selection also says what the stock framework holds back (Websockets.js) and its sequence numbers
  env.fw.websockets = { _waitMsgArray: ['a', 'b', 'c'] };
  ctx.mMmuiWebsocketSeqCounter = 41; ctx.mMmuiWebsocketWaitSeqCounter = 39;
  tap(); advance(10000);
  t = texts();
  check(t.length === 2 && t[1] === 'timeout app=system seen=- held=3 seq=41/39', `diagnostics: held-back messages and sequence numbers (${t})`);
  delete env.fw.websockets; delete ctx.mMmuiWebsocketSeqCounter; delete ctx.mMmuiWebsocketWaitSeqCounter;

  // no WebSocket (or it throws): the selection works as before
  wsThrows = true;
  tap();
  check(env.sent.selected.pop() === 'SelectDriveRecord', 'diagnostics: a failing log connection does not stop the selection');
  advance(500);
  env.fw.routeMmuiMsg({ msgType: 'ctxtChg', uiaId: 'vdt', ctxtId: 'DriveChartDetails' });
  check(env.sent.routed.pop().uiaId === '_cmumeters', 'diagnostics: and the screen opens');
  advance(15000);
  check(notes.length === 0, 'diagnostics: nothing sent without a connection');
}

// ---------- template ----------
function el() {
  const e = { children: [], style: {}, listeners: {}, className: '', id: '',
    appendChild(c) { this.children.push(c); }, addEventListener(t, f) { this.listeners[t] = f; },
    removeEventListener(t) { delete this.listeners[t]; },
    getBoundingClientRect() { return { left: 0, top: 0, width: 800, height: 480 }; } };
  return e;
}
{
  let clock = 5000000;
  const timers = [];
  const calls = { fillText: [], fillRect: [], rectStyle: [], textStyle: [], errors: 0, ops: {} };
  const ctx2d = new Proxy({}, { get(t, k) {
    if (k in t) return t[k];
    if (k === 'fillText') return (s, x) => { if (typeof s !== 'string') calls.errors++; calls.fillText.push(s); calls.textStyle.push(t.fillStyle); calls.textX = calls.textX || {}; calls.textX[s] = x; };
    if (k === 'measureText') return (s) => ({ width: String(s).length * 80 });   // wider than Arial, like the car font
    if (k === 'fillRect') return function () { for (const x of arguments) if (!isFinite(x)) calls.errors++; calls.fillRect.push(Array.from(arguments)); calls.rectStyle.push(t.fillStyle); };
    return function () { calls.ops[k] = (calls.ops[k] || 0) + 1; for (const a of arguments) if (typeof a === 'number' && !isFinite(a)) calls.errors++; };
  }, set(t, k, v) { t[k] = v; return true; } });
  const sockets = [];
  function FakeWs(url) { this.url = url; this.readyState = 1; this.sent = []; this.closed = false; sockets.push(this); }
  FakeWs.prototype.send = function (s) { this.sent.push(s); };
  FakeWs.prototype.close = function () { this.closed = true; };
  const doc = { createElement(tag) { const e = el(); if (tag === 'canvas') e.getContext = () => ctx2d; return e; } };
  let registered = null;
  const goBack = []; const beeps = [];
  const ctx = {
    document: doc, WebSocket: FakeWs, JSON, Math, isFinite, String,
    log: { addSrcFile() {}, info() {}, debug() {} },
    framework: { registerTmpltLoaded(n) { registered = n; }, sendEventToMmui(a, e) { goBack.push(a + '/' + e); },
                 common: { beep(a, b) { beeps.push(a + '/' + b); } } },
    setTimeout(f, ms) { timers.push({ f, at: clock + ms, id: timers.length + 1 }); return timers.length; },
    clearTimeout(id) { const t = timers.find((x) => x.id === id); if (t) t.f = null; },
    Date: function () { return { getTime: () => clock }; },
  };
  ctx.window = ctx;
  vm.createContext(ctx);
  vm.runInContext(fs.readFileSync(path.join(ROOT, 'templates/CmuMeters/js/CmuMetersTmplt.js'), 'utf8'), ctx);
  check(registered === 'CmuMetersTmplt', 'template registers itself');
  function advance(ms) {   // run due timers in time order
    const end = clock + ms;
    for (;;) {
      const due = timers.filter((t) => t.f && t.at <= end).sort((a, b) => a.at - b.at)[0];
      if (!due) break;
      clock = Math.max(clock, due.at);
      const f = due.f; due.f = null; f();
    }
    clock = end;
  }
  const parent = el();
  const T = vm.runInContext('CmuMetersTmplt', ctx);
  const t = new T('_cmumeters', parent, 'tmpl1', {});
  check(t.properties.statusBarVisible === false && parent.children.length === 1, 'full-screen template attached');
  check(sockets.length === 1 && sockets[0].url === 'ws://127.0.0.1:52764/', 'connects to the local daemon');
  const ws = sockets[0];
  // a frame is painted only when it would look different. Counted here: paints (_draw) and loop turns (_sig)
  let paints = 0, turns = 0, paintLog = null;
  const s0sig = t._sig;
  {
    const d0 = t._draw;
    t._draw = function () {
      const x0 = calls.fillText.length, r0 = calls.fillRect.length;
      d0.call(this); paints++;
      if (paintLog) paintLog.push({ at: clock, text: calls.fillText.slice(x0),
        amber: calls.fillRect.slice(r0).some((r, i) => r[2] === 800 && r[3] === 14 && calls.rectStyle[r0 + i] === '#f0a33a') });
    };
    t._sig = function () { turns++; return s0sig.call(this); };
  }
  function redraw() { t._onScreen = null; }   // the next frame paints anyway (to read a screen that did not change)
  advance(100);
  // until the first frame the page says it is connecting, not dashes (a first open took 2 s on the car)
  check(calls.fillText.indexOf('connecting\u2026') >= 0 && calls.fillText.indexOf('--') < 0, 'no data yet -> "connecting\u2026", no dashes');
  function feed(d) { ws.onmessage({ data: JSON.stringify(d) }); }
  const full = { t: 1, smdb: 1, live: 1, v: 64.21, rpm: 7250, gear: 4, ay: 0.48, ax: -0.3, thr: 94, brk: 12, ct: 92, it: 30, ot: 21, volt: null, scale: 1 };
  ws.onopen(); advance(100);
  calls.fillText.length = 0; feed(full); advance(300);
  check(calls.fillText.indexOf('connecting\u2026') < 0, 'the first frame replaces "connecting\u2026"');
  // the first painted frame is reported once: ms from the screen's start, and to the socket opening
  const ff = ws.sent.filter((x) => /^\{"first_frame":/.test(x));
  check(ff.length === 1 && /^\{"first_frame":\d+,"ws_ms":100\}$/.test(ff[0]) && JSON.parse(ff[0]).first_frame >= 200,
        `first_frame reported once with the socket's time (${ff})`);
  feed(full); advance(300);
  check(ws.sent.filter((x) => /^\{"first_frame":/.test(x)).length === 1, 'first_frame: once per screen');
  calls.fillText.length = 0; redraw(); feed(full); advance(40);
  check(calls.fillText.indexOf('64') >= 0 && calls.fillText.indexOf('0.48') >= 0, 'DRIVE shows speed 64 and LAT 0.48');
  check(calls.fillText.indexOf('−0.30') >= 0, 'LONG -0.30 shown with a minus sign');
  check(t.model.gmax.some((g) => g > 0.4), 'G maximum recorded');
  check(t.model.shown.gx > 0.4 && t.model.shown.gy < -0.2, 'left turn (ay > 0) puts the dot right, braking (ax < 0) puts it up');
  t.handleControllerEvent('select');
  check(t.model.gmax.every((g) => g === 0), 'press clears the G maxima on DRIVE');
  check(t.handleControllerEvent('cw') === 'consumed', 'rotate is consumed');
  calls.fillText.length = 0; feed(full); advance(300);
  check(calls.fillText.indexOf('ENGINE') >= 0 && calls.fillText.indexOf('7,250') >= 0, 'ENGINE page with rpm 7,250');
  check(['0', '1', '2', '3', '4', '5', '6', '7', '8'].every((k) => calls.fillText.indexOf(k) >= 0) && calls.fillText.indexOf('\u00d71000 rpm') < 0 && calls.fillText.indexOf('TRACK') < 0,
        'ENGINE rpm scale: a number every 1000, no unit label, no TRACK name on LINEAR');
  feed(Object.assign({}, full, { brk: 124 })); advance(1500);
  calls.fillText.length = 0; calls.fillRect.length = 0; feed(Object.assign({}, full, { brk: 124 })); advance(200);
  const brkRects = calls.fillRect.filter((r) => r[0] === 470 && r[1] === 248);
  check(calls.fillText.indexOf('124 bar') >= 0 && brkRects.length >= 2 && brkRects.every((r) => r[2] === 300),
        'brake 124 bar: number unclamped, ENGINE bar full at 100 bar');
  calls.fillText.length = 0; calls.fillRect.length = 0; feed(Object.assign({}, full, { brk: 50 })); advance(1500);
  check(calls.fillRect.some((r) => r[0] === 470 && r[1] === 248 && Math.abs(r[2] - 150) < 1), 'brake 50 bar fills half the ENGINE bar');
  feed(full); advance(1500);
  const rc = vm.runInContext('[cmuRpmColor(0), cmuRpmColor(4500), cmuRpmColor(7000), cmuRpmColor(8000)]', ctx);
  check(rc[0] !== rc[1] && rc[1] === 'rgb(232,236,234)' && rc[2] === 'rgb(240,163,58)' && rc[3] === 'rgb(229,72,59)',
        'rpm bar colour runs green, white, amber, red');
  check(calls.fillText.indexOf('94 %') >= 0 && calls.fillText.indexOf('12 bar') >= 0, 'throttle % and brake bar');
  // GEAR: the car's own N (0) and R (-1), nothing for an unknown value
  for (const [g, want] of [[0, 'N'], [-1, 'R'], [6, '6'], [null, '-'], [9, '-']]) {
    feed(Object.assign({}, full, { gear: g })); advance(300);
    calls.fillText.length = 0; redraw(); feed(Object.assign({}, full, { gear: g })); advance(40);
    check(calls.fillText.indexOf(want) >= 0 && (want === '-' ? calls.fillText.indexOf('N') < 0 && calls.fillText.indexOf('R') < 0 : true),
          `ENGINE gear ${g} -> "${want}"`);
  }
  feed(full); advance(300);
  t.handleControllerEvent('cw');
  // TRACE: throttle and brake on one 0-100 axis; the daemon's 60 s history first, frames extend it
  calls.fillText.length = 0; feed(full); advance(300);
  check(calls.fillText.indexOf('TRACE') >= 0 && calls.fillText.indexOf('PEAK') >= 0 && calls.fillText.indexOf('10 s') >= 0 &&
        calls.fillText.indexOf('now') >= 0 && calls.fillText.indexOf('\u221210 s') >= 0, 'TRACE page after ENGINE: window buttons, time axis, PEAK');
  const hx = (v) => (v === null ? 'ff' : (v < 16 ? '0' : '') + v.toString(16));
  const H = 600, slot0 = 50000;   // 5,000 s of daemon time
  const hthr = [], hbrk = [];
  for (let i = 0; i < H; i++) {
    hthr.push(i < 300 ? null : (i % 50 < 25 ? 100 : 0));
    hbrk.push(i < 300 ? null : (i === 560 ? 118 : (i % 50 >= 25 ? 60 : 0)));
  }
  feed({ hist: 1, slot: slot0, ms: 100, thr: hthr.map(hx).join(''), brk: hbrk.map(hx).join('') });
  const tail = t.model.traceTail(600);
  check(t.model.tr.slot === slot0 && tail.brk[560] === 118 && tail.thr[0] === null && tail.brk[299] === null && tail.thr[300] === 100,
        'history loaded: slots in order, ff = no value');
  check(t.model.val('rpm') === 7250, 'the history message does not replace the live values');
  const shiftState = [t.model.armed, t.model.fired, t.model.data];
  check(t.model.onMessage(JSON.stringify({ fuel: 1, up: 60, avg: 12.5, bars: [], coarse: [] })) === true && t.model.val('rpm') === 7250 &&
        t.model.fuelData().avg === 12.5 && t.model.armed === shiftState[0] && t.model.fired === shiftState[1] && t.model.data === shiftState[2],
        'the FUEL message is kept apart: live values and the shift alert stay');
  calls.fillText.length = 0; advance(40);
  check(calls.fillText.indexOf('118 bar') >= 0, 'PEAK: the highest brake in the 10 s window (118 bar, above the 100 bar axis)');
  const ok100 = vm.runInContext('CMUMETERS.traceSec', ctx) === 10;
  feed(Object.assign({}, full, { t: (slot0 + 1) * 100 + 30, thr: 42, brk: 7 }));
  let tl = t.model.traceTail(2);
  check(ok100 && t.model.tr.slot === slot0 + 1 && tl.thr[1] === 42 && tl.brk[1] === 7, 'a frame adds the next 100 ms slot');
  feed(Object.assign({}, full, { t: (slot0 + 3) * 100 + 10, thr: 50, brk: 0 }));
  tl = t.model.traceTail(3);
  check(tl.thr[1] === 50 && tl.thr[2] === 50, 'a short skip (200 ms) is filled with the new value');
  feed(Object.assign({}, full, { t: (slot0 + 30) * 100, thr: 20, brk: 0 }));
  tl = t.model.traceTail(28);
  check(tl.thr[0] === 50 && tl.thr[1] === null && tl.thr[26] === null && tl.thr[27] === 20, 'a longer gap (2.7 s) stays empty');
  feed(Object.assign({}, full, { t: (slot0 + 31) * 100, thr: null, brk: null, live: 0 }));
  check(t.model.traceTail(1).thr[0] === null, 'no value -> an empty slot');
  feed(Object.assign({}, full, { t: (slot0 + 10) * 100, thr: 99 }));
  check(t.model.tr.slot === slot0 + 31, 'an older frame does not rewrite the history');
  feed({ hist: 1, slot: slot0 - 5, ms: 100, thr: hthr.map(hx).join(''), brk: hbrk.map(hx).join('') });
  check(t.model.tr.slot === slot0 + 31, 'an older history does not replace newer slots');
  check(t.model.onMessage(JSON.stringify({ hist: 1, slot: slot0 + 40, thr: 'zz', brk: '' })) === false && t.model.tr.slot === slot0 + 31,
        'a malformed history is ignored');
  // window: tap 20 s, the knob cycles 20 -> 60 -> 10
  const Lt = parent.children[0].listeners;
  Lt.mousedown({ clientX: 667, clientY: 30 }); clock += 80; Lt.mouseup({ clientX: 667, clientY: 30 });
  check(vm.runInContext('CMUMETERS.traceSec', ctx) === 20 && vm.runInContext('CMUMETERS.page', ctx) === 2, 'tap "20 s": a 20 s window, same page');
  check(ws.sent[ws.sent.length - 1] === '{"set":1,"win":20}', 'tap "20 s": the window is sent to the daemon (it keeps it over a restart)');
  calls.fillText.length = 0; advance(40);
  check(calls.fillText.indexOf('\u221220 s') >= 0 && calls.fillText.indexOf('\u22125 s') >= 0, '20 s time axis');
  t.handleControllerEvent('selectStart'); t.handleControllerEvent('select');
  check(vm.runInContext('CMUMETERS.traceSec', ctx) === 60 && ws.sent[ws.sent.length - 1] === '{"set":1,"win":60}', 'knob press on TRACE: next window (60 s), sent');
  // the daemon's value: not while the choice made here is fresh (3 s), then followed; unknown values never
  feed(Object.assign({}, full, { t: (slot0 + 10) * 100, win: 10 }));
  const heldLocal = vm.runInContext('CMUMETERS.traceSec', ctx) === 60;
  clock += 3100; feed(Object.assign({}, full, { t: (slot0 + 10) * 100, win: 20 }));
  const followed = vm.runInContext('CMUMETERS.traceSec', ctx) === 20;
  feed(Object.assign({}, full, { t: (slot0 + 10) * 100, win: 45 }));
  check(heldLocal && followed && vm.runInContext('CMUMETERS.traceSec', ctx) === 20,
        'the daemon\'s window is followed (after a restart it is the one chosen before), a fresh local choice and unknown values are not overwritten');
  vm.runInContext('CMUMETERS', ctx).traceSec = 60;
  t.handleControllerEvent('selectStart'); t.handleControllerEvent('select');
  check(vm.runInContext('CMUMETERS.traceSec', ctx) === 10, 'and around to 10 s');
  calls.fillText.length = 0; feed(Object.assign({}, full, { t: (slot0 + 32) * 100 })); advance(40);
  check(calls.errors === 0, 'TRACE draws only finite numbers');
  // the data stops: the axis keeps moving, old values leave "now" (a gap instead)
  const endNow = t.model.traceEnd();
  advance(2000);
  const te = t.model.traceEnd(), tt2 = t.model.traceTail(te - endNow + 1, te);
  check(endNow === slot0 + 32 && te >= slot0 + 50 && tt2.thr[0] === 94 && tt2.thr.slice(1).every((v) => v === null),
        'no data for 2 s: "now" moves on, the last 2 s are a gap');
  calls.fillText.length = 0; redraw(); advance(40);
  check(calls.errors === 0 && calls.fillText.indexOf('PEAK') >= 0, 'TRACE still draws while the data is stopped');
  // RPM lane and downshifts: the history brings rpm (rpm / 50) and the downshifts; the newest label wins
  {
    const s2 = slot0 + 80, hr = [];
    for (let i = 0; i < H; i++) hr.push(i < 500 ? null : 70 + (i % 10));   // 3500-3950 rpm
    calls.fillText.length = 0; calls.fillRect.length = 0; calls.textStyle.length = 0;
    feed({ hist: 1, slot: s2, ms: 100, thr: hthr.map(hx).join(''), brk: hbrk.map(hx).join(''), rpm: hr.map(hx).join(''),
           ds: [[s2 - 30, 5, 4, 1], [s2 - 27, 4, 3, 2], [s2 - 20, 3, 2, 3000, 3100], [s2 - 15, 3, 2]] });
    check(t.model.traceTail(1).rpm[0] === 50 * hr[H - 1] && t.model.tr.ds.length === 2 && t.model.tr.ds[1].grade === 2,
          'history rpm (x 50) and two downshifts loaded; entries of another length (an older daemon) ignored');
    advance(40);
    const C = vm.runInContext('CMUMETERS.C', ctx);
    const styled = (w) => calls.fillText.map((x, i) => [x, calls.textStyle[i]]).filter((x) => x[0] === w).map((x) => x[1]);
    const both = (gears, w, col) => styled(gears).includes(C.dim) && styled(gears).includes(C.ink) &&   // the mark (grey) and the panel
      styled(w).length >= 2 && styled(w).every((c) => c === col);
    check(calls.fillText.indexOf('DOWNSHIFT') >= 0 && both('4\u21923', 'UNDER', C.crit) && calls.fillText.indexOf('vs need') < 0 && !calls.fillText.some((x) => /^[+\u2212]\d+$/.test(x)),
          'DOWNSHIFT and the mark: 4->3 and UNDER in red, no rpm numbers');
    check(calls.fillText.indexOf('5\u21924') < 0 && calls.fillText.indexOf('OVER') < 0,
          'two downshifts 3 slots apart: only the newest gets its label on the graph');
    check(calls.fillRect.filter((r) => r[2] === 36 && r[3] === 3).length === 0, 'no needed-rpm bar (the entry carries no need)');
    check(calls.fillText.indexOf('THROTTLE') >= 0 && calls.fillText.indexOf('BRAKE') >= 0 && calls.fillText.indexOf('PEAK') >= 0 &&
          calls.fillText.indexOf('RPM') >= 0, 'right panel: RPM, DOWNSHIFT, THROTTLE, BRAKE, PEAK');
    feed(Object.assign({}, full, { t: (s2 + 1) * 100, ds: [[s2 - 27, 4, 3, 2]] }));
    feed(Object.assign({}, full, { t: (s2 + 1) * 100 + 50, ds: [[s2 + 1, 3, 2, 3]] }));
    check(t.model.tr.ds.length === 3 && t.model.tr.ds[2].to === 2, 'a frame adds a downshift once (a repeat is ignored)');
    calls.fillText.length = 0; calls.textStyle.length = 0; advance(40);
    check(both('3\u21922', 'OK', C.ok), 'DOWNSHIFT 3->2 OK in green, on the mark and in the panel');
    for (const [g, w, col, from, i] of [[1, 'OVER', C.crit, 5, 1], [0, '?', C.dim, 6, 2], [7, '?', C.dim, 4, 3]]) {   // 7: not a grade
      feed(Object.assign({}, full, { t: (s2 + 1) * 100 + 50 + 10 * i, ds: [[s2 + 1, from, 1, g]] }));
      calls.fillText.length = 0; calls.textStyle.length = 0; advance(40);
      check(both(from + '\u21921', w, col),
            `grade ${g}: "${w}" in ${col} on the mark and in the panel`);
    }
    check(t.model.onMessage(JSON.stringify({ hist: 1, slot: s2 + 90, thr: hthr.map(hx).join(''), brk: hbrk.map(hx).join(''), rpm: 'ff' })) === false,
          'a history with a short rpm string is ignored');
    const R = new (vm.runInContext('CmuMetersModel', ctx))(() => clock);
    R._trPut(100, 10, 0, 3000); R._trPut(100, 12, 0, 2500); R._trPut(101, 12, 0, 2600);
    check(R.traceTail(2, 101).rpm[0] === 3000 && R.traceTail(2, 101).rpm[1] === 2600 && R.traceTail(2, 101).thr[0] === 12,
          'rpm keeps the highest sample of a slot (a blip top), pedals the latest');
    calls.fillText.length = 0; advance(40);
    check(calls.errors === 0, 'TRACE with rpm and downshifts draws only finite numbers');
    advance(11000); calls.fillText.length = 0; advance(40);
    check(calls.fillText.indexOf('3\u21922') < 0 && calls.fillText.indexOf('DOWNSHIFT') >= 0,
          'the downshift readout goes with its mark when it leaves the 10 s window (data stopped too)');
  }
  // the 60 s window: the plot is redrawn only when the history changed, and a level stretch (a released
  // pedal) is one segment, so a drive's minute costs far fewer path points than 4 x 600
  {
    while (vm.runInContext('CMUMETERS.traceSec', ctx) !== 60) { t.handleControllerEvent('selectStart'); t.handleControllerEvent('select'); }
    const s3 = slot0 + 2000, ht = [], hb = [], hr = [];
    for (let i = 0; i < H; i++) {
      const ph = i % 100;                                   // 10 s cycles: 6 s on the throttle, 1 s coasting, 3 s braking
      ht.push(ph < 60 ? 20 + (i % 7) : 0);
      hb.push(ph >= 70 ? 30 + (i % 5) : 0);
      hr.push(40 + (i % 13));                               // rpm moves all the time
    }
    feed({ hist: 1, slot: s3, ms: 100, thr: ht.map(hx).join(''), brk: hb.map(hx).join(''), rpm: hr.map(hx).join('') });
    calls.ops = {}; advance(40);
    check(calls.ops.lineTo > 0, 'a new history redraws the plot');
    const cnt = {}, counter = new Proxy({}, { get(o, k) { return k in o ? o[k] : function () { cnt[k] = (cnt[k] || 0) + 1; }; },
                                              set(o, k, v) { o[k] = v; return true; } });
    t._tracePlot(counter, 60, s3);
    const lines = cnt.lineTo || 0, strokes = cnt.stroke || 0, fills = cnt.fill || 0;
    // brake: 6 x 30 braking points + the ends of 6 level stretches, in the fill and the line; throttle: 6 x 60
    // + level ends; rpm: 599; and the gap hatching (none here)
    check(lines > 0 && lines < 1700 && strokes === 3 && fills === 1,
          `60 s TRACE plot: ${lines} path points (was 4 x 600), one stroke per series (${strokes}) and one brake fill (${fills})`);
    calls.ops = {}; advance(40);
    check(!calls.ops.lineTo, 'no new data: the cached plot is only copied, not drawn again');
    const t3 = (s3 + 1) * 100;
    feed(Object.assign({}, full, { t: t3, thr: 30, brk: 0, rpm: 3000 })); calls.ops = {}; advance(40);
    const l1 = calls.ops.lineTo || 0;
    feed(Object.assign({}, full, { t: t3 + 50, thr: 30, brk: 0, rpm: 2900 })); calls.ops = {}; advance(40);
    check(l1 > 0 && !calls.ops.lineTo, `the second frame of a slot with the same values (rpm keeps the higher) does not redraw (${l1}, ${calls.ops.lineTo || 0})`);
    feed(Object.assign({}, full, { t: t3 + 70, thr: 31, brk: 0, rpm: 2900 })); calls.ops = {}; advance(40);
    check(calls.ops.lineTo > 0 && t.model.traceTail(1).thr[0] === 31, 'a changed value in the same slot redraws');
    feed(Object.assign({}, full, { t: t3 + 90, thr: 31.1, brk: 0, rpm: 2905 })); calls.ops = {}; advance(40);
    check(!calls.ops.lineTo && t.model.traceTail(1).thr[0] === 31.1 && t.model.traceTail(1).rpm[0] === 3000,
          'a change below 0.3 px (0.1 %) is stored but does not redraw on its own');
    feed(Object.assign({}, full, { t: t3 + 100, thr: 31.1, brk: 0, rpm: 2905 })); calls.ops = {}; advance(40);
    check(calls.ops.lineTo > 0, 'the next slot redraws');
    {   // the left-out points stay within the tolerance of the line drawn
      const R3 = new (vm.runInContext('CmuMetersModel', ctx))(() => clock);
      for (let i = 1; i <= 100; i++) R3._trPut(2000 + i, 30 + (i % 3) * 0.1, 0, 2500 + (i % 4) * 2 + (i > 60 ? 600 : 0));
      const P3 = [], c3 = new Proxy({ moveTo(x, y) { P3.push([x, y]); }, lineTo(x, y) { P3.push([x, y]); } },
                                   { get(o, k) { return k in o ? o[k] : function () {}; }, set() { return true; } });
      const sv = t.model; t.model = R3; t._trAxis = undefined; t._tracePlot(c3, 10, 2100); t.model = sv;
      const ax = t._trAxis, yr = (v) => 250 - 180 * (v - ax.lo) / (ax.hi - ax.lo), xs = (i) => 24 + 616 * (i - 1) / 99;
      const rp = P3.filter((p) => p[1] >= 70 && p[1] <= 250);   // rpm lane
      let worst = 0;
      for (let i = 1; i <= 100; i++) {                        // the drawn polyline at each slot against the value
        const x = xs(i), v = R3.traceTail(100, 2100).rpm[i - 1];
        for (let k = 1; k < rp.length; k++) if (rp[k - 1][0] <= x + 1e-9 && x <= rp[k][0] + 1e-9) {
          const f = rp[k][0] === rp[k - 1][0] ? 0 : (x - rp[k - 1][0]) / (rp[k][0] - rp[k - 1][0]);
          worst = Math.max(worst, Math.abs(rp[k - 1][1] + f * (rp[k][1] - rp[k - 1][1]) - yr(v))); break;
        }
      }
      check(rp.length <= 100 && worst <= 0.31, `rpm with a 2-6 rpm jitter on the zoomed axis ${ax.lo}-${ax.hi}: ${rp.length} points, the line within ${worst.toFixed(2)} px of every value`);
      // the axis follows the window: town rpm gets a narrow axis, it widens at once and narrows only after 5 s
      t._trAxis = undefined;
      const town = Array.from({ length: 100 }, (_, i) => 1500 + (i % 10) * 100);   // 1500-2400
      const a1 = t._traceAxis(town, 1000);
      check(a1.lo === 1000 && a1.hi === 3000, `town rpm 1500-2400: axis 1000-3000, not 1000-8000 (${a1.lo}-${a1.hi})`);
      const a2 = t._traceAxis(town.concat([6000]), 1001);
      check(a2.lo === 1000 && a2.hi === 6500, `a 6000 rpm blip: the axis widens at once (${a2.lo}-${a2.hi})`);
      const a3 = t._traceAxis(town, 1040);
      check(a3.hi === 6500, `the blip out of the window: still wide before 5 s (${a3.lo}-${a3.hi})`);
      const a4 = t._traceAxis(town, 1051);
      check(a4.lo === 1000 && a4.hi === 3000, `narrow again after 5 s (${a4.lo}-${a4.hi})`);
      const a5 = t._traceAxis(Array(50).fill(850), 1200);
      check(a5.hi - a5.lo >= 2000, `idle: at least 2000 rpm wide, the jitter is not blown up (${a5.lo}-${a5.hi})`);
      t._trAxis = undefined;
      const a6 = t._traceAxis(Array(10).fill(null), 5);
      check(a6.lo === 1000 && a6.hi === 8000, `no rpm yet: 1000-8000 (${a6.lo}-${a6.hi})`);
      t._trAxis = undefined;
    }
    // a level stretch keeps its two ends (the line's shape is unchanged)
    const R2 = new (vm.runInContext('CmuMetersModel', ctx))(() => clock);
    for (let i = 1; i <= 20; i++) R2._trPut(1000 + i, i <= 5 || i > 15 ? 10 * i : 50, 0, 2000);
    const pts = [], cx = { moveTo(x, y) { pts.push(['M', x, y]); }, lineTo(x, y) { pts.push(['L', x, y]); } };
    const proxy = new Proxy(cx, { get(o, k) { return k in o ? o[k] : function () {}; }, set() { return true; } });
    const saved = t.model; t.model = R2;
    vm.runInContext('CMUMETERS', ctx).traceSec = 10;
    t._tracePlot(proxy, 10, 1020);
    t.model = saved;
    const ys = pts.map((p) => p[2]);
    const y50 = 410 - 136 * 50 / 100, flat = ys.filter((y) => Math.abs(y - y50) < 1e-9).length;
    check(flat === 2 && pts.length > 20, `a level stretch (slots 5-15 at 50 %) is drawn from its first to its last point (${flat} points at 50 %)`);
  }
  // a page opened in the first minute after boot: the slot is the boot clock, below 600
  const M = vm.runInContext('CmuMetersModel', ctx), early = new M(() => clock);
  const eh = [], eb = [];
  for (let i = 0; i < 600; i++) { eh.push(i >= 500 ? 33 : null); eb.push(null); }
  check(early.onMessage(JSON.stringify({ hist: 1, slot: 300, ms: 100, thr: eh.map(hx).join(''), brk: eb.map(hx).join('') })) === true &&
        early.tr.slot === 300 && early.traceTail(100)["thr"][99] === 33 && early.traceTail(100)["thr"][0] === 33 && early.traceTail(300)["thr"][0] === null,
        'history right after boot (slot 300) is kept; slots before the clock started are skipped');
  t.handleControllerEvent('cw');
  calls.fillText.length = 0; feed(full); advance(300);
  check(calls.fillText.indexOf('VITALS') >= 0 && calls.fillText.indexOf('OK') >= 0, 'VITALS with coolant state OK at 92');
  check(calls.textX['\u00b0C'] >= 24 + 2 * 80 + 10, 'VITALS: the coolant unit sits after the measured digits (x=' + calls.textX['\u00b0C'] + ')');
  check(calls.fillText.indexOf('VOLTAGE') >= 0 && calls.fillText.indexOf('--') >= 0, 'VITALS voltage "--" without a value');
  feed(Object.assign({}, full, { volt: 13.75 })); calls.fillText.length = 0; advance(300);
  check(calls.fillText.indexOf('13.8 V') >= 0, 'voltage 13.75 shown as 13.8 V');
  t.handleControllerEvent('cw');
  calls.fillText.length = 0; feed(full); advance(40);
  check(calls.fillText.indexOf('FUEL') >= 0 && calls.fillText.indexOf('DRIVE AVG') >= 0, 'FUEL after VITALS');
  t.handleControllerEvent('cw'); t.handleControllerEvent('cw');
  calls.fillText.length = 0; feed(full); advance(40);
  check(calls.fillText.indexOf('DRIVE') >= 0 && calls.fillText.indexOf('FUEL') < 0, 'six pages (FUEL, QUIET), then back to DRIVE');
  t.handleControllerEvent('ccw');
  calls.fillText.length = 0; feed(full); advance(40);
  check(calls.fillText.indexOf('64') < 0 && calls.fillText.indexOf('ENGINE') < 0, 'ccw goes back to QUIET (no numbers)');
  t.handleControllerEvent('cw');
  check(t.handleControllerEvent('back') === 'ignored', 'BACK is left to the stock handling');
  // coolant: HIGH (amber) from 105, off at 102; HOT (red) from 120, off at 117 (Mazda service data)
  const cool = (c) => { feed(Object.assign({}, full, { ct: c })); calls.fillText.length = 0; advance(40); return t.model.coolState(); };
  check(cool(104) === 'OK' && calls.fillText.indexOf('COOLANT HIGH') < 0, 'coolant 104 -> OK, no band');
  check(cool(106) === 'HIGH' && calls.fillText.indexOf('COOLANT HIGH') >= 0, 'coolant 106 -> amber COOLANT HIGH');
  check(cool(103) === 'HIGH', 'still HIGH at 103 (clears at 102)');
  check(cool(121) === 'HOT' && calls.fillText.indexOf('COOLANT HOT') >= 0, 'coolant 121 -> red COOLANT HOT');
  check(cool(118) === 'HOT', 'still HOT at 118 (clears at 117)');
  check(cool(116) === 'HIGH', 'HOT -> HIGH at 116');
  check(cool(101) === 'OK' && calls.fillText.indexOf('COOLANT HIGH') < 0 && calls.fillText.indexOf('COOLANT HOT') < 0, 'cleared at 101');
  check(cool(83) === 'OK' && cool(81) === 'WARMING', 'OK holds to 82, WARMING at 81 (thermostat opens ~88)');
  check(cool(52) === 'WARMING' && cool(51) === 'WARMING' && cool(50) === 'COLD' && cool(54) === 'COLD' && cool(55) === 'WARMING',
        'COLD below 50 falling, WARMING from 55 rising (blue cluster light 50/55)');
  feed(Object.assign({}, full, { ct: 70 })); calls.fillText.length = 0; redraw(); advance(300);
  check(calls.fillText.indexOf('WARMING') >= 0, 'coolant 70 -> WARMING chip');
  // daemon silent -> everything "--"
  feed(full); advance(50); advance(1000); calls.fillText.length = 0; advance(40);
  check(calls.fillText.indexOf('64') < 0 && calls.fillText.indexOf('--') >= 0, 'no data for 1 s -> "--"');
  // drawing-rate report every 10 s
  const before = ws.sent.length; advance(10500);
  check(ws.sent.length > before && /"fps":[0-9.]+/.test(ws.sent[ws.sent.length - 1]), 'fps reported to the daemon');
  check(/^\{"fps":[0-9.]+,"draw_ms":[0-9.]+,"page":"DRIVE","paints":[0-9]+,"paint_ms":[0-9.]+\}$/.test(ws.sent[ws.sent.length - 1]),
        'the report keeps fps, draw_ms and page and adds paints and paint_ms (' + ws.sent[ws.sent.length - 1] + ')');
  check(calls.errors === 0, 'no non-finite numbers or non-string text drawn');
  // tap a page dot
  const L = parent.children[0].listeners;
  function touch(x0, y0, x1, y1, ms) { L.mousedown({ clientX: x0, clientY: y0 }); clock += ms || 100; L.mouseup({ clientX: x1, clientY: y1 }); }
  touch(410, 462, 410, 462);
  calls.fillText.length = 0; feed(full); advance(40);
  check(calls.fillText.indexOf('VITALS') >= 0, 'tapping the fourth dot opens VITALS (6 dots centred on 400)');
  // swipes: left = next page, right = previous; slow drags and vertical moves do nothing
  touch(600, 240, 400, 250, 200);
  check(vm.runInContext('CMUMETERS.page', ctx) === 4, 'swipe left -> next page (FUEL)');
  touch(300, 240, 520, 230, 200);
  check(vm.runInContext('CMUMETERS.page', ctx) === 3, 'swipe right -> previous page (VITALS)');
  touch(600, 240, 400, 250, 1500);
  check(vm.runInContext('CMUMETERS.page', ctx) === 3, 'a slow drag is not a swipe');
  touch(400, 100, 440, 400, 200);
  check(vm.runInContext('CMUMETERS.page', ctx) === 3, 'a vertical move is not a swipe');
  // BACK in the lower left corner, drawn on every page
  calls.fillText.length = 0; advance(40);
  check(calls.fillText.indexOf('\u2039 BACK') >= 0, 'BACK drawn in the corner');
  goBack.length = 0;
  touch(50, 460, 52, 458);
  check(goBack.length === 1 && goBack[0] === 'common/Global.GoBack', 'tapping BACK sends Global.GoBack');
  touch(400, 240, 402, 242);
  check(goBack.length === 1, 'a tap elsewhere does not go back');
  // shift alert: one beep when the rpm rises through the set point, re-armed 300 rpm below it
  const live = (rpm, extra) => feed(Object.assign({}, full, { rpm, shift: 7000, shon: 1, beep: 1 }, extra || {}));
  beeps.length = 0;
  live(5000, { shift: 7000, shon: 1, beep: 1 }); advance(100);
  live(7100); advance(100);
  check(beeps.length === 1 && beeps[0] === 'Short/Touch', 'rpm rises through 7000 -> one stock touch beep');
  live(7300); advance(100); live(6800); advance(100); live(7100); advance(600);
  check(beeps.length === 1, 'no second beep without falling 300 rpm below the point');
  live(6600); advance(100); live(7050); advance(100);
  check(beeps.length === 2, 'below 6700, then above 7000 again -> second beep');
  live(6000, { beep: 0 }); advance(100); live(7200, { beep: 0 }); advance(600);
  check(beeps.length === 2, 'beep off -> silent');
  live(6000, { shon: 0 }); advance(100); live(7200, { shon: 0 }); advance(600);
  check(beeps.length === 2, 'alert off -> silent');
  live(6000, { live: 0 }); advance(100); live(7200); advance(100);
  check(beeps.length === 2, 'no beep right after values that were not live');
  // plan B: drag the mark on ENGINE to 3,000 rpm; saved on release
  vm.runInContext('CMUMETERS.page = 1', ctx);
  live(1000, { shift: 7000, shon: 1, beep: 1 }); advance(3100); live(1000, { shift: 7000, shon: 1, beep: 1 });
  const mx = 24 + 7000 / 8000 * 752, x3 = 24 + 3000 / 8000 * 752;
  L.mousedown({ clientX: mx, clientY: 90 }); L.mousemove({ clientX: (mx + x3) / 2, clientY: 92 });
  L.mousemove({ clientX: x3 + 3, clientY: 95 });
  calls.fillText.length = 0; advance(40);
  check(calls.fillText.indexOf('SHIFT BEEP') >= 0 && calls.fillText.indexOf('3,000') >= 0 && calls.fillText.indexOf('RPM') < 0,
        'while dragging, the value takes the rpm readout\'s place (nothing drawn over THROTTLE)');
  L.mouseup({ clientX: x3 + 3, clientY: 95 });
  check(ws.sent[ws.sent.length - 1] === '{"set":1,"shift":3000}' && t.model.cfg.shift === 3000, 'drag the mark to 3,000 -> saved');
  calls.fillText.length = 0; advance(40);
  check(calls.fillText.indexOf('RPM') >= 0 && calls.fillText.indexOf('SHIFT BEEP') < 0, 'released: the rpm readout is back');
  check(vm.runInContext('CMUMETERS.page', ctx) === 1, 'dragging the mark does not swipe the page');
  // a drag whose moves never arrived (press on the mark, release 200 px away): still a drag, saved, no
  // panel (codex 2026-11-25: the panel opened and nothing was saved)
  const mx3 = 24 + 3000 / 8000 * 752, x5 = 24 + 5000 / 8000 * 752;
  L.mousedown({ clientX: mx3, clientY: 90 }); L.mouseup({ clientX: x5, clientY: 90 });
  check(t.panel === false && ws.sent[ws.sent.length - 1] === '{"set":1,"shift":5000}' && t.model.cfg.shift === 5000,
        `drag without move events: saved at the release (${ws.sent[ws.sent.length - 1]}), no panel (${t.panel})`);
  L.mousedown({ clientX: x5, clientY: 90 }); L.mouseup({ clientX: mx3, clientY: 90 });
  check(t.model.cfg.shift === 3000 && t.panel === false, 'and back to 3,000 the same way');
  live(1000, { shift: 7000 }); advance(50);
  check(t.model.cfg.shift === 3000, 'the local change wins over an old echo for a while');
  // plan A: tap the mark -> panel; + and the knob change it; BEEP toggles; outside closes
  const m3 = 24 + 3000 / 8000 * 752;
  touch(m3, 90, m3, 90);
  check(t.panel === true, 'tap on the mark opens the panel');
  touch(560, 130, 560, 130);
  check(t.model.cfg.shift === 3100 && ws.sent[ws.sent.length - 1] === '{"set":1,"shift":3100}', 'panel + -> 3,100');
  check(t.handleControllerEvent('ccw') === 'consumed' && t.model.cfg.shift === 3000, 'knob in the panel: -100');
  touch(280, 245, 280, 245);
  check(t.model.cfg.beep === 0 && t.model.cfg.shon === 0 && ws.sent[ws.sent.length - 1] === '{"set":1,"shon":0,"beep":0}',
        'panel SHIFT BEEP -> off (one switch: mark, beep and flash)');
  calls.fillText.length = 0; advance(40);
  check(calls.fillText.indexOf('SHIFT BEEP') >= 0 && calls.fillText.indexOf('SHIFT BEEP OFF') >= 0 && calls.fillText.indexOf('ALERT ON') < 0,
        'panel drawn with one SHIFT BEEP switch');
  touch(60, 300, 60, 300);
  check(t.panel === false && vm.runInContext('CMUMETERS.page', ctx) === 1, 'tap outside closes the panel');
  // knob press on ENGINE opens the panel, press again closes it
  check(t.handleControllerEvent('selectStart') === 'consumed' && t.handleControllerEvent('select') === 'consumed' && t.panel === true,
        'knob press on ENGINE opens the panel');
  t.handleControllerEvent('selectStart'); t.handleControllerEvent('select');
  check(t.panel === false, 'knob press in the panel closes it');
  // rpm scale: LINEAR / AUTO / TRACK buttons in the panel; AUTO is TRACK from a 5,000 shift point
  t.panel = true;
  touch(550, 362, 550, 362);
  check(t.model.cfg.scale === 2 && ws.sent[ws.sent.length - 1] === '{"set":1,"scale":2}', 'panel TRACK -> scale 2 sent');
  t.panel = false; calls.fillText.length = 0; advance(40);
  check(calls.fillText.indexOf('TRACK') >= 0, 'TRACK scale drawn');
  t.model.setCfg('shift', 7200);
  check(Math.abs(t._markX() - (24 + (0.2 + 0.8 * 3200 / 4000) * 752)) < 0.01, 'mark 7,200 placed on the TRACK scale (84 %)');
  t.model.setCfg('scale', 0); t.model.setCfg('shift', 3000);
  check(!t._track(), 'AUTO with a 3,000 shift point: LINEAR');
  t.model.setCfg('shift', 5000);
  check(t._track(), 'AUTO with a 5,000 shift point: TRACK');
  t.model.setCfg('shon', 0); t.model.setCfg('beep', 0); calls.fillText.length = 0;
  L.mousedown({ clientX: t._markX(), clientY: 90 }); L.mousemove({ clientX: t._markX() - 60, clientY: 90 }); L.mouseup({ clientX: t._markX() - 60, clientY: 90 });
  check(t.model.cfg.shift === 5000, 'shift beep off: no mark to drag');
  check(Math.abs(t._xRpm(t._rpmX(6300)) - 6300) < 0.01 && Math.abs(t._xRpm(t._rpmX(2500)) - 2500) < 0.01, 'TRACK x <-> rpm round trip');
  // AUTO: a drag from 5,100 to 4,900 keeps the TRACK mapping until released (no jump to another value)
  t.model.setCfg('shift', 5100); t.model.setCfg('shon', 1); t.model.setCfg('beep', 1);
  const x51 = t._rpmX(5100), x49 = t._rpmX(4900);
  L.mousedown({ clientX: x51, clientY: 90 }); L.mousemove({ clientX: x49, clientY: 92 }); L.mouseup({ clientX: x49, clientY: 92 });
  check(t.model.cfg.shift === 4900 && !t._track(), 'AUTO drag 5,100 -> 4,900 saves 4,900, then LINEAR');
  t.model.setCfg('scale', 1); t._send({ scale: 1 }); t.model.setCfg('shift', 3000); t._send({ shift: 3000 });
  // plan A by holding the bar
  L.mousedown({ clientX: 120, clientY: 90 }); advance(1100); L.mouseup({ clientX: 120, clientY: 90 });
  check(t.panel === true, 'hold the rpm bar 1 s -> panel');
  check(vm.runInContext('CMUMETERS.interceptBack()', ctx) === true && t.panel === false, 'BACK (via the hook) closes the panel');
  check(vm.runInContext('CMUMETERS.interceptBack()', ctx) === false, 'BACK without a panel is not intercepted');
  // knob long press (selectStart ... 1 s ... select): beep on/off on any page; its release is not a press
  vm.runInContext('CMUMETERS.page = 0', ctx);
  const hold = (ms) => { t.handleControllerEvent('selectStart'); advance(ms); t.handleControllerEvent('selectStart'); return t.handleControllerEvent('select'); };
  t.model.setCfg('shon', 0); t.model.setCfg('beep', 0);
  t.model.gmax[0] = 0.5;
  check(hold(1100) === 'consumed' && t.model.cfg.beep === 1 && t.model.cfg.shon === 1, 'knob held 1.1 s -> shift beep on');
  check(t.model.gmax[0] === 0.5, 'the release after a hold does not clear MAX');
  hold(1100);
  calls.fillText.length = 0; redraw(); advance(40);
  check(t.model.cfg.beep === 0 && calls.fillText.indexOf('SHIFT BEEP OFF') >= 0, 'second hold -> beep off, shown');
  hold(4000);
  check(t.model.cfg.beep === 1 && t.model.gmax[0] === 0.5, 'a 4 s hold toggles once and still keeps MAX');
  hold(200);
  check(t.model.cfg.beep === 1 && t.model.gmax[0] === 0, 'a short press is a press: MAX cleared, beep unchanged');
  // a change while the daemon is unreachable waits and goes out on reconnect
  ws.readyState = 0;
  const nsent = ws.sent.length;
  hold(1100);
  check(ws.sent.length === nsent && t.model.cfg.beep === 0, 'offline: beep off kept locally, nothing sent');
  advance(3500); live(1000, { shift: 7000, shon: 1, beep: 1 });
  check(t.model.cfg.beep === 0, 'offline: an old echo does not undo it');
  ws.readyState = 1; ws.onopen && ws.onopen();
  check(ws.sent[ws.sent.length - 1] === '{"set":1,"shon":0,"beep":0}', 'reconnected: the pending change is sent');
  hold(1100);   // beep on again
  // a gap in the data is not a rise: 6,000, 5 s nothing, 7,200 -> no beep
  advance(3500); beeps.length = 0;
  live(6000); advance(5000); live(7200); advance(100);
  check(beeps.length === 0, 'rpm before and after a data gap is not a rise');
  live(6800); advance(100); live(7100); advance(100);
  check(beeps.length === 1, 'first rise after a gap: 6,800 then 7,100 beeps (no 300 rpm needed the first time)');
  advance(3500); live(1000, { shift: 7000, shon: 1, beep: 1 });
  check(t.model.cfg.shift === 7000, 'after 3 s the daemon setting is used again');
  // FUEL (design/meters_next_mockup.html B4): values once a second from the daemon, CUT with every frame
  {
    vm.runInContext('CMUMETERS.page = 4', ctx);
    const ink = '#e8ecea', good = '#7fcf8f', faint = '#5c6461', dim = '#7d8783';
    const near = (a, b) => Math.abs(a - b) < 0.05;
    const draw = () => {   // one frame on its own
      advance(40);
      calls.fillText.length = 0; calls.fillRect.length = 0; calls.rectStyle.length = 0; calls.textStyle.length = 0;
      t.model.step(); t._draw();
    };
    t.model.fuel = null;
    feed(Object.assign({}, full, { cut: 0 })); draw();
    check(['FUEL', 'DRIVE AVG', 'INSTANT', 'TOTAL AVG', 'USED', 'CUT', 'TIME', 'DISTANCE', '5 min', '1 min · km/L', '−60', '−30', 'now']
          .every((k) => calls.fillText.indexOf(k) >= 0), 'FUEL: title, labels, tiles and the chart axis');
    check(calls.fillText.filter((k) => k === '--').length === 7 && calls.fillText.indexOf(' km/L') < 0 && calls.fillText.filter((k) => k === 'DRIVE').length === 1,
          'FUEL without values: seven "--" (no units), no DRIVE legend in the chart');
    const bars = [11.2, 12.5, 9.8, 14.1, 15.6, 16.2, 15.9, 17.0, 16.4, 13.2, 8.7, 7.9, 10.5, 12.8, 14.6, 15.1, 18.3, 27.5, 17.2, 16.0,
                  14.4, 13.6, 12.1, 11.4, 9.6, 13.8, 15.2, 16.8, 16.1, 16.4];
    const msg = { fuel: 1, up: 2730, avg: 13.43, inst: 15.81, total: 12.6, used: 2.523, cutpct: 10.4, dist: 33.812, bars,
                  coarse: [null, null, null, 9.4, 12.2, 13.5] };
    feed(msg); draw();
    check(['13.4', '15.8', '12.6', '2.52', '10', '0:45', '33.8'].every((k) => calls.fillText.indexOf(k) >= 0) &&
          calls.fillText.filter((k) => k === ' km/L').length === 3 && calls.fillText.indexOf(' L') >= 0 && calls.fillText.indexOf(' %') >= 0 &&
          calls.fillText.indexOf(' km') >= 0, 'FUEL values: DRIVE AVG, INSTANT, TOTAL AVG, USED, CUT %, TIME h:mm, DISTANCE with units');
    feed(Object.assign({}, msg, { avg: 14.39 })); draw();
    check(calls.fillText.indexOf('14.3') >= 0 && calls.fillText.indexOf('14.4') < 0, 'DRIVE AVG cut to 0.1 like the Fuel Efficiency Monitor: 14.39 shows 14.3');
    feed(msg); draw();
    const pitch = (776 - 484) / 30;
    const barRects = calls.fillRect.map((r, i) => [r, calls.rectStyle[i]]).filter(([r]) => near(r[2], pitch - 3));
    check(barRects.length === 33 && barRects.filter(([, c]) => c === faint).length === 4 && barRects[32][1] === faint &&
          near(barRects[32][0][0], 484 + 29 * pitch + 1.5) && near(barRects[0][0][0], 484 - 6 * pitch + 3 * pitch + 1.5),
          `chart: 3 five-minute bars (dimmer) and 30 one-minute bars, one pitch, the current minute lighter (${barRects.length})`);
    // scale: 27.5 is the highest -> 0-30 km/L; the DRIVE AVG line dashed at 13.43
    const y = (v, max) => 214 - 130 * v / max;
    const tall = barRects.find(([r]) => near(r[0], 484 + 17 * pitch + 1.5));
    check(tall && near(tall[0][1], y(27.5, 30)), 'chart scale 0-30 when a bar reaches 27.5');
    check(calls.fillRect.filter((r) => r[3] === 2 && r[2] <= 6 && near(r[1], y(13.43, 30) - 1)).length >= 30, 'DRIVE AVG dashed across the chart');
    const top = vm.runInContext('cmuFuelTop', ctx);
    check(top({ avg: 13.4, bars: [20.1], coarse: [] }) === 25 && top({ avg: 23.4, bars: [33.5], coarse: [null] }) === 40 &&
          top({ avg: 24, bars: [], coarse: [] }) === 30, 'chart top: 25, else steps of 5 with room over the highest bar or line');
    // INSTANT: white bar to 15.8 of 30, DRIVE tick at 13.4, TOTAL triangle at 12.6
    const bx = (v) => 24 + 536 * v / 30;
    check(calls.fillRect.some((r, i) => r[0] === 24 && r[1] === 290 && near(r[2], bx(15.81) - 24) && calls.rectStyle[i] === ink),
          'INSTANT bar filled to 15.8 of 30 km/L');
    check(calls.fillRect.some((r, i) => near(r[0], bx(13.43) - 1) && r[1] === 282 && r[2] === 2 && r[3] === 42 && calls.rectStyle[i] === ink),
          'white DRIVE AVG tick on the INSTANT bar');
    feed(Object.assign({}, msg, { inst: 45 })); draw();
    check(calls.fillRect.some((r) => r[0] === 24 && r[1] === 290 && r[2] === 536) && calls.fillText.indexOf('45.0') >= 0,
          'INSTANT above 30: the bar is full, the number is not clamped');
    // CUT: the bar full green, green "CUT" in the readout's place (the tile label is the other "CUT")
    feed(Object.assign({}, full, { cut: 1 })); draw();
    check(calls.fillRect.some((r, i) => r[0] === 24 && r[1] === 290 && r[2] === 536 && calls.rectStyle[i] === good) &&
          calls.fillText.filter((k) => k === 'CUT').length === 2 && calls.textStyle[calls.fillText.indexOf('CUT')] === good &&
          calls.fillText.indexOf('45.0') < 0, 'fuel cut: INSTANT bar full green, readout "CUT" only');
    feed(Object.assign({}, full, { cut: 0 })); draw();
    check(calls.fillText.filter((k) => k === 'CUT').length === 1 && calls.fillText.indexOf('45.0') >= 0, 'cut over: the number is back');
    // stopped: INSTANT "--", the bar empty, DRIVE tick and TOTAL kept
    feed(Object.assign({}, msg, { inst: null })); draw();
    check(!calls.fillRect.some((r, i) => r[1] === 290 && r[0] === 24 && calls.rectStyle[i] === ink) &&
          calls.fillRect.some((r) => near(r[0], bx(13.43) - 1) && r[1] === 282) && calls.fillText.indexOf('12.6') >= 0 &&
          calls.fillText.filter((k) => k === '--').length === 1, 'stopped: INSTANT "--", empty bar, DRIVE tick and TOTAL stay');
    // the TOTAL marker never covers a label: the one under it is left out
    feed(Object.assign({}, msg, { total: 24 })); draw();
    check(calls.fillText.filter((k) => k === 'DRIVE').length === 1 && calls.fillText.indexOf('INSTANT') >= 0 && calls.fillText.indexOf('TOTAL') >= 0,
          'TOTAL AVG 24: the DRIVE legend under the marker is left out');
    feed(Object.assign({}, msg, { total: 29 })); draw();
    check(calls.fillText.indexOf('TOTAL') < 0 && calls.fillText.filter((k) => k === 'DRIVE').length === 2, 'TOTAL AVG 29: the TOTAL legend is left out');
    feed(Object.assign({}, msg, { total: 3 })); draw();
    check(calls.fillText.indexOf('INSTANT') < 0 && calls.fillText.indexOf('TOTAL') >= 0, 'TOTAL AVG 3: the INSTANT label is left out');
    feed(msg); draw();
    check(calls.fillText.indexOf('INSTANT') >= 0 && calls.fillText.indexOf('TOTAL') >= 0 && calls.fillText.filter((k) => k === 'DRIVE').length === 2,
          'TOTAL AVG 12.6: all labels');
    // a long drive: TIME in h:mm
    feed(Object.assign({}, msg, { up: 5430 })); draw();
    check(calls.fillText.indexOf('1:30') >= 0, 'TIME 5,430 s -> 1:30');
    check(vm.runInContext('cmuHm(59)', ctx) === '0:00' && vm.runInContext('cmuHm(36000)', ctx) === '10:00' && vm.runInContext('cmuHm(null)', ctx) === '--',
          'h:mm format');
    // the daemon stops sending: "--" after 3 s, the frames' CUT does not matter
    advance(3100); feed(Object.assign({}, full, { cut: 0 })); draw();
    check(calls.fillText.filter((k) => k === '--').length === 7, 'no FUEL message for 3 s -> "--"');
    check(calls.errors === 0, 'FUEL draws only finite numbers');
    // knob: rotate to the neighbours, press does nothing here
    check(t.handleControllerEvent('selectStart') === 'consumed' && t.handleControllerEvent('select') === 'consumed' &&
          vm.runInContext('CMUMETERS.page', ctx) === 4, 'knob press on FUEL: nothing changes');
    t.handleControllerEvent('cw');
    check(vm.runInContext('CMUMETERS.page', ctx) === 5, 'FUEL -> QUIET');
    t.handleControllerEvent('ccw'); t.handleControllerEvent('ccw');
    check(vm.runInContext('CMUMETERS.page', ctx) === 3, 'FUEL <- VITALS');
    // QUIET draws no page dots: their places do nothing there (codex 2026-11-25: invisible targets);
    // swipe, knob and BACK still work
    vm.runInContext('CMUMETERS.page = 5', ctx);
    touch(350, 462, 350, 462); touch(370, 462, 370, 462);   // where DRIVE's and ENGINE's dots are on the other pages
    check(vm.runInContext('CMUMETERS.page', ctx) === 5, 'QUIET: taps where the page dots are elsewhere do not change the page');
    goBack.length = 0; touch(50, 460, 52, 458);
    check(goBack.length === 1, 'QUIET: BACK still works');
    touch(300, 240, 520, 230, 200);
    check(vm.runInContext('CMUMETERS.page', ctx) === 4, 'QUIET: a swipe still changes the page');
    vm.runInContext('CMUMETERS.page = 0', ctx);
    void dim;
  }
  // ---------- a frame is painted only when it would look different ----------
  {
    const K = vm.runInContext('CMUMETERS', ctx);
    const base = Object.assign({}, full, { rpm: 3000, volt: 13.8, cut: 0, shift: 7000, shon: 1, beep: 1, scale: 1 });
    const fuelMsg = { fuel: 1, up: 2730, avg: 13.43, inst: 15.81, total: 12.6, used: 2.523, cutpct: 10.4, dist: 33.812,
                      bars: [11.2, 12.5, 9.8], coarse: [null, 9.4, 12.2] };
    let dt = (t.model.tr.slot + 10) * 100, sec = 0;   // the daemon's clock (TRACE slots); seconds of FUEL messages
    // the daemon as on the car: a frame every 50 ms (two per 100 ms TRACE slot), the FUEL values once a second
    // ("up" counts on within its minute). hold: the frames stay in one TRACE slot. Returns the paints.
    function run(ms, d, hold) {
      const p0 = paints;
      for (let e = 0; e < ms; e += 50) {
        if (!hold) dt += 50;
        feed(Object.assign({}, d, { t: dt }));
        if (e % 1000 === 0) feed(Object.assign({}, fuelMsg, { up: fuelMsg.up + (sec++ % 25) }));
        advance(50);
      }
      return paints - p0;
    }
    const afterPaint = (d, hold) => { let n = 0; while (run(50, d, hold) === 0 && n++ < 100) { /* to the next repaint */ } };
    calls.fillRect.length = 0; calls.rectStyle.length = 0;
    advance(3100); t.panel = false;   // local settings follow the daemon again
    // (1) steady data: only the 2 s repaint is left, on every page; (2) a change is painted by the next frame
    const changes = { DRIVE: [{ brk: 60 }, 20], ENGINE: [{ rpm: 6000 }, 20], VITALS: [{ ct: 97 }, 270], FUEL: [{ cut: 1 }, 20], QUIET: [{ rpm: 6000 }, 20] };
    for (const name of Object.keys(changes)) {
      K.page = K.PAGES.indexOf(name);
      run(2500, base);                               // settled: the easing, the G trail (1.5 s), the numbers
      const f0 = turns, n10 = run(10000, base), fr = turns - f0;
      afterPaint(base);
      const n19 = run(1900, base);
      check(n10 >= 4 && n10 <= 6 && n19 === 0 && fr > 500,
            `${name}: steady data -> ${n10} paints in 10 s (${fr} frames): only the 2 s repaint, none in the 1.9 s after one`);
      const p0 = paints; paintLog = [];
      feed(Object.assign({}, base, changes[name][0], { t: dt })); advance(changes[name][1]);
      check(paints > p0, `${name}: a change (${JSON.stringify(changes[name][0])}) is painted within ${changes[name][1]} ms`);
      if (name === 'VITALS') check(paintLog[paintLog.length - 1].text.indexOf('97') >= 0, 'VITALS: the new number is on the screen (numbers change 4 times a second)');
      paintLog = null;
    }
    // FUEL: the once-a-second message paints when what it shows changed
    K.page = 4; run(2500, base); afterPaint(base);
    let p1 = paints; paintLog = [];
    feed(Object.assign({}, fuelMsg, { up: fuelMsg.up + 29 })); advance(20);
    const sameMinute = paints - p1;
    feed(Object.assign({}, fuelMsg, { up: fuelMsg.up + 30 })); advance(20);
    check(sameMinute === 0 && paints === p1 + 1 && paintLog[0].text.indexOf('0:46') >= 0, 'FUEL: a message that shows the same paints nothing; the next minute (0:46) is painted at once');
    p1 = paints; fuelMsg.inst = 9.94; feed(fuelMsg); advance(20);
    check(paints === p1 + 1 && paintLog[1].text.indexOf('9.9') >= 0, 'FUEL: a new INSTANT value is painted by the next frame');
    p1 = paints; advance(3100);
    check(paints > p1 && paintLog[paintLog.length - 1].text.filter((x) => x === '--').length === 7, 'FUEL: no message for 3 s -> "--" is painted without any input');
    paintLog = null;
    // stale data ("--") appears on time with nothing arriving
    K.page = 3; run(2500, base); afterPaint(base);
    p1 = paints; paintLog = []; advance(900);
    check(paints > p1 && paintLog[paintLog.length - 1].text.indexOf('--') >= 0 && paintLog[paintLog.length - 1].text.indexOf('92') < 0,
          'VITALS: the data stops -> "--" within 0.9 s (600 ms + the numbers\' 250 ms)');
    paintLog = null;
    // (3) QUIET shift flash: 250 ms amber, 250 ms the bar, each change painted by the next frame, nothing between
    K.page = 5; run(1000, Object.assign({}, base, { rpm: 7250 }));
    paintLog = []; run(2000, Object.assign({}, base, { rpm: 7250 }));
    const blk = paintLog.map((e) => Math.floor(e.at / 250));
    check(paintLog.length >= 7 && paintLog.length <= 9 && paintLog.every((e, i) => e.amber === (blk[i] % 2 === 0) && e.at % 250 < 17 && (i === 0 || blk[i] === blk[i - 1] + 1)),
          `QUIET at the shift point: one paint per 250 ms flash step (${paintLog.length} in 2 s), amber and bar in turn, none missed`);
    paintLog = []; run(1000, base);
    const fl = paintLog.length; afterPaint(base);
    check(fl > 0 && !paintLog[fl - 1].amber && paintLog.slice(1).every((e) => !e.amber) && run(1900, base) === 0, 'below the shift point: the flash ends with the next frame, then no paints');
    // (3) the toast: painted when it comes, not while it stays, painted away when its 1.5 s end
    K.page = 3; run(2500, base); afterPaint(base);
    paintLog = []; const tt0 = clock; t._toast('SHIFT BEEP ON');
    const shown = run(1450, base), gone = run(100, base), after = run(1000, base);
    check(shown === 1 && paintLog[0].at - tt0 <= 16 && paintLog[0].text.indexOf('SHIFT BEEP ON') >= 0, 'toast: painted by the next frame, then not again while it shows');
    check(gone === 1 && paintLog[1].at > tt0 + 1500 && paintLog[1].at <= tt0 + 1517 && paintLog[1].text.indexOf('SHIFT BEEP ON') < 0 && after === 0,
          `toast: painted away ${paintLog[1].at - tt0} ms after it came (1.5 s), with nothing else changing`);
    // (4) a page change, the panel, the socket opening again
    paintLog = []; p1 = paints; t.handleControllerEvent('cw'); advance(20);
    check(paints === p1 + 1 && paintLog[0].text.indexOf('DRIVE AVG') >= 0, 'a page change is painted by the next frame');
    K.page = 1; run(2500, base); afterPaint(base);
    paintLog = []; t.handleControllerEvent('selectStart'); t.handleControllerEvent('select'); run(50, base);
    t.handleControllerEvent('cw'); run(50, base);
    check(paintLog.length === 2 && paintLog[0].text.indexOf('RPM SCALE') >= 0 && paintLog[1].text.indexOf('7,100') >= 0, 'the panel opening and a setting changed in it are painted');
    vm.runInContext('CMUMETERS.interceptBack()', ctx); run(50, base);
    check(paintLog.length === 3 && paintLog[2].text.indexOf('RPM SCALE') < 0, 'the panel closing (BACK) is painted');
    t._setShift(7000, true); run(2500, base); afterPaint(base);
    p1 = paints; ws.onopen(); const reopened = run(50, base);
    check(reopened === 1 && run(1000, base) === 0, 'the socket opening again paints the next frame, whatever the data');
    paintLog = null;
    // (5) TRACE: one paint per new 100 ms sample (two frames each), not per frame; none without a new sample
    K.page = 2; K.traceSec = 10; run(2500, base);
    let f1 = turns; let n = run(2000, base);
    check(n >= 19 && n <= 21 && turns - f1 > 100, `TRACE: ${n} paints for 20 new samples in 2 s (${turns - f1} frames)`);
    p1 = paints; t.handleControllerEvent('selectStart'); t.handleControllerEvent('select'); advance(20);
    check(K.traceSec === 20 && paints === p1 + 1, 'TRACE: another window is painted by the next frame');
    K.traceSec = 10; run(1000, base, true); afterPaint(base, true);
    check(run(1900, base, true) === 0, 'TRACE: frames without a new sample or a changed value paint nothing');
    advance(700); f1 = turns; p1 = paints; advance(2000);
    check(paints - p1 >= 19 && paints - p1 <= 22, `TRACE: the data stops -> "now" still moves on, a paint per 100 ms (${paints - p1} in 2 s, ${turns - f1} frames)`);
    dt = (t.model.traceEnd() + 10) * 100;
    // (6) the 10 s report: fps = loop turns a second (as before, when every turn painted), paints = frames painted
    function toReport(d) {   // a frame of data and one loop turn at a time, up to the next report
      const sent = ws.sent.length;
      for (let i = 0; ws.sent.length === sent && i < 2000; i++) { dt += 16; feed(Object.assign({}, base, d(i), { t: dt })); advance(16); }
      return JSON.parse(ws.sent[ws.sent.length - 1]);
    }
    K.page = 5; toReport(() => ({}));
    p1 = paints; f1 = turns; let r = toReport(() => ({}));
    check(r.page === 'QUIET' && r.paints === paints - p1 && r.paints <= 6 && Math.abs(r.fps - (turns - f1) / 10) < 0.2 && r.fps > 50 && r.paint_ms === 0 && r.draw_ms === 0,
          `report on a steady page: fps ${r.fps} (loop turns), paints ${r.paints} in 10 s`);
    K.page = 1; p1 = paints; f1 = turns;
    r = toReport((i) => ({ rpm: 1000 + 300 * Math.abs(i % 40 - 20) }));   // the rpm sweeps up and down
    check(r.page === 'ENGINE' && r.paints === paints - p1 && r.paints > 0.8 * (turns - f1) && Math.abs(r.fps - (turns - f1) / 10) < 0.2,
          `report with the rpm moving: paints ${r.paints} of ${turns - f1} frames`);
    // the frame's clock: time passing between the signature and the drawing is not seen by the drawing
    {
      K.page = 5; run(200, base);
      const sig0 = t._sig, draw0 = t._draw; let atSig = 0, atDraw = 0;
      t._sig = function () { const s = sig0.call(this); atSig = this.model.now(); clock += 7; return s; };
      t._draw = function () { atDraw = this.model.now(); draw0.call(this); };
      redraw(); advance(16);
      t._sig = sig0; t._draw = draw0;
      check(atSig > 0 && atDraw === atSig && t.model.now() === clock, 'one clock value for the signature and the drawing of a frame; the real clock outside frames');
    }
    // the signature has everything the drawing shows: frames with the same signature are the same drawing
    // calls (positions within a pixel). Random pages, settings and time steps; data that changes one value
    // at a time, with a jitter below what the screen shows (some values sit where the shown number rounds
    // either way). The calls are recorded from canvases of their own; a TRACE frame is compared with the
    // frame before it, plot cache included (its rpm axis remembers earlier plots).
    {
      const rec = [], plot = [];
      const recorder = (to, isPlot) => new Proxy({}, {
        get(o, k) {
          if (k in o) return o[k];
          if (k === 'measureText') return (x) => ({ width: String(x).length * 80 });
          return function () { if (isPlot && k === 'clearRect') to.length = 0; to.push([k].concat(Array.from(arguments))); };
        },
        set(o, k, v) { o[k] = v; to.push(['=' + k, v]); return true; } });
      const realCtx = t.ctx;
      t.ctx = recorder(rec); t._trCanvas = {}; t._trCtx = recorder(plot, true); t._trKey = undefined;
      function picture() {   // one frame as _loop runs it: [signature, drawing calls]
        t._frameT = clock; t.model.step();
        const sig = s0sig.call(t);
        rec.length = 0; t._draw(); t._frameT = 0; paints--;
        // G trail points under the dot cannot be seen: left out (each is alpha, beginPath, arc r = 5, fillStyle, fill)
        const dot = rec.find((c) => c[0] === 'arc' && c[3] === 14), out = [];
        for (let i = 0; i < rec.length; i++) {
          const a = rec[i + 2];
          if (dot && rec[i][0] === '=globalAlpha' && a && a[0] === 'arc' && a[3] === 5 &&
              Math.round(a[1]) === Math.round(dot[1]) && Math.round(a[2]) === Math.round(dot[2])) { i += 4; continue; }
          out.push(rec[i]);
        }
        return [sig, K.page === 2 ? out.concat(plot) : out];
      }
      const same = (a, b) => a.length === b.length && a.every((c, i) => c.length === b[i].length && c.every((x, j) => {
        const y = b[i][j];
        return typeof x === 'number' && typeof y === 'number' ? Math.abs(x - y) <= (c[0] === '=globalAlpha' ? 1e-9 : 1) : x === y;
      }));
      let seed = 20261110;
      const rnd = () => { seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0; return seed / 4294967296; };
      const pick = (a) => a[Math.floor(rnd() * a.length)];
      const jit = (v, j) => (v === null ? null : v + (rnd() - 0.5) * j);
      const vals = { rpm: [null, 900, 3000, 3025, 7250], thr: [null, 0, 49.5, 94], brk: [0, 12.5, 124], ay: [null, 0, 0.47, 0.48], ax: [0, -0.3, -0.31],
                     v: [null, 0, 64.5], gear: [null, 0, 4, -1], ct: [null, 40, 70, 92.5, 106, 110, 121, 125], it: [null, 30, 30.5], ot: [21, 20.5, -3],
                     volt: [null, 11.7, 11.85, 13.8], cut: [0, 1] };
      const fvals = { avg: [13.43, 14.39, null], inst: [15.81, 9.94, null], total: [12.6, 24, null], used: [2.523, 3.1], cutpct: [10.4, 55], dist: [33.812, 40.2],
                      bars: [[11.2, 12.5, 9.8], [11.2, 12.5, 30.5]], coarse: [[null, 9.4, 12.2], [5, 9.4, 12.2]], up: [2730, 5430] };
      const seen = new Map(), hits = {};
      let bad = 0, firstBad = '', st = base, fm = fuelMsg, last = ['', null], k;
      for (let it = 0; it < 12000; it++) {
        const x = rnd(), pg = K.PAGES[K.page];
        if (x < 0.05) K.page = Math.floor(rnd() * 6);
        else if (x < 0.17) { k = pick(Object.keys(vals)); st = Object.assign({}, st, { [k]: pick(vals[k]) }); }
        else if (x < 0.23) { k = pick(Object.keys(fvals)); fm = Object.assign({}, fm, { [k]: pick(fvals[k]) }); }
        else if (x < 0.27) t.panel = pg === 'ENGINE' && !t.panel;
        else if (x < 0.29) t._toast(pick(['SHIFT BEEP ON', 'SHIFT BEEP OFF']));
        else if (x < 0.31) t.model.setCfg('shift', pick([3000, 5200, 7000]));
        else if (x < 0.33) t.model.setCfg('scale', pick([0, 1, 2]));
        else if (x < 0.35) { k = pick([0, 1]); t.model.setCfg('shon', k); t.model.setCfg('beep', k); }
        else if (x < 0.38) t.drag = pg === 'ENGINE' && rnd() < 0.5 ? { moved: rnd() < 0.5, track: rnd() < 0.5 } : null;
        else if (x < 0.40) K.traceSec = pick([10, 20, 60]);
        else if (x < 0.41) t.model.resetMax();
        else if (x < 0.44) clock += pick([700, 1600, 3100]);   // long enough for the data, the toast or FUEL to run out
        if (K.page !== 1) { t.panel = false; t.drag = null; }
        if (rnd() < 0.85) {
          if (K.page !== 2 || rnd() < 0.5) dt += 100;   // TRACE: also frames within one slot (no new sample)
          feed(Object.assign({}, st, { t: dt, rpm: jit(st.rpm, 4), thr: jit(st.thr, 0.1), brk: jit(st.brk, 0.1), ay: jit(st.ay, 0.004), ax: jit(st.ax, 0.004),
                                       v: jit(st.v, 0.4), ct: jit(st.ct, 0.4), it: jit(st.it, 0.4), ot: jit(st.ot, 0.4), volt: jit(st.volt, 0.04),
                                       shift: t.model.cfg.shift, shon: t.model.cfg.shon, beep: t.model.cfg.beep, scale: t.model.cfg.scale }));
          if (rnd() < 0.3) feed(Object.assign({}, fm, { up: fm.up + Math.floor(rnd() * 20) }));
        }
        clock += pick([16, 16, 40, 90]);
        const now = picture(), name = K.PAGES[K.page], old = name === 'TRACE' ? (last[0] === now[0] ? last[1] : null) : seen.get(now[0]);
        last = now;
        if (!old) { seen.set(now[0], now[1]); continue; }
        hits[name] = (hits[name] || 0) + 1;
        if (!same(old, now[1])) { bad++; firstBad = firstBad || now[0]; }
      }
      check(bad === 0, `same signature -> same drawing calls (${bad} differ${firstBad ? ', first: ' + firstBad : ''})`);
      check(K.PAGES.every((pg) => hits[pg] >= 100), 'and every page was compared often enough: ' + JSON.stringify(hits));
      t.ctx = realCtx; t._trCanvas = undefined; t._trCtx = undefined; t._trKey = undefined; t._trAxis = undefined;
      t.panel = false; t.drag = null; t.toast = null; K.traceSec = 10; K.page = 0;
    }
    clock += 3100; dt = (t.model.traceEnd() + 10) * 100;
    run(2500, base); afterPaint(base);   // DRIVE, steady, just painted (for the socket closing below)
  }
  // reconnect after the daemon goes away, nothing after cleanUp
  { const pc = paints; ws.onclose(); advance(20); check(paints === pc + 1, 'the socket closing paints the next frame'); }
  advance(2100);
  check(sockets.length === 2, 'reconnects 2 s after the socket closes');
  t.cleanUp();
  const n = sockets.length; advance(5000);
  check(sockets[n - 1].closed && sockets.length === n, 'cleanUp closes the socket and stops reconnecting');
  calls.fillText.length = 0; advance(1000);
  check(calls.fillText.length === 0, 'cleanUp stops drawing');
  // a change made offline survives closing the screen and goes out from the next one
  calls.fillText.length = 0;
  const t1 = new T('_cmumeters', el(), 'tmpl1b', {});
  check(calls.fillText.indexOf('DRIVE') >= 0 && calls.fillText.indexOf('\u2039 BACK') >= 0, 'shown again (a new template): the first frame is painted');
  const ws1 = sockets[sockets.length - 1]; ws1.readyState = 0;
  t1.handleControllerEvent('selectStart'); advance(1100); t1.handleControllerEvent('select');
  const wanted = t1.model.cfg.beep;
  t1.cleanUp();
  const t2 = new T('_cmumeters', el(), 'tmpl2', {});
  check(t2.model.cfg.beep === wanted, 'reopened: the unsent change is still shown');
  const ws2 = sockets[sockets.length - 1]; ws2.onopen && ws2.onopen();
  check(ws2.sent[ws2.sent.length - 1] === '{"set":1,"shon":' + wanted + ',"beep":' + wanted + '}', 'reopened: the unsent change is sent');
  t2.cleanUp();
  // only the unsent setting is kept: the others follow the daemon at once
  const t3 = new T('_cmumeters', el(), 'tmpl3', {});
  const ws3 = sockets[sockets.length - 1]; ws3.readyState = 0;
  t3.model.setCfg('shift', 5000); t3._send({ shift: 5000 });
  t3.cleanUp();
  const t4 = new T('_cmumeters', el(), 'tmpl4', {});
  const ws4 = sockets[sockets.length - 1]; ws4.readyState = 0;
  ws4.onmessage({ data: JSON.stringify(Object.assign({}, full, { shift: 7000, shon: 0, beep: 0 })) });
  check(t4.model.cfg.shift === 5000 && t4.model.cfg.shon === 0 && t4.model.cfg.beep === 0,
        'reopened with an unsent shift: shift kept, alert/beep off taken from the daemon at once');
  t4.cleanUp();
}

// ---------- off-screen drawing: TRACE plot layer, DRIVE / TRACE static background, DRIVE paint cap ----------
// Each page runs in a context of its own (CMUMETERS.gfx outlives a screen) with canvases of its own: calls
// counted per canvas, texts and marks recorded with their places, a pixel model of each canvas's top-left
// 8 x 8 corner (enough for the check at opening: fillRect, translate, clip, drawImage, getImageData) and
// failures injected per call. pixels: 'ok' (read back right), 'none' (not readable, as the mock above),
// 'wrong' (a copy with a negative offset draws nothing).
function K_page(e, page) { e.K.page = e.K.PAGES.indexOf(page); }   // the page switched while the screen is open
function meters(opts) {
  opts = opts || {};
  let clock = 9000000;
  const timers = [], sockets = [], canvases = [];
  const rgb = (s) => { const m = /^#([0-9a-f]{6})$/i.exec(String(s)); return m ? [0, 2, 4].map((i) => parseInt(m[1].substr(i, 2), 16)) : [9, 9, 9]; };
  function Ctx(cv) {
    Object.assign(this, { cv, n: {}, ops: [], px: new Map(), tx: 0, ty: 0, clipR: null, stack: [], path: [],
      fillStyle: '#000000', strokeStyle: '#000000', font: '10px sans-serif', textAlign: 'start', globalAlpha: 1 });
  }
  const P = Ctx.prototype;
  P.count = function (k, args) {
    this.n[k] = (this.n[k] || 0) + 1;
    for (const a of args) if (typeof a === 'number' && !isFinite(a)) this.n.nonFinite = (this.n.nonFinite || 0) + 1;
    if (opts.throwOn && (!opts.atOpen || env.opening) && opts.throwOn(k, args, this)) { const e = new Error('injected'); e.name = 'InjectedError'; throw e; }
  };
  P.paint = function (x, y, w, h, col) {   // device pixels of the 8 x 8 corner inside the clip
    for (let py = 0; py < 8; py++) for (let px = 0; px < 8; px++) {
      if (px + 0.5 < x || px + 0.5 > x + w || py + 0.5 < y || py + 0.5 > y + h) continue;
      const c = this.clipR;
      if (c && (px + 0.5 < c[0] || px + 0.5 > c[0] + c[2] || py + 0.5 < c[1] || py + 0.5 > c[1] + c[3])) continue;
      if (col) this.px.set(px + ',' + py, col); else this.px.delete(px + ',' + py);
    }
  };
  // an off-screen canvas's ops start again where it is filled or cleared whole (its current content)
  const anew = (c, x, y, w, h) => { if (!c.cv.screen && x === 0 && y === 0 && w === 800 && h === 480) c.ops = []; };
  P.fillRect = function (x, y, w, h) { this.count('fillRect', arguments); anew(this, x, y, w, h); this.ops.push(['rect', x, y, w, h, this.fillStyle]); this.paint(x + this.tx, y + this.ty, w, h, rgb(this.fillStyle)); };
  P.clearRect = function (x, y, w, h) { this.count('clearRect', arguments); anew(this, x, y, w, h); this.ops.push(['clear', x, y, w, h]); this.paint(x + this.tx, y + this.ty, w, h, null); };
  P.strokeRect = function () { this.count('strokeRect', arguments); };
  P.fillText = function (s, x, y) { this.count('fillText', arguments); this.ops.push(['text', s, x, y, this.fillStyle, this.font, this.textAlign]); };
  P.measureText = function (s) { return { width: String(s).length * 8 }; };
  P.beginPath = function () { this.count('beginPath', arguments); this.path = []; };
  P.moveTo = function () { this.count('moveTo', arguments); };
  P.lineTo = function () { this.count('lineTo', arguments); };
  P.rect = function (x, y, w, h) { this.count('rect', arguments); this.path.push([x + this.tx, y + this.ty, w, h]); };
  P.arc = function (x, y, r) { this.count('arc', arguments); this.ops.push(['arc', x, y, r, this.globalAlpha]); };
  P.closePath = function () { this.count('closePath', arguments); };
  P.fill = function () { this.count('fill', arguments); };
  P.stroke = function () { this.count('stroke', arguments); };
  P.clip = function () { this.count('clip', arguments); const r = this.path[this.path.length - 1]; if (r) this.clipR = r; };
  P.save = function () { this.count('save', arguments); this.stack.push([this.tx, this.ty, this.clipR]); };
  P.restore = function () { this.count('restore', arguments); const s = this.stack.pop(); if (s) [this.tx, this.ty, this.clipR] = s; };
  P.translate = function (x, y) { this.count('translate', arguments); this.tx += x; this.ty += y; };
  P.drawImage = function (src) {
    const a = Array.from(arguments).slice(1);
    this.count('drawImage', arguments);
    this.n['drawImage' + (a.length + 1)] = (this.n['drawImage' + (a.length + 1)] || 0) + 1;
    this.ops.push(['image', src, a]);
    const s = src.ctx2d;
    if (!s || (opts.pixels === 'wrong' && a.length === 2 && a[0] < 0)) return;
    const [sx, sy, sw, sh, dx, dy] = a.length === 2 ? [0, 0, 8, 8, a[0], a[1]] : a.length === 8 ? a : [0, 0, 8, 8, a[0], a[1]];
    for (const [k, col] of Array.from(s.px)) {
      const [x, y] = k.split(',').map(Number);
      if (x < sx || x >= sx + sw || y < sy || y >= sy + sh) continue;
      this.paint(x - sx + dx + this.tx, y - sy + dy + this.ty, 1, 1, col);
    }
  };
  P.getImageData = function (x, y, w, h) {
    this.count('getImageData', arguments);
    if (opts.pixels === 'none') return undefined;
    const data = [];
    for (let j = 0; j < h; j++) for (let i = 0; i < w; i++) { const c = this.px.get((x + i) + ',' + (y + j)); data.push(c ? c[0] : 0, c ? c[1] : 0, c ? c[2] : 0, c ? 255 : 0); }
    return { data };
  };
  function el() {
    return { children: [], style: {}, listeners: {}, className: '', id: '', appendChild(c) { this.children.push(c); },
      addEventListener(t, f) { this.listeners[t] = f; }, removeEventListener(t) { delete this.listeners[t]; },
      getBoundingClientRect() { return { left: 0, top: 0, width: 800, height: 480 }; } };
  }
  const doc = { createElement(tag) {
    const e = el();
    if (tag !== 'canvas') return e;
    if (opts.noCreate && canvases.length >= 1) throw new Error('no canvas');
    canvases.push(e);
    e.getContext = () => { if (opts.noContext && canvases.indexOf(e) > 0) return null; return (e.ctx2d = e.ctx2d || new Ctx(e)); };
    return e;
  } };
  function FakeWs(url) { this.url = url; this.readyState = 1; this.sent = []; sockets.push(this); }
  FakeWs.prototype.send = function (s) { this.sent.push(s); };
  FakeWs.prototype.close = function () {};
  const ctx = { document: doc, WebSocket: FakeWs, JSON, Math, isFinite, String, log: { addSrcFile() {}, info() {}, debug() {} },
    framework: { registerTmpltLoaded() {}, sendEventToMmui() {}, common: { beep() {} } },
    setTimeout(f, ms) { timers.push({ f, at: clock + ms }); return timers.length; },
    clearTimeout() {}, Date: function () { return { getTime: () => clock }; } };
  ctx.window = ctx;
  vm.createContext(ctx);
  vm.runInContext(fs.readFileSync(path.join(ROOT, 'templates/CmuMeters/js/CmuMetersTmplt.js'), 'utf8'), ctx);
  const K = vm.runInContext('CMUMETERS', ctx), T = vm.runInContext('CmuMetersTmplt', ctx);
  if (opts.gfx) Object.assign(K.gfx, opts.gfx);
  const g0 = T.prototype._gfxOpen;   // atOpen: failures injected only into the check when the screen opens
  T.prototype._gfxOpen = function () { env.opening = true; try { return g0.apply(this, arguments); } finally { env.opening = false; } };
  const env = { K, ctx, canvases, sockets, now: () => clock, dt: 4000000, i: 0, paints: [], wholes: 0 };
  env.advance = function (ms) {
    const end = clock + ms;
    for (;;) {
      let due = null;
      for (const x of timers) if (x.f && x.at <= end && (!due || x.at < due.at)) due = x;
      if (!due) break;
      clock = Math.max(clock, due.at);
      const f = due.f; due.f = null; f();
    }
    clock = end;
    for (let k = timers.length - 1; k >= 0; k--) if (!timers[k].f) timers.splice(k, 1);
  };
  env.open = function (page, sec) {
    K.page = K.PAGES.indexOf(page); if (sec) K.traceSec = sec;
    const screen0 = canvases.length;
    const t = new T('_cmumeters', el(), 'tm', {});
    canvases[screen0].screen = true;
    env.t = t; env.screen = canvases[screen0].ctx2d; env.ws = sockets[sockets.length - 1];
    const d0 = t._draw, l0 = t._traceLanes;
    t._draw = function () {   // the screen's calls of each paint, and the static background's and the cached plot's content
      env.screen.ops = [];
      d0.call(this);
      env.paints.push({ at: clock, ops: env.screen.ops, bg: this._bg && this._bg.canvas ? this._bg.canvas.ctx2d.ops.slice() : null,
                        cache: this._trCtx && this._trCtx.ops ? this._trCtx.ops.slice() : null, gfx: Object.assign({}, K.gfx) });
    };
    t._traceLanes = function (c, d, n, G, from, off, xa, part, direct) {   // whole drawings of the plot layer
      if (!part && !direct) env.wholes++;
      return l0.apply(this, arguments);
    };
    return t;
  };
  // the daemon: a drive (rpm, pedals and G move all the time) every 50 ms, slots of 100 ms; the history first
  env.sample = (i) => ({ rpm: 2600 + 900 * Math.sin(i / 9) + (i % 3) * 7, thr: 30 + 25 * Math.sin(i / 7), brk: i % 60 < 15 ? 20 + (i % 15) : 0,
                         ay: 0.4 * Math.sin(i / 20), ax: -0.3 * Math.sin(i / 13), v: 60 + 10 * Math.sin(i / 50) });
  env.hist = function () {
    const hx = (v) => ('0' + Math.max(0, Math.min(254, Math.round(v))).toString(16)).slice(-2), th = [], bh = [], rh = [];
    for (let s = 0; s < 600; s++) { const x = env.sample(s * 2); th.push(hx(x.thr)); bh.push(hx(x.brk)); rh.push(hx(x.rpm / 50)); }
    env.ws.onmessage({ data: JSON.stringify({ hist: 1, slot: Math.floor(env.dt / 100), ms: 100, thr: th.join(''), brk: bh.join(''), rpm: rh.join('') }) });
  };
  env.frame = function (extra) {
    env.dt += 50; const x = env.sample(env.i++);
    env.ws.onmessage({ data: JSON.stringify(Object.assign({ t: env.dt, smdb: 1, live: 1, gear: 3, ct: 90, it: 30, ot: 18, volt: 13.9, cut: 0,
                                                             shift: 7000, shon: 1, beep: 1, scale: 0, win: K.traceSec }, x, extra || {})) });
  };
  env.drive = function (ms, extra) { for (let e = 0; e < ms; e += 50) { env.frame(extra); env.advance(50); } };
  env.live = () => canvases.filter((c) => !c.screen && c.width > 0 && c.height > 0);
  env.bytes = () => env.live().reduce((s, c) => s + 4 * c.width * c.height, 0);
  env.pts = () => canvases.reduce((s, c) => s + (c.ctx2d ? (c.ctx2d.n.moveTo || 0) + (c.ctx2d.n.lineTo || 0) : 0), 0);
  env.texts = (p) => p.ops.filter((o) => o[0] === 'text').map((o) => o[1]);
  env.report = () => { const r = env.ws.sent.filter((s) => /^\{"fps"/.test(s)); return r[r.length - 1]; };
  return env;
}
{
  // (a) the check when the screen opens
  const KB = (w, h) => 4 * w * h;
  let e = meters({ pixels: 'ok' }); e.open('DRIVE');
  check(e.K.gfx.TRACE === null && e.K.gfx.DRIVE === null && e.K.gfx.checked === true && e.t._gfxName('TRACE') === 'layer',
        `opening check: the copy read back right -> off-screen path ("layer") (${JSON.stringify(e.K.gfx)})`);
  // made when a page first needs them (codex 2026-11-25: 3.2 MB made and unused on the other pages)
  check(e.live().length === 1 && e.bytes() === KB(800, 480),
        `off-screen canvases on DRIVE: one 800 x 480 background (${e.bytes()} bytes); the check's three 4 x 2 canvases freed`);
  e.frame(); K_page(e, 'TRACE'); e.advance(50);
  check(e.live().length === 3 && e.bytes() === KB(800, 480) + 2 * KB(622, 344),
        `off-screen canvases once TRACE is shown: the background and two 622 x 344 plot layers = ${e.bytes()} bytes`);
  e = meters({ pixels: 'ok' }); e.open('FUEL'); e.frame(); e.advance(500);
  check(e.live().length === 0 && e.K.gfx.checked === true, `FUEL: the check runs, no off-screen canvas is made (${e.live().length})`);
  e = meters({ pixels: 'ok' }); e.open('DRIVE');
  e = meters({ pixels: 'none' }); e.open('DRIVE');
  check(e.K.gfx.TRACE === null && e.K.gfx.DRIVE === null && e.K.gfx.checked === false && e.t._gfxName('TRACE') === 'layer/unchecked',
        'opening check: pixels not readable -> off-screen path on exceptions only ("layer/unchecked")');
  // every way the check can fail: the page draws straight onto the screen from the first frame
  const opens = [['wrong', { pixels: 'wrong' }, 'pixel'], ['no canvas', { noCreate: true }, 'create'], ['no 2d context', { noContext: true }, 'create'],
                 ['drawImage throws', { throwOn: (k) => k === 'drawImage' }, 'test'], ['translate throws', { throwOn: (k) => k === 'translate' }, 'test'],
                 ['clip throws', { throwOn: (k) => k === 'clip' }, 'test'], ['9-argument drawImage throws', { throwOn: (k, a) => k === 'drawImage' && a.length === 9 }, 'test'],
                 ['negative-offset drawImage throws', { throwOn: (k, a) => k === 'drawImage' && a.length === 3 && a[1] < 0 }, 'test'],
                 ['getImageData throws', { throwOn: (k) => k === 'getImageData' }, null]];
  for (const [what, o, why] of opens) {
    e = meters(Object.assign({ pixels: 'ok', atOpen: true }, o)); e.open('TRACE', 60); e.hist(); e.drive(1000);
    const p = e.paints[e.paints.length - 1], tx = e.texts(p);
    const direct = tx.indexOf('TRACE') >= 0 && tx.indexOf('PEAK') >= 0 && tx.indexOf('now') >= 0 && tx.indexOf('‹ BACK') >= 0 &&
                   p.ops[0][0] === 'rect' && p.ops[0][3] === 800 && e.screen.n.nonFinite === undefined;
    if (why === null) {   // not readable: accepted on exceptions only
      check(e.K.gfx.TRACE === null && e.K.gfx.checked === false && !direct, `opening check, ${what}: pixels not checked, the off-screen path stays`);
      continue;
    }
    e.drive(10000);
    check(e.K.gfx.TRACE === why && e.K.gfx.DRIVE === why && e.live().length <= 1 && direct &&
          (e.t._trCtx ? e.t._trCtx.n.lineTo > 0 : true) && /"gfx":"direct\/[a-z]+","whole":\d+\}$/.test(e.report()) && e.report().indexOf('direct/' + why) > 0,
          `opening check, ${what}: both pages draw straight onto the screen (gfx ${e.K.gfx.TRACE}), the frame is whole, reported (${e.report()})`);
  }
  // a gfx failure is kept while the GUI runs: the next screen does not try again (and makes no canvases for it)
  e = meters({ pixels: 'wrong' }); e.open('DRIVE'); e.t.cleanUp(); e.open('DRIVE');
  check(e.K.gfx.DRIVE === 'pixel' && e.live().length === 0, 'a page that fell back stays on the direct drawing when the screen opens again (no canvases made)');
}
{
  // (b) an exception on the off-screen path later: that page goes to the direct drawing for good, and the very
  // frame that failed is painted that way (never a blank or stale frame); the other page keeps its path
  const cases = [['TRACE', 'translate (a whole layer)', (k) => k === 'translate'],
                 ['TRACE', 'clip (the newest slots)', (k, a, c) => k === 'clip' && c.cv.width === 622],
                 ['TRACE', 'negative-offset drawImage (the shift)', (k, a) => k === 'drawImage' && a.length === 3 && a[1] < 0],
                 ['TRACE', '9-argument drawImage (layer to screen)', (k, a) => k === 'drawImage' && a.length === 9 && a[0].width === 622],
                 ['TRACE', 'clip on the screen (the labels)', (k, a, c) => k === 'clip' && c.cv.screen],
                 ['DRIVE', 'drawImage of the static background', (k, a, c) => k === 'drawImage' && c.cv.screen && a.length === 3],
                 ['DRIVE', 'drawing into the static background', (k, a, c) => k === 'fillText' && c.cv.width === 800 && !c.cv.screen]];
  for (const [page, what, inject] of cases) {
    let armed = false;
    const e = meters({ pixels: 'ok', throwOn: (k, a, c) => armed && inject(k, a, c) });
    e.open(page === 'TRACE' ? 'DRIVE' : 'TRACE', 20); e.hist(); e.drive(2000);   // the other page first, on its own path
    const other = page === 'TRACE' ? 'DRIVE' : 'TRACE';
    const n1 = e.paints.length;
    armed = true; e.K.page = e.K.PAGES.indexOf(page); e.drive(2400);
    const all = e.paints.slice(n1), f = all.findIndex((x) => x.gfx[page]), p = all[f], ps = all.slice(f + 1), tx = p ? e.texts(p) : [];
    // the frame that failed: painted again straight onto the screen in the same paint (background, title, BACK)
    const lastFill = p ? p.ops.map((o) => o[0] === 'rect' && o[3] === 800 && o[4] === 480).lastIndexOf(true) : -1;
    const whole = lastFill >= 0 && p.ops.slice(lastFill).some((o) => o[0] === 'text' && o[1] === page) && tx.indexOf('‹ BACK') >= 0;
    check(f >= 0 && e.K.gfx[page] === 'error:InjectedError' && e.K.gfx[other] === null && whole && ps.length >= 10 &&
          all.slice(0, f).every((x) => x.ops[0][0] === 'image') &&
          ps.every((x) => x.ops[0][0] === 'rect' && e.texts(x).indexOf(page) >= 0 && !x.ops.some((o) => o[0] === 'image' && o[1].width === 622)),
          `${page}: ${what} throws -> the failing frame is painted directly in the same paint, then direct for good (${e.K.gfx[page]}, ${ps.length} paints after), ${other} unchanged`);
    if (page === 'TRACE') {
      const vals = new Set(ps.map((x) => e.texts(x).filter((s) => / %$/.test(s)).join()));
      check(!e.t._trL && e.t._trCtx && e.t._trCtx.n.lineTo > 0 && vals.size > 3, `TRACE after the failure: plot layers freed, the cached plot drawn, the numbers still move (${vals.size} throttle values)`);
    }
    armed = false;
    e.K.page = e.K.PAGES.indexOf(other); e.drive(500);
    const q = e.paints[e.paints.length - 1];
    check(q.ops.some((o) => o[0] === 'image' && o[1].width === 800), `${page} failed: ${other} still uses its static background`);
    e.K.page = e.K.PAGES.indexOf(page); e.drive(10500);
    check(e.report().indexOf('"gfx":"direct/error:InjectedError"') > 0, page + ' report names the fallback: ' + e.report());
  }
}
{
  // (c) TRACE in steady scrolling: path points per paint against a whole drawing, and a whole drawing on each trigger
  for (const sec of [10, 20, 60]) {
    const e = meters({ pixels: 'ok' }); e.open('TRACE', sec); e.hist(); e.drive(3000);
    const w0 = e.wholes, p0 = e.pts(), n0 = e.paints.length;
    e.drive(20000);
    const per = (e.pts() - p0) / (e.paints.length - n0), wholes = e.wholes - w0;
    const cnt = {}, counter = new Proxy({}, { get(o, k) { return k in o ? o[k] : function () { cnt[k] = (cnt[k] || 0) + 1; }; }, set(o, k, v) { o[k] = v; return true; } });
    const ax = Object.assign({}, e.t._trAxis); e.t._tracePlot(counter, sec, e.t.model.traceEnd()); e.t._trAxis = ax;
    const full = (cnt.moveTo || 0) + (cnt.lineTo || 0);
    // the newest part: the slots from the last-but-one drawn back by 3.75 px, the new ones (1-2 per paint) and the
    // brake fill's two base points: (3 + ceil(3.75 / px per slot) + 1) x 4 series + 2 = 22 (10 s) to 34 (60 s) points
    check(per <= 40 && per * 4 < full && wholes === 0,
          `TRACE ${sec} s, 20 s of driving: ${per.toFixed(1)} path points per paint (bound 40) against ${full} for a whole drawing, ${wholes} whole drawings`);
  }
  const e = meters({ pixels: 'ok' }); e.open('TRACE', 20); e.hist(); e.drive(3000);
  const whole = (what, act) => { e.drive(6000); const w = e.wholes; act(); check(e.wholes > w, `TRACE layer drawn whole on ${what} (${e.wholes - w})`); };
  whole('another window', () => { e.t.handleControllerEvent('selectStart'); e.t.handleControllerEvent('select'); e.drive(200); });
  whole('another rpm axis', () => e.drive(300, { rpm: 7400 }));
  whole('a history loaded', () => { e.hist(); e.drive(100); });
  whole('a gap in the data (500 ms without frames: 4 empty slots)', () => { e.dt += 500; e.drive(200); });
  whole('stopped data ("now" runs ahead)', () => { e.advance(1500); });
  { e.drive(6000); e.advance(1500); const w = e.wholes; e.drive(200);
    check(e.wholes > w, `TRACE layer drawn whole on data again after a stop (a step back) (${e.wholes - w})`); }
  whole('more than 10 new slots at once (back from another page)', () => { e.K.page = 0; e.drive(2000); e.K.page = 2; e.drive(100); });
  e.drive(6000); const w1 = e.wholes; e.drive(5000);
  check(e.wholes === w1, 'and none while it scrolls on steadily');
  e.drive(10000);
  check(/"page":"TRACE","win":\d+,"paints":\d+,"paint_ms":[0-9.]+,"gfx":"layer","whole":\d+\}$/.test(e.report()), 'TRACE report: drawing path and whole drawings (' + e.report() + ')');
}
{
  // (d) DRIVE: the static background drawn once; at most one paint per 50 ms between data frames, and every
  // data frame painted at the next loop turn as before (bars, dot and numbers as often as data comes)
  const run = (gap) => {
    const e = meters({ pixels: 'ok' }); e.K.PAINT_GAP_MS = gap; e.open('DRIVE'); e.drive(2000);
    const n0 = e.paints.length, frames = [];
    for (let k = 0; k < 200; k++) { frames.push(e.now()); e.frame(); e.advance(50); }
    return { e, frames, ps: e.paints.slice(n0) };
  };
  const A = run(50), B = run(0);
  const bgc = A.e.canvases.filter((c) => c.width === 800 && !c.screen)[0].ctx2d;
  check(bgc.n.fillText === 14 && bgc.n.fillRect === 1 && A.ps.every((p) => p.ops[0][0] === 'image' && p.ops[0][1].width === 800) &&
        A.ps.every((p) => e2texts(p).indexOf('LAT') < 0 && e2texts(p).indexOf('DRIVE') < 0),
        `DRIVE: the static background drawn once (${bgc.n.fillText} texts: title, labels, BACK), copied on each of ${A.ps.length} paints, its texts not drawn again`);
  function e2texts(p) { return p.ops.filter((o) => o[0] === 'text').map((o) => o[1]); }
  // (a loop turn due at the very moment a frame comes runs before it: the frame is painted by the next turn)
  const late = A.frames.filter((f) => !A.ps.some((p) => p.at > f && p.at <= f + 16));
  let close = 0;
  for (let k = 1; k < A.ps.length; k++) if (A.ps[k].at - A.ps[k - 1].at < 50 && !A.frames.some((f) => f > A.ps[k - 1].at && f <= A.ps[k].at)) close++;
  check(late.length === 0 && close === 0 && A.ps.length <= A.frames.length + 2,
        `DRIVE paint cap: ${A.ps.length} paints for ${A.frames.length} data frames in 10 s (without the cap ${B.ps.length}), each frame painted within one loop turn, no two paints 50 ms apart without data between`);
  // what is on the screen one loop turn after each frame, to the pixel: the dot, the bars, the numbers
  const marks = (r) => r.frames.map((f) => {
    const p = r.ps.filter((x) => x.at <= f + 16).pop();
    return JSON.stringify(p.ops.filter((o) => o[0] === 'arc' && o[3] === 14).map((o) => [Math.round(o[1]), Math.round(o[2])])
      .concat(p.ops.filter((o) => o[0] === 'rect' && (o[1] === 520 || o[1] === 600)).map((o) => [o[1], Math.round(o[2]), Math.round(o[4]), o[5]]),
              p.ops.filter((o) => o[0] === 'text').map((o) => o.slice(1, 4))));
  });
  const ma = marks(A), mb = marks(B), same = ma.filter((x, k) => x === mb[k]).length;
  check(same === ma.length, `DRIVE: one loop turn after every data frame the screen shows the same dot, bars and numbers (to the pixel) as without the cap (${same} of ${ma.length})`);
  // labels on top again where a maximum reaches them; the page dots and BACK where the dot does
  const e = A.e; e.t.model.resetMax(); e.t.model.gmax[6] = 1.0; e.drive(200);   // sector 6: 90-99 degrees, up = braking
  let p = e.paints[e.paints.length - 1];
  check(e2texts(p).indexOf('BRAKE') >= 0 && e2texts(p).indexOf('ACCEL') < 0 && e2texts(p).indexOf('L') < 0, 'a 1.0 g braking maximum: BRAKE goes on top of it again, the other labels stay on the background');
  e.t.model.gmax[6] = 0.9; e.drive(200); p = e.paints[e.paints.length - 1];
  check(e2texts(p).indexOf('BRAKE') < 0, 'a 0.9 g maximum does not reach the labels');
  e.drive(1000, { ax: 1.15, ay: 0 }); p = e.paints[e.paints.length - 1];
  check(e2texts(p).indexOf('‹ BACK') >= 0 && p.ops.filter((o) => o[0] === 'arc' && o[3] === 4).length === 6, 'the dot at the bottom edge: page dots and BACK go on top of it again');
}
{
  // (e) no canvases pile up over opening and closing the screen
  const e = meters({ pixels: 'ok' });
  let ok = true;
  for (let k = 0; k < 20; k++) {
    e.open(k % 2 ? 'TRACE' : 'DRIVE', 60); e.hist(); e.drive(300);
    if (e.live().length !== (k % 2 ? 3 : 1)) ok = false;
    e.t.cleanUp();
    if (e.live().length !== 0) ok = false;
  }
  check(ok && e.canvases.filter((c) => !c.screen).length === 10 * 6 + 10 * 4, `20 opens and closes: 3 off-screen canvases while TRACE is open, 1 on DRIVE, none left after each close (${e.canvases.length} made, ${e.live().length} alive)`);
}
{
  // (f) the off-screen path against the direct drawing, same input: the same paints and, at each, the same texts
  // in the same places (screen + static background against screen + cached plot); the lanes' pixels are
  // compared offline (cairo replay: at most 0.5 px across, 0.3 px up or down)
  for (const page of ['TRACE10', 'TRACE20', 'TRACE60', 'DRIVE']) {
    const pg = page.replace(/\d+$/, ''), sec = +(page.slice(5)) || 10;
    const run = (gfx) => { const e = meters({ pixels: 'ok', gfx }); e.K.PAINT_GAP_MS = 0; e.open(pg, sec); e.hist(); e.drive(8000); return e; };
    const L = run(null), D = run({ TRACE: 'forced', DRIVE: 'forced' });
    const seen = (p) => {
      const t = (ops, skipBg) => ops.filter((o) => o[0] === 'text').map((o) => [o[1], Math.round(o[2] * 2) / 2, o[3], o[4], o[5], o[6]].join('|'));
      return t(p.ops).concat(p.bg ? t(p.bg) : [], p.cache ? t(p.cache) : []).sort().join('\n');
    };
    let diff = 0;
    for (let k = 0; k < Math.max(L.paints.length, D.paints.length); k++) {
      if (!L.paints[k] || !D.paints[k] || L.paints[k].at !== D.paints[k].at || seen(L.paints[k]) !== seen(D.paints[k])) diff++;
    }
    check(diff === 0 && L.paints.length > 50 && L.K.gfx.TRACE === null && D.K.gfx.TRACE === 'forced',
          `${page}: off-screen path and direct drawing paint at the same moments with the same texts in the same places (${L.paints.length} paints, ${diff} differ)`);
  }
}

{
  const c2 = { log: { addSrcFile() {} }, framework: { registerTmpltLoaded() {} }, window: {}, Math, isFinite, String, JSON };
  vm.createContext(c2);
  vm.runInContext(fs.readFileSync(path.join(ROOT, 'templates/CmuMeters/js/CmuMetersTmplt.js'), 'utf8'), c2);
  const fmt = vm.runInContext('cmuFmt', c2);
  check(fmt(-0.3, 0) === '0' && fmt(-0.001, 2) === '0.00', 'values that round to zero show without a sign');
  check(fmt(-1.4, 0) === '\u22121' && fmt(-0.3, 2) === '\u22120.30' && fmt(7250, 0) === '7,250' && fmt(null, 0) === '--', 'cmuFmt signs, grouping, no value');
}

console.log(`${fails} failed`);
process.exit(fails ? 1 : 0);
