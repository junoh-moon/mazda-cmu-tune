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
  const sent = { mmui: [], routed: [], selected: [] };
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
    common: { _contextCategory: { _contextCategoryTable: {} } },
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
  const calls = { fillText: [], errors: 0 };
  const ctx2d = new Proxy({}, { get(t, k) {
    if (k in t) return t[k];
    if (k === 'fillText') return (s) => { if (typeof s !== 'string') calls.errors++; calls.fillText.push(s); };
    return function () { for (const a of arguments) if (typeof a === 'number' && !isFinite(a)) calls.errors++; };
  }, set(t, k, v) { t[k] = v; return true; } });
  const sockets = [];
  function FakeWs(url) { this.url = url; this.readyState = 1; this.sent = []; this.closed = false; sockets.push(this); }
  FakeWs.prototype.send = function (s) { this.sent.push(s); };
  FakeWs.prototype.close = function () { this.closed = true; };
  const doc = { createElement(tag) { const e = el(); if (tag === 'canvas') e.getContext = () => ctx2d; return e; } };
  let registered = null;
  const goBack = [];
  const ctx = {
    document: doc, WebSocket: FakeWs, JSON, Math, isFinite, String,
    log: { addSrcFile() {}, info() {}, debug() {} },
    framework: { registerTmpltLoaded(n) { registered = n; }, sendEventToMmui(a, e) { goBack.push(a + '/' + e); } },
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
  advance(100);
  check(calls.fillText.indexOf('--') >= 0, 'no data yet -> "--"');
  function feed(d) { ws.onmessage({ data: JSON.stringify(d) }); }
  const full = { t: 1, smdb: 1, live: 1, v: 64.21, rpm: 7250, gear: 4, ay: 0.48, ax: -0.3, thr: 94, brk: 12, ct: 92, it: 30, ot: 21, volt: null };
  feed(full); advance(300);
  calls.fillText.length = 0; feed(full); advance(40);
  check(calls.fillText.indexOf('64') >= 0 && calls.fillText.indexOf('0.48') >= 0, 'DRIVE shows speed 64 and LAT 0.48');
  check(calls.fillText.indexOf('−0.30') >= 0, 'LONG -0.30 shown with a minus sign');
  check(t.model.gmax.some((g) => g > 0.4), 'G maximum recorded');
  check(t.model.shown.gx > 0.4 && t.model.shown.gy < -0.2, 'left turn (ay > 0) puts the dot right, braking (ax < 0) puts it up');
  t.handleControllerEvent('select');
  check(t.model.gmax.every((g) => g === 0), 'press clears the G maxima on DRIVE');
  check(t.handleControllerEvent('cw') === 'consumed', 'rotate is consumed');
  calls.fillText.length = 0; feed(full); advance(300);
  check(calls.fillText.indexOf('ENGINE') >= 0 && calls.fillText.indexOf('7,250') >= 0, 'ENGINE page with rpm 7,250');
  check(['0', '1', '2', '3', '4', '5', '6', '7', '8'].every((k) => calls.fillText.indexOf(k) >= 0) && calls.fillText.indexOf('\u00d71000 rpm') >= 0,
        'ENGINE rpm scale: a number every 1000');
  const rc = vm.runInContext('[cmuRpmColor(0), cmuRpmColor(4500), cmuRpmColor(7000), cmuRpmColor(8000)]', ctx);
  check(rc[0] !== rc[1] && rc[1] === 'rgb(232,236,234)' && rc[2] === 'rgb(240,163,58)' && rc[3] === 'rgb(229,72,59)',
        'rpm bar colour runs green, white, amber, red');
  check(calls.fillText.indexOf('94 %') >= 0 && calls.fillText.indexOf('12 %') >= 0, 'throttle and brake percentages');
  t.handleControllerEvent('cw');
  calls.fillText.length = 0; feed(full); advance(300);
  check(calls.fillText.indexOf('VITALS') >= 0 && calls.fillText.indexOf('OK') >= 0, 'VITALS with coolant state OK at 92');
  check(calls.fillText.indexOf('VOLTAGE') >= 0 && calls.fillText.indexOf('--') >= 0, 'VITALS voltage "--" without a value');
  feed(Object.assign({}, full, { volt: 13.75 })); calls.fillText.length = 0; advance(300);
  check(calls.fillText.indexOf('13.8 V') >= 0, 'voltage 13.75 shown as 13.8 V');
  t.handleControllerEvent('cw'); t.handleControllerEvent('cw');
  calls.fillText.length = 0; feed(full); advance(40);
  check(calls.fillText.indexOf('DRIVE') >= 0, 'four pages, then back to DRIVE');
  t.handleControllerEvent('ccw');
  calls.fillText.length = 0; feed(full); advance(40);
  check(calls.fillText.indexOf('64') < 0 && calls.fillText.indexOf('ENGINE') < 0, 'ccw goes back to QUIET (no numbers)');
  t.handleControllerEvent('cw');
  check(t.handleControllerEvent('back') === 'ignored', 'BACK is left to the stock handling');
  // coolant warning with hysteresis
  feed(Object.assign({}, full, { ct: 106 })); calls.fillText.length = 0; advance(40);
  check(calls.fillText.indexOf('COOLANT HOT') >= 0, 'coolant 106 -> warning band');
  feed(Object.assign({}, full, { ct: 104 })); calls.fillText.length = 0; advance(40);
  check(calls.fillText.indexOf('COOLANT HOT') >= 0, 'still on at 104 (clears at 102)');
  feed(Object.assign({}, full, { ct: 101 })); calls.fillText.length = 0; advance(40);
  check(calls.fillText.indexOf('COOLANT HOT') < 0, 'cleared at 101');
  feed(Object.assign({}, full, { ct: 70 })); calls.fillText.length = 0; advance(300);
  check(calls.fillText.indexOf('WARMING') >= 0, 'coolant 70 -> WARMING chip');
  // daemon silent -> everything "--"
  feed(full); advance(50); advance(1000); calls.fillText.length = 0; advance(40);
  check(calls.fillText.indexOf('64') < 0 && calls.fillText.indexOf('--') >= 0, 'no data for 1 s -> "--"');
  // drawing-rate report every 10 s
  const before = ws.sent.length; advance(10500);
  check(ws.sent.length > before && /"fps":[0-9.]+/.test(ws.sent[ws.sent.length - 1]), 'fps reported to the daemon');
  check(calls.errors === 0, 'no non-finite numbers or non-string text drawn');
  // tap a page dot
  const L = parent.children[0].listeners;
  function touch(x0, y0, x1, y1, ms) { L.mousedown({ clientX: x0, clientY: y0 }); clock += ms || 100; L.mouseup({ clientX: x1, clientY: y1 }); }
  touch(410, 462, 410, 462);
  calls.fillText.length = 0; feed(full); advance(40);
  check(calls.fillText.indexOf('VITALS') >= 0, 'tapping the third dot opens VITALS');
  // swipes: left = next page, right = previous; slow drags and vertical moves do nothing
  touch(600, 240, 400, 250, 200);
  check(vm.runInContext('CMUMETERS.page', ctx) === 3, 'swipe left -> next page (QUIET)');
  touch(300, 240, 520, 230, 200);
  check(vm.runInContext('CMUMETERS.page', ctx) === 2, 'swipe right -> previous page (VITALS)');
  touch(600, 240, 400, 250, 1500);
  check(vm.runInContext('CMUMETERS.page', ctx) === 2, 'a slow drag is not a swipe');
  touch(400, 100, 440, 400, 200);
  check(vm.runInContext('CMUMETERS.page', ctx) === 2, 'a vertical move is not a swipe');
  // BACK in the lower left corner, drawn on every page
  calls.fillText.length = 0; advance(40);
  check(calls.fillText.indexOf('\u2039 BACK') >= 0, 'BACK drawn in the corner');
  goBack.length = 0;
  touch(50, 460, 52, 458);
  check(goBack.length === 1 && goBack[0] === 'common/Global.GoBack', 'tapping BACK sends Global.GoBack');
  touch(400, 240, 402, 242);
  check(goBack.length === 1, 'a tap elsewhere does not go back');
  // reconnect after the daemon goes away, nothing after cleanUp
  ws.onclose(); advance(2100);
  check(sockets.length === 2, 'reconnects 2 s after the socket closes');
  t.cleanUp();
  const n = sockets.length; advance(5000);
  check(sockets[n - 1].closed && sockets.length === n, 'cleanUp closes the socket and stops reconnecting');
  calls.fillText.length = 0; advance(1000);
  check(calls.fillText.length === 0, 'cleanUp stops drawing');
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
