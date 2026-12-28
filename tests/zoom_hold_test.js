// Fast-start router hold in the edited GuiFramework.js (item uiprobe Zoom).
// The stock framework is loaded with only the globals it touches at load time;
// the router hook is driven with a fake framework and a controllable clock.
'use strict';
const assert = require('assert').strict;
const fs = require('fs');
const vm = require('vm');
const file = process.argv[2];
const src = fs.readFileSync(file, 'utf8');

assert.ok(src.includes('try { if (cmuZoomHold(this, jsObject)) return; } catch (err)'),
    'the router calls the Zoom hook after the probe receipt and before stock routing');
assert.ok(src.indexOf('cmuUiArrive(this, jsObject)') < src.indexOf('cmuZoomHold(this, jsObject)'),
    'the probe receipt is taken before a message can be held');

let now = 0, seq = 0;
const jobs = new Map();
function later(fn, ms) {
    const id = ++seq;
    jobs.set(id, {fn, due: now + Math.max(0, ms || 0)});
    return id;
}
function cancel(id) { jobs.delete(id); }
function stepTo(limit) {
    while (true) {
        let best = null;
        for (const [id, j] of jobs) if (j.due <= limit && (!best || j.due < best.j.due)) best = {id, j};
        if (!best) break;
        jobs.delete(best.id);
        now = best.j.due;
        best.j.fn();
    }
    now = limit;
}
const logs = [];
const env = {
    log: {addSrcFile() {}, info(m) {logs.push(String(m));}, debug() {}, warn() {}, error() {}},
    window: {},
    setTimeout: later, clearTimeout: cancel,
    Date: class extends Date { static now() { return now; } }
};
vm.createContext(env);
vm.runInContext(src, env, {filename: 'GuiFramework.js'});
for (const fn of ['cmuZoomHold', 'cmuZoomAbort']) assert.equal(typeof env[fn], 'function', fn);

function harness(home) {
    const fw = {
        initGuiCalled: false, _frameworkState: 'idle', _FWK_STATE_IDLE: 'idle',
        _ctx: home ? 'HomeScreen' : 'Other', routed: [], parkedOrder: [],
        getCurrCtxtId() { return this._ctx; }
    };
    fw.routeMmuiMsg = function (m) {
        if (env.cmuZoomHold(fw, m)) return;
        if (m && m.msgType === 'ctxtChg' && m.uiaId === 'system' && m.ctxtId === 'HomeScreen') this._ctx = 'HomeScreen';
        if (m && m.msgType === 'ctxtChg' && m.uiaId !== 'system') this._ctx = m.ctxtId;
        this.routed.push(m);
    };
    fw.send = m => fw.routeMmuiMsg(m);
    fw.names = () => fw.routed.map(m => m.name || (m.msgType + ':' + (m.uiaId || '') + ':' + (m.ctxtId || '')));
    return fw;
}

// Phase 0: before initGui every message passes through untouched.
{
    const fw = harness(false);
    const m = {msgType: 'msg', uiaId: 'btaudio', msgId: 'boot'};
    fw.send(m);
    assert.deepEqual(fw.routed, [m]);
    assert.equal(fw._cmuZoomState, undefined);
}

// HomeScreen first: non-allowed data is held, unrelated non-idle navigation is
// dropped while HomeScreen is loading, and both replay only when needed.
{
    const fw = harness(false);
    fw.initGuiCalled = true;
    fw.send({msgType: 'ctxtChg', uiaId: 'vdt', ctxtId: 'DriveChart', name: 'drop-vdt'});
    fw.send({msgType: 'focusStack', appIdList: [{id: 'btaudio'}], name: 'drop-bt'});
    fw.send({msgType: 'msg', uiaId: 'btaudio', name: 'bt-1'});
    fw.send({msgType: 'msg', uiaId: 'vdt', name: 'vdt-data'});
    fw.send({msgType: 'msg', uiaId: 'system', name: 'sys-1'});
    fw.send({msgType: 'transition', enabled: true, name: 'transition'});
    assert.deepEqual(fw.names(), ['sys-1', 'transition']);
    stepTo(100);
    fw.send({msgType: 'ctxtChg', uiaId: 'system', ctxtId: 'HomeScreen', name: 'home'});
    assert.deepEqual(fw.names(), ['sys-1', 'transition', 'home']);
    // Home context updates in the harness after the stock route; release waits 1 s stable.
    stepTo(1250);
    assert.deepEqual(fw.names(), ['sys-1', 'transition', 'home']);
    // Live traffic after release flushes older held data for the same app first.
    fw.send({msgType: 'msg', uiaId: 'btaudio', name: 'live-bt'});
    assert.deepEqual(fw.names(), ['sys-1', 'transition', 'home', 'bt-1', 'live-bt']);
    fw.send({msgType: 'msg', uiaId: 'radio', name: 'live-radio'});
    // Lazy vdt data stays parked until vdt is actually opened.
    stepTo(1400);
    assert.deepEqual(fw.names(), ['sys-1', 'transition', 'home', 'bt-1', 'live-bt', 'live-radio']);
    fw.send({msgType: 'ctxtChg', uiaId: 'vdt', ctxtId: 'DriveChart', name: 'open-vdt'});
    assert.deepEqual(fw.names().slice(-2), ['vdt-data', 'open-vdt']);
    assert.ok(!fw.routed.some(m => m.name === 'drop-vdt' || m.name === 'drop-bt'),
        'normal HomeScreen release does not replay dropped navigation');
    assert.ok(logs.some(l => l.includes('cmuZoom release home')));
}

// A user navigation after HomeScreen was seen releases the hold at once.
{
    const fw = harness(false);
    fw.initGuiCalled = true;
    fw.send({msgType: 'msg', uiaId: 'radio', name: 'radio-1'});
    fw.send({msgType: 'ctxtChg', uiaId: 'system', ctxtId: 'HomeScreen', name: 'home'});
    fw.send({msgType: 'focusStack', appIdList: [{id: 'vdt'}], name: 'user-open'});
    assert.deepEqual(fw.names(), ['home', 'user-open']);
    // The held radio msg replays on the next drain tick.
    stepTo(now + 100);
    assert.ok(fw.routed.some(m => m.name === 'radio-1'));
}

// Fail-safe: if HomeScreen never appears, dropped and held messages replay in
// arrival order after 30 s and stock UI is restored.
{
    const fw = harness(false);
    fw.initGuiCalled = true;
    fw.send({msgType: 'msg', uiaId: 'radio', name: 'held-1'});
    fw.send({msgType: 'ctxtChg', uiaId: 'btaudio', ctxtId: 'NowPlaying', name: 'drop-1'});
    fw.send({msgType: 'msg', uiaId: 'radio', name: 'held-2'});
    assert.deepEqual(fw.names(), []);
    stepTo(31000);
    stepTo(now + 1000);
    assert.deepEqual(fw.routed.map(m => m.name), ['held-1', 'drop-1', 'held-2']);
    assert.ok(logs.some(l => l.includes('cmuZoom release no-home')));
}

// Fail-safe: HomeScreen seen but never idle/displayed within 12 s releases and
// restores held messages.
{
    const fw = harness(false);
    fw.initGuiCalled = true;
    fw.send({msgType: 'msg', uiaId: 'radio', name: 'held'});
    fw._frameworkState = 'busy';
    fw.send({msgType: 'ctxtChg', uiaId: 'system', ctxtId: 'HomeScreen', name: 'home'});
    stepTo(now + 13000);
    assert.ok(logs.some(l => l.includes('cmuZoom release home-not-shown')));
    // busy framework: drained once idle.
    fw._frameworkState = 'idle';
    stepTo(now + 500);
    assert.ok(fw.routed.some(m => m.name === 'held'));
}

// Already at HomeScreen when initGui completes: no hold and no stale timer.
{
    const fw = harness(true);
    fw.initGuiCalled = true;
    fw.send({msgType: 'msg', uiaId: 'radio', name: 'hello'});
    assert.deepEqual(fw.routed.map(m => m.name), ['hello']);
}

// Abort/exception path is fail-open and replays held messages.
{
    const fw = harness(false);
    fw.initGuiCalled = true;
    fw.send({msgType: 'msg', uiaId: 'radio', name: 'held'});
    fw.send({msgType: 'ctxtChg', uiaId: 'vdt', ctxtId: 'DriveChart', name: 'drop'});
    env.cmuZoomAbort(fw);
    assert.deepEqual(fw.routed.map(m => m.name), ['held', 'drop']);
    assert.ok(logs.some(l => l.includes('cmuZoom abort')));
}

console.log('PASS zoom hold: phases, lazy park/open, user release, fail-safes, abort');
