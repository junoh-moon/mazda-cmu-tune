// Offline check for patches/systemapp_hide_sources.py: run the real _buildEntertainmentDataList
// (stock and patched) on the real master list from _initEntertainmentDataList.
// Usage: node systemapp_hide_sources_test.js <stock systemApp.js> <patched systemApp.js>
'use strict';
const fs = require('fs');
const vm = require('vm');

const HIDDEN = ['aharadio', 'stitcher', 'pandora', 'satradio', 'xmaudio', 'dab', 'cd', 'dvd', 'tv'];

function extract(src, name) {
  const head = 'systemApp.prototype.' + name + ' = function';
  const s = src.indexOf(head);
  if (s < 0) throw new Error('missing ' + name);
  const e = src.indexOf('\n};', s);
  return src.slice(s, e + 3);
}

function build(path) {
  const src = fs.readFileSync(path, 'latin1');
  const ctx = { log: { debug() {}, info() {}, warn() {}, error() {} }, framework: { localize: { getRegion() { return 'NA'; }, REGIONS: { Japan: 'JP' } } } };
  vm.createContext(ctx);
  vm.runInContext('function systemApp() {}', ctx);
  vm.runInContext(extract(src, '_initEntertainmentDataList'), ctx);
  vm.runInContext(extract(src, '_buildEntertainmentDataList'), ctx);
  const app = vm.runInContext('new systemApp()', ctx);
  app._initEntertainmentDataList();
  // every source visible, as if MMUI had announced all of them
  app._masterEntertainmentDataList.items.forEach((it) => { it.appData.isVisible = true; });
  const list = app._buildEntertainmentDataList().items;
  const shown = list.map((it) => it.appData.appName);
  const texts = list.map((it) => it.text1Id);
  return { app, shown, texts };
}

let bad = 0;
const ok = (c, m) => { console.log((c ? 'ok   ' : 'FAIL ') + m); if (!c) bad++; };
const stock = build(process.argv[2]);
const pat = build(process.argv[3]);
ok(HIDDEN.every((n) => stock.shown.includes(n)), 'stock shows every source when visible');
ok(HIDDEN.every((n) => !pat.shown.includes(n)), 'patched hides ' + HIDDEN.join(','));
const kept = stock.shown.filter((n) => !HIDDEN.includes(n));
ok(JSON.stringify(pat.shown) === JSON.stringify(kept), 'patched keeps the others in order: ' + kept.join(','));
['fmradio', 'amradio', 'btaudio', 'androidauto', 'auxin'].forEach((n) => ok(pat.shown.includes(n), 'still shown: ' + n));
['UsbAudioA', 'UsbAudioB'].forEach((t) => ok(pat.texts.includes(t), 'still shown: ' + t));
ok(pat.app._masterEntertainmentDataList.items.length === stock.app._masterEntertainmentDataList.items.length,
  'master list unchanged (USB/CarPlay/AA index arithmetic intact)');
ok(pat.app._USB1EntIndex === stock.app._USB1EntIndex && pat.app._USB2EntIndex === stock.app._USB2EntIndex,
  'USB indexes unchanged');

// NA 74.00.324A: StatusMenuVisible can change the initially hidden HD Traffic entry.
// Run the stock list builders and the real Meters hook on both sides of the comparison.
function applications(file, config) {
  const src = fs.readFileSync(file, 'latin1');
  const ctx = {log: {info() {}}, utility: {loadScript() {}}, window: {},
    framework: {getSharedData: () => config, getAppInstance: () => app}};
  vm.createContext(ctx);
  vm.runInContext('function systemApp() {}', ctx);
  for (const method of ['_initApplicationsDataList', '_updateApplicationStructure', '_buildApplicationsDataList'])
    vm.runInContext(extract(src, method), ctx);
  const app = vm.runInContext('new systemApp()', ctx);
  app._initApplicationsDataList();
  app._contextTable = {Applications: {controlProperties: {List2Ctrl: {}}}};
  vm.runInContext(fs.readFileSync(__dirname + '/../meters/gui/_cmumeters/js/cmumetersHook.js', 'utf8'), ctx);
  app._masterApplicationDataList.items.forEach(it => { it.appData.isVisible = true; });
  const master = JSON.stringify(app._masterApplicationDataList);
  function list(ctxtId) {
    app._currentContext = {ctxtId};
    const result = app._buildApplicationsDataList();
    ok(result.itemCount === result.items.length, config + ' ' + ctxtId + ' count matches');
    return result.items.map(it => it.appData);
  }
  const apps = list('Applications'), status = list('VehicleStatusMonitor');
  ok(master === JSON.stringify(app._masterApplicationDataList), config + ' application master stays intact');
  return {apps, status, master, index: app._indexOfVSMApp};
}
for (const config of ['Old', 'New']) {
  const before = applications(process.argv[2], config), after = applications(process.argv[3], config);
  const names = before.apps.map(it => it.appName);
  ok(['hdtrafficimage', 'androidauto', 'carplay', '_cmumeters'].every(n => names.includes(n)),
    config + ' exercises traffic, projection and Meters');
  ok(JSON.stringify(after.apps) === JSON.stringify(before.apps.filter(it => it.appName !== 'hdtrafficimage')),
    config + ' hides only HD Traffic, preserving order and selection events');
  ok(before.master === after.master && before.index === after.index &&
     JSON.stringify(before.status) === JSON.stringify(after.status), config + ' preserves vehicle status and indexes');
}
// Disclaimer: run the real _displayedDisclaimer / _disclaimerTimedout with a fake timer.
function disclaimer(path) {
  const src = fs.readFileSync(path, 'latin1');
  const timers = [], sent = [];
  const ctx = { log: { debug() {} }, Date, setTimeout: (f, ms) => { timers.push(ms); return timers.length; },
    clearTimeout() {}, framework: { sendEventToMmui: (a, e) => sent.push(e) } };
  vm.createContext(ctx);
  vm.runInContext('function systemApp() { this._disclaimerTime = { reset: true, remaining: 0, whenStarted: 0, timeoutId: null }; this.uiaId = "system"; }', ctx);
  ['_displayedDisclaimer', '_disclaimerTimedout'].forEach((n) => vm.runInContext(extract(src, n), ctx));
  const app = vm.runInContext('new systemApp()', ctx);
  app._currentContext = { ctxtId: 'Disclaimer' };
  app._displayedDisclaimer();      // first show
  app._disclaimerTimedout();       // timer fired, screen still there: the stock retry
  return { timers, sent };
}
const ds = disclaimer(process.argv[2]), dp = disclaimer(process.argv[3]);
ok(JSON.stringify(ds.timers) === '[3500,3500]', 'stock disclaimer: 3500 ms, retry 3500 ms');
ok(JSON.stringify(dp.timers) === '[0,1000]', 'patched disclaimer: 0 ms, retry 1000 ms (no resend loop)');
ok(dp.sent.includes('Timeout') && dp.sent.includes('DisposeIntroVideo'), 'patched disclaimer leaves through its own Timeout');

// Disclaimer as logo screen: evaluate the real context table (stock and patched). Every this.X is a
// named stand-in, so X.bind(this) shows which function a hook is bound to.
function contextTable(path) {
  const src = fs.readFileSync(path, 'latin1');
  const s = src.indexOf('    this._contextTable = {\n');
  const e = src.indexOf('    }; // end of this._contextTable object\n', s);
  if (s < 0 || e < 0 || src.indexOf('    this._contextTable = {\n', s + 1) >= 0) throw new Error('context table not found once');
  const app = new Proxy({}, {
    get(t, k) {
      if (!(k in t)) { const f = function () {}; Object.defineProperty(f, 'name', { value: String(k) }); t[k] = f; }
      return t[k];
    },
  });
  const ctx = {};
  vm.createContext(ctx);
  vm.runInContext('(function () {\n' + src.slice(s, e) + '    };\n}).call(app)', Object.assign(ctx, { app }));
  return app._contextTable;
}
// functions by the name they are bound to, so tables compare as JSON
const plain = (v) => JSON.parse(JSON.stringify(v, (k, x) => (typeof x === 'function' ? 'fn:' + x.name : x)));
const same = (a, b) => JSON.stringify(plain(a)) === JSON.stringify(plain(b));
const ts = contextTable(process.argv[2]), tp = contextTable(process.argv[3]);
const intro = ts.IntroAnimation, dsc = tp.Disclaimer, dst = ts.Disclaimer;
ok(dst.template === 'Dialog3Tmplt' && intro.template === 'NoCtrlTmplt', 'stock: Disclaimer is the Dialog3 warning, IntroAnimation the NoCtrl logo');
ok(dsc.template === intro.template && dsc.hideHomeBtn === intro.hideHomeBtn && same(dsc.properties, intro.properties),
  'patched Disclaimer has exactly the IntroAnimation template, hideHomeBtn and properties');
const hooks = ['displayedFunction', 'noLongerDisplayedFunction', 'contextOutFunction'];
ok(hooks.every((h) => typeof dsc[h] === 'function' && dsc[h].name === dst[h].name), 'Disclaimer hooks bound as in stock: '
  + hooks.map((h) => dsc[h].name.replace('bound ', '')).join(', '));
ok(!('readyFunction' in dsc) && !('readyFunction' in dst), 'no readyFunction (as in stock)');
ok(same(dsc.controlProperties, dst.controlProperties), 'Disclaimer controlProperties kept as in stock (NoCtrlTmplt ignores them)');
ok(JSON.stringify(Object.keys(dsc).sort()) === JSON.stringify(Object.keys(dst).concat(['hideHomeBtn', 'properties']).sort()),
  'Disclaimer keys: stock ones plus hideHomeBtn and properties');
const others = Object.keys(ts).filter((k) => k !== 'Disclaimer');
ok(JSON.stringify(Object.keys(tp)) === JSON.stringify(Object.keys(ts)) && others.every((k) => same(tp[k], ts[k])),
  'every other context (' + others.length + ') unchanged');

// Nothing else in the file changed: a line diff (LCS) of stock and patched must consist of exactly
// the known edits.
function hunks(a, b) {
  const n = a.length, m = b.length, w = m + 1, L = new Uint16Array((n + 1) * w);
  for (let i = n - 1; i >= 0; i--)
    for (let j = m - 1; j >= 0; j--)
      L[i * w + j] = a[i] === b[j] ? L[(i + 1) * w + j + 1] + 1 : Math.max(L[(i + 1) * w + j], L[i * w + j + 1]);
  const out = []; let i = 0, j = 0, cur = null;
  const flush = () => { if (cur) out.push(cur); cur = null; };
  while (i < n || j < m) {
    if (i < n && j < m && a[i] === b[j]) { flush(); i++; j++; }
    else if (j < m && (i === n || L[i * w + j + 1] >= L[(i + 1) * w + j])) { (cur = cur || { at: i + 1, del: [], add: [] }).add.push(b[j++]); }
    else { (cur = cur || { at: i + 1, del: [], add: [] }).del.push(a[i++]); }
  }
  flush();
  return out;
}
const sl = fs.readFileSync(process.argv[2], 'latin1').split('\n'), pl = fs.readFileSync(process.argv[3], 'latin1').split('\n');
const got = hunks(sl, pl);
const want = [
  { del: ['            "template" : "Dialog3Tmplt",'],
    add: ['            // cmu-tune: the "IntroAnimation" logo screen instead of the warning dialog (NoCtrlTmplt does not read controlProperties)']
      .concat(sl.slice(sl.indexOf('        "IntroAnimation" : {') + 1, sl.indexOf('        "IntroAnimation" : {') + 8)) },
  { del: [], add: ['    utility.loadScript("apps/_cmumeters/js/cmumetersHook.js");  // cmu-tune meters'] },
  { del: [], add: ['        if (this._masterApplicationDataList.items[i].appData.appName === "hdtrafficimage") continue;  // cmu-tune'] },
  { del: [], add: ['    var cmutuneHidden = { ' + HIDDEN.map((n) => n + ': true').join(', ') + ' };  // cmu-tune'] },
  { del: ['        if (this._masterEntertainmentDataList.items[i].appData.isVisible)'],
    add: ['        if (this._masterEntertainmentDataList.items[i].appData.isVisible',
      '            && !cmutuneHidden[this._masterEntertainmentDataList.items[i].appData.appName])  // cmu-tune'] },
  { del: ['        this._disclaimerTime.remaining = 3500;'], add: ['        this._disclaimerTime.remaining = 0;  // cmu-tune (was 3500)'] },
  { del: ['        this._disclaimerTime.remaining = 3500;'], add: ['        this._disclaimerTime.remaining = 1000;  // cmu-tune (was 3500)'] },
];
ok(JSON.stringify(got.map((h) => ({ del: h.del, add: h.add }))) === JSON.stringify(want),
  'only the known edits changed the file (' + got.length + ' hunks at stock lines ' + got.map((h) => h.at).join(',') + ')');
const dl = sl.indexOf('        "Disclaimer" : {'), de = sl.indexOf('        }, // end of Disclaimer');
ok(got.length > 0 && got[0].at - 1 > dl && got[0].at - 1 < de, 'the template edit is inside the Disclaimer entry');
process.exit(bad ? 1 : 0);
