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
process.exit(bad ? 1 : 0);
