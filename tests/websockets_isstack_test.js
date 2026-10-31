// Offline check for patches/websockets_isstack.py.
// Loads stock and patched Websockets.js into isolated VM contexts with stubs and replays
// the same message sequence through the real MMUI onmessage handler.
// Usage: node websockets_isstack_test.js <stock Websockets.js> <patched Websockets.js>
'use strict';
const fs = require('fs');
const vm = require('vm');

function load(path) {
  const routed = [], errors = [];
  let ws = null;
  const ctx = {
    log: { addSrcFile() {}, debug() {}, info() {}, warn() {}, error(m) { errors.push(String(m)); } },
    guiConfig: { appsdkSocket: {}, mmuiSocket: { uri: 'x', protocol: 'y' }, dbapiSocket: {} },
    framework: { debugMode: true, _restartCMU() {}, _showFatalErrorWink() {} },
    WebSocket: function () { ws = this; },
    setTimeout() {}, setInterval() { return 1; }, Array, String,
    // Opera Presto (the CMU's engine) evidently lets the handler index `rcvData` and read its
    // length (the car logs show the handler reaching line 297). Standard ArrayBuffer does not,
    // so model `new Uint8Array(codes).buffer` as the plain code array. Assumption, stated.
    Uint8Array: function (codes) { this.buffer = codes; },
  };
  vm.createContext(ctx);
  vm.runInContext(fs.readFileSync(path, 'latin1'), ctx, { filename: path });
  const W = vm.runInContext('Websockets', ctx);
  const inst = vm.runInContext('new Websockets()', ctx);
  inst._doRouteMmuiMsg = (m) => routed.push(Array.isArray(m) ? 'ARR:' + m[0] : m);
  inst._openMmui();
  return { ctx, inst, ws, routed, errors, W };
}

// Message = JSON text + one trailing byte carrying the sequence counter.
function msg(json, seq) { return { data: json + String.fromCharCode(seq) }; }

function run(path) {
  const t = load(path);
  const thrown = [];
  const send = (m) => { try { t.ws.onmessage(m); } catch (e) { thrown.push(e.constructor.name + ': ' + e.message); } };
  // Sequence designed to reach the _isStack call sites (Websockets.js lines ~260 and ~297):
  // a context change while the wait queue is non-empty with matching seq, then a focusStack.
  const ctxt = '{"msgType":"ctxtChg"}', focus = '{"msgType":"focusStack"}', tran = '{"msgType":"transition"}';
  send(msg(ctxt, 1));          // queue empty -> routed, wait seq = 1
  send(msg(focus, 2));         // seq mismatch -> queued, wait seq = 2
  send(msg(ctxt, 2));          // queue non-empty, seq match -> routed, then _isStack(...)
  send(msg(focus, 2));         // focusStack seq match -> routed, then _isStack("transition", ...)
  send(msg(tran, 2));
  send(msg(ctxt, 3));
  return { routed: t.routed, thrown, queue: t.inst._waitMsgArray.length };
}

const [stockPath, patchedPath] = process.argv.slice(2);
const a = run(stockPath), b = run(patchedPath);
console.log('stock  : thrown=%d routed=%j queue=%d', a.thrown.length, a.routed, a.queue);
console.log('patched: thrown=%d routed=%j queue=%d', b.thrown.length, b.routed, b.queue);
console.log('stock exceptions:', [...new Set(a.thrown)]);
let ok = true;
if (a.thrown.length === 0) { console.log('FAIL: stock did not reproduce the TypeError (scenario does not reach the call sites)'); ok = false; }
if (b.thrown.length !== 0) { console.log('FAIL: patched still throws', b.thrown); ok = false; }
if (JSON.stringify(a.routed) !== JSON.stringify(b.routed)) { console.log('NOTE: routed sequence differs between stock and patched'); }
else console.log('routed sequence identical between stock and patched');
console.log(ok ? 'PASS' : 'FAIL');
process.exit(ok ? 0 : 1);
