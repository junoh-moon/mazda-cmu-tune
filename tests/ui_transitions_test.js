// Run the private NA 74.00.324A framework, transition resolver, CSS timings and
// Common background cleanup. Only the DOM, clock, app callbacks and I/O are simulated.
'use strict';
const assert = require('assert').strict;
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const [root, oracle] = process.argv.slice(2);
const gui = path.join(root, 'jci/gui');
const css = fs.readFileSync(path.join(gui, 'common/transitions/css/TransitionsGen.css'), 'utf8');
const aa = 'androidauto.AndroidAutoUI';
// App context tables and template defaults in apps/{androidauto,system,phone}
// and common/templates. These four direct stock exits occur in the s63 drive records (system.WaitForEnding, shutdown, stays stock).
const screens = {
    [aa]: ['NoCtrlTmplt', true, false, false, true],
    'system.Entertainment': ['List2Tmplt', true, true, true],
    'system.Applications': ['List2Tmplt', true, true, true],
    'system.HomeScreen': ['MainMenuTmplt', true, false, false],
    'phone.ActiveCall': ['InCall2Tmplt', true, false, false]
};
const exits = Object.keys(screens).filter(key => key !== aa);
const noop = () => {};
function trial(dest, {probe = false, fade = false, warm = false, events = true, api = 'raf',
                      kind, duration, replace = false, gaps = [12, 18, 25], lateRegistration = false, setupMs = 0, faults = {}, earlier, earlierFocus = false, focusOnly = false, slowControl = false} = {}) {
    let now = 0, seq = 0, callbacks = 0, kindUsed, inline = true, samplingCalls = 0;
    const jobs = new Map(), dom = new Map(), trace = [], lines = [], results = [], cancelled = [], fired = [];
    const record = (...args) => trace.push([now, ...args]);
    function later(fn, delay) {
        jobs.set(++seq, {fn, due: now + delay});
        return seq;
    }
    function step() {
        const [id, job] = [...jobs].sort((a,b) => a[1].due-b[1].due || a[0]-b[0])[0];
        jobs.delete(id);
        now = job.due;
        job.fn();
    }
    const window = {opera: {version: () => 12.16}, performance: {now: () => now}};
    const cancel = id => jobs.delete(id);
    // This unit's Opera, as far as known, has neither requestAnimationFrame nor performance.now.
    if (api === 'timer') delete window.performance;
    else {
        const prefix = api === 'oRAF';
        window[prefix ? 'oRequestAnimationFrame' : 'requestAnimationFrame'] =
            fn => later(() => {fired.push(fn); fn();}, gaps[samplingCalls++ % gaps.length]);
        window[prefix ? 'oCancelAnimationFrame' : 'cancelAnimationFrame'] = id => {cancelled.push(id); cancel(id);};
    }
    function element(id) {
        const classes = new Set(), listeners = new Map(), ends = new Map();
        const el = {id, style: {}, addEventListener(name, fn) {record('listen', this.id, name); listeners.set(name, fn);},
            removeEventListener(name) {record('unlisten', this.id, name); listeners.delete(name);},
            classList: {
                get length() {return classes.size;}, item: i => [...classes][i],
                add(name) {
                    record('add', el.id, name);
                    classes.add(name);
                    const block = css.match(new RegExp('\\.' + name + '\\s*\\{([^}]+)\\}'));
                    const ms = prop => Number(block?.[1].match(new RegExp(prop + ':\\s*(\\d+)ms'))?.[1] || 0);
                    if (events && ms('animation-duration')) ends.set(name, later(() => {
                        listeners.get('animationend')?.({target: el, srcElement: el});
                    }, ms('animation-delay') + ms('animation-duration')));
                },
                remove(name) {record('remove', el.id, name); classes.delete(name); cancel(ends.get(name));}
            }};
        return el;
    }
    const body = {appendChild(el) {record('attach', el.id); dom.set(el.id, el);},
        insertBefore(el) {this.appendChild(el);}};
    window.JCILogger = function() {
        this.JCILog = row => {
            const msg = row.match(/^common INFO Transitions\.js\[\d+\] (.*)$/)?.[1];
            if (msg && msg.startsWith('uiprobe ')) lines.push(msg);
            else if (msg && /^'.*' transition\./.test(msg)) {kindUsed = msg.split("'")[1]; record('kind', kindUsed);}
            if (row.includes(' ERROR ')) throw Error(row);
        };
    };
    const env = {window, guiConfig: {pcLogging:false}, JCILogger: window.JCILogger, document: {body, createElement: () => element('')}, setTimeout: later,
        clearTimeout: cancel, Date: class extends Date {static now() {return now;}}, framework: {registerCommonLoaded: noop},
        utility: {toType: x => x == null ? 'null' : x.classList ? 'htmldivelement' :
            Array.isArray(x) ? 'array' : typeof x, deepCopy: x => x,
            removeHTMLElement(id) {record('detach', id); assert.ok(dom.delete(id));}},
    };
    vm.createContext(env);
    function load(rel, edited) {
        const name = path.basename(rel);
        const file = edited && oracle !== 'stock' ? path.join(oracle, name) : path.join(gui, rel);
        vm.runInContext(fs.readFileSync(file, 'utf8'), env, {filename: name});
    }
    load('common/js/logDefaults.js', false);
    load('framework/js/Log.js', false);
    env.log = new env.Log();
    load('common/transitions/js/TransitionsGen.js', fade);
    load('common/transitions/js/Transitions.js', probe);
    load('framework/js/GuiFramework.js', probe);
    load('common/js/Common.js', false);
    if (faults.noUint32) vm.runInContext('delete this.Uint32Array', env);
    if (probe && faults.stamp) env.cmuUiStamp = () => {throw Error('probe stamp failed');};
    let completing = false;
    if (probe && (faults.clockAt != null || faults.clockInCompletion)) {
        const real = env.cmuUiNow;
        env.cmuUiNow = () => {
            if (now >= (faults.clockAt ?? Infinity) || (faults.clockInCompletion && completing)) throw Error('probe clock failed');
            return real();
        };
    }
    if (faults.perfAt != null) window.performance.now = () => {
        if (now >= faults.perfAt) throw Error('performance.now failed');
        return now;
    };
    for (const ctor of [env.GuiFramework, env.Transitions, env.TransitionsGen, env.Common]) {
        for (const name of Object.keys(ctor.prototype)) {
            const method = ctor.prototype[name];
            if (typeof method === 'function') ctor.prototype[name] = function(...args) {
                record('call', name);
                if (name !== '_transitionCompleted') return method.apply(this, args);
                completing = true;
                try {return method.apply(this, args);} finally {completing = false;}
            };
        }
    }
    const fw = env.framework = Object.create(env.GuiFramework.prototype);
    const common = fw.common = Object.create(env.Common.prototype);
    const manager = fw.transitionsObj = new env.Transitions();
    const table = {...manager._transitionExceptionsTable};
    const key = aa + '..' + dest;
    if (kind) manager._transitionExceptionsTable[key] = kind;
    if (duration != null) manager._transitionFunctionsTable[kind].duration_ms = duration;
    const status = {visible: true, isVisible() {return this.visible;}, enableClockBtn: noop,
        transitionVisible(delay, ms, style, show) {record('status', delay, ms, style, show); this.visible = show;}};
    Object.assign(common, {statusBar: status, showSbHomeButton: noop, _currentBgPath: 'transparent',
        _customBgSet: true, _defaultBgPath: 'default', _bgDiv1: element('bg1'),
        leftBtn: {divElt: element('left')}, _rightChrome: element('right'), setLeftBtnStyle: noop,
        _setDisplaySbUmpByActivityEnabled: noop, handleControllerEvent: noop,
        getCommonTransitionData(t) {this._cachedTemplate = t; return this._calcTransitionData(t);}});
    body.appendChild(common._bgDiv1);
    for (const el of [common.leftBtn.divElt, common._rightChrome]) el.style.visibility = 'hidden';
    function template(screen, id) {
        const [templateName, statusBarVisible, leftButtonVisible, rightChromeVisible, transparent] = screens[screen];
        const [uiaId, ctxtId] = screen.split('.');
        return {templateName, divElt: element(id), contextInfo: {uiaId, ctxtId}, properties: {
            isDialog: false, statusBarVisible, leftButtonVisible, rightChromeVisible,
            customBgImage: transparent ? 'transparent' : null}, list2Ctrl: {},
            startTransitionFrom() {record('out', id); now += setupMs;}, endTransitionTo: () => record('in', id),
            cleanUp: () => record('cleanup', id)};
    }
    const old = template(aa, 'old');
    body.appendChild(old.divElt);
    const [appId, ctxtId] = dest.split('.');
    const name = screens[dest][0];
    let context;
    // Like stock BaseApp: the same context arriving again keeps the earlier object.
    const app = {handleContext(msg) {
            if (context && context.ctxtId === msg.ctxtId) context.contextSeq = msg.contextSeq;
            else context = msg;
        }, getCurrentContext: () => context,
        hasContextChanged: () => true, isContextDifferentFrom: msg => !context || context.ctxtId !== msg.ctxtId,
        getContextTableEntry: () => ({template: name}), templateReadyToDisplay: () => record('ready'),
        templateDisplayed: () => {record('display'); results.push([now, inline]);}};
    Object.assign(fw, {_appStack: {[appId]: {}}, _appInstances: {androidauto: {
        templateNoLongerDisplayed: () => record('gone')}, [appId]: app}, _currentAppUiaId: 'androidauto',
        _currTmpltInstance: old, _templateInstances: {old: {uiaId: 'androidauto', instance: old}},
        _msgQueue: [], _focusStack: [], _templatesLoaded: {}, _filesToLoad: {}, _MAX_ID_NUM: 999,
        _FWK_STATE_IDLE: 'idle', _frameworkState: 'busy', _FWK_STATE_TMPLT_CHANGE: 'changing',
        _getContextRestoreData: () => null, _captureContext: noop, _resetStatusBar: noop,
        _showTemplateSurfaces: () => record('surfaces'), _hideTemplateSurfaces: () => false,
        _multicontrollerEventHandler: noop, multicontroller: {getMode: noop},
        debug: {logDebug: noop, contextChanged: noop},
        _addTmpltFiles() {
            if (!slowControl) return later(() => fw.registerTmpltLoaded(name), 60);
            // The template registers while one control is still loading; a duplicate
            // focus message for the same destination arrives in between and is queued.
            later(() => {fw._filesToLoad.control = false; fw.registerTmpltLoaded(name);}, 60);
            later(() => {
                fw._frameworkState = 'busy';
                fw.routeMmuiMsg({msgType: 'focusStack', appIdList: [{id: appId}]});
            }, 70);
            later(() => {fw._filesToLoad.control = true; fw._tmpltFinishedLoading();}, 90);
        }});
    window[name] = function(app, parent, id) {return template(dest, id);};
    if (warm) fw._templatesLoaded[name] = {isLoaded: true, nameCounter: 0};
    const original = fw._templateTransitionCompleteCallback.bind(fw);
    fw._templateTransitionCompleteCallback = () => {callbacks++; original();};
    if (earlier != null) {
        // An earlier delivery of the same context that no transition consumed.
        fw.routeMmuiMsg({msgType: 'ctxtChg', uiaId: appId, ctxtId, contextSeq: 6});
        fw._frameworkState = 'idle';
        fw.routeMmuiMsg(fw._msgQueue.shift().msg);
        if (earlierFocus) {
            now = 30;
            fw.routeMmuiMsg({msgType: 'focusStack', appIdList: [{id: appId}]});
        }
        now = earlier;
        fw._frameworkState = 'busy';
    }
    const base = now;
    // Arrival precedes queue replay by 30 ms. Cold loading re-enters _transitionChange.
    if (!focusOnly) fw.routeMmuiMsg({msgType: 'ctxtChg', uiaId: appId, ctxtId, contextSeq: 7});
    if (lateRegistration) {
        fw._tmpltFinishedLoading = noop;
        fw.registerTmpltLoaded(name);
    }
    if (!focusOnly) now = base + 30;
    fw._frameworkState = 'idle';
    if (!focusOnly) fw.routeMmuiMsg(fw._msgQueue.shift().msg);
    fw.routeMmuiMsg({msgType: 'focusStack', appIdList: [{id: appId}]});
    assert.equal(samplingCalls, 0);
    fw.routeMmuiMsg({msgType: 'transition', enabled: false});
    inline = false;
    if (replace) {
        // Abandon this animation before its first event and start a second one
        // on the same manager. Stock normally serializes switches via the queue.
        later(() => {
            manager._transitionExceptionsTable[key] = 'Snap';
            manager.doTemplateTransition(old, fw._currTmpltInstance, body,
                fw._templateTransitionCompleteCallback, fw._commonTransitionData);
        }, 40);
    }
    let steps = 0;
    while (jobs.size) {assert.ok(++steps < 2000, 'idle sampler'); step();}
    return {trace, lines, table, callbacks, results, kindUsed, samplingCalls, cancelled, fired, dom,
        current: fw._currTmpltInstance.divElt, background: common._bgDiv1,
        controls: [status.visible, common.leftBtn.divElt.style.visibility, common._rightChrome.style.visibility],
        bg: common._currentBgPath};
}
function test(title, fn) {
    try {fn(); console.log('PASS', title);}
    catch (e) {console.error('FAIL', title, e.stack); process.exitCode = 1;}
}
test('only the four confirmed directional exceptions change', () => {
    const stock = trial(exits[0]).table;
    for (const dest of exits) stock[aa + '..' + dest] = 'Fadeover';
    assert.deepEqual(trial(exits[0], {fade: true}).table, stock);
});
for (const dest of exits) test(dest, () => {
    for (const fade of [false, true]) {
        const run = trial(dest, {fade});
        const [, status, left, right, transparent] = screens[dest];
        assert.equal(run.kindUsed, fade ? 'Fadeover' : 'FastCrossfade');
        assert.deepEqual(run.results, [[90 + (fade ? 200 : 400), false]]);
        assert.equal(run.callbacks, 1);
        assert.deepEqual(run.controls, [status, left ? 'visible' : 'hidden', right ? 'visible' : 'hidden']);
        assert.equal(run.bg, transparent ? 'transparent' : 'default');
        assert.equal(run.dom.has('bg1'), !!transparent);
        assert.ok([...run.dom.values()].includes(run.background));
        if (!transparent) assert.equal(run.background.style.visibility, 'visible');
        assert.ok([...run.dom.values()].includes(run.current));
        assert.equal(run.current.classList.length, 0);
        assert.equal(run.dom.has('old'), false);
        assert.deepEqual(trial(dest, {fade,probe:true}).trace, run.trace);
        assert.equal(run.trace.filter(row => row[1] === 'cleanup').length, 1);
        assert.ok(run.trace.some(row => row[1] === 'add' && row[3] ===
            (fade ? 'Transitions_fadeIn_0_200' : 'Transitions_fadeIn_200_200')));
        console.log(dest, run.kindUsed, run.results[0][0]-90, 'ms, callbacks=1, old removed');
    }
});
test('stock timing follows CSS and asynchronous cleanup', () => {
    for (const [kind, duration, ms] of [['FastCrossfade',100,400], ['Crossfade',0,500], ['Snap',0,0]]) {
        assert.deepEqual(trial(exits[0], {kind, duration, warm:true}).results, [[30+ms,false]]);
    }
});
for (const [title, opts, expected] of [
    ['animated', {}, 'cold pre=90 anim=400 n=22 max=25 p95=25 first=12 tail=3 via=raf end=animationend'],
    ['snapped', {kind:'Snap',warm:true}, 'warm pre=30 anim=0 n=0 max=- p95=- first=- tail=- via=raf end=snap'],
    ['watchdog', {events:false,warm:true,gaps:[127]}, 'warm pre=30 anim=900 n=7 max=127 p95=127 first=127 tail=11 via=raf end=watchdog'],
    ['one slow callback', {warm:true,gaps:[380]}, 'warm pre=30 anim=400 n=1 max=- p95=- first=380 tail=20 via=raf end=animationend'],
    ['long callback gaps', {events:false,warm:true,gaps:[173]}, 'warm pre=30 anim=900 n=5 max=173 p95=173 first=173 tail=35 via=raf end=watchdog'],
    ['timer fallback', {api:'timer',warm:true}, 'warm pre=30 anim=400 n=24 max=16 p95=16 first=16 tail=16 via=timer end=animationend'],
    ['prefixed, registered while queued', {api:'oRAF',lateRegistration:true,gaps:[35]}, 'cold pre=30 anim=400 n=11 max=35 p95=35 first=35 tail=15 via=oRAF end=animationend'],
    ['context delivered again after minutes: pre counts from the latest delivery', {earlier:316000},
        'cold pre=90 anim=400 n=22 max=25 p95=25 first=12 tail=3 via=raf end=animationend'],
    ['return to a cached context: pre counts from the fresh focus', {earlier:316000,earlierFocus:true,focusOnly:true},
        'cold pre=60 anim=400 n=22 max=25 p95=25 first=12 tail=3 via=raf end=animationend'],
    ['duplicate focus while a control still loads keeps the first receipt', {slowControl:true},
        'cold pre=120 anim=400 n=22 max=25 p95=25 first=12 tail=3 via=raf end=animationend'],
    ['p95 excludes isolated stall', {warm:true,gaps:[...Array(22).fill(10),80]}, 'warm pre=30 anim=400 n=32 max=80 p95=10 first=10 tail=10 via=raf end=animationend']
]) test(title, () => {
    const stock = trial(exits[0], opts), run = trial(exits[0], {...opts,probe:true});
    assert.deepEqual(run.trace, stock.trace);
    assert.equal(run.callbacks, 1);
    const kind = opts.kind || 'FastCrossfade';
    assert.deepEqual(run.lines, ['uiprobe '+aa+'/NoCtrlTmplt>'+exits[0]+'/List2Tmplt '+kind+' '+expected]);
    console.log(run.lines[0]);
});
test('replacement cancels previous sampler and preserves stock calls', () => {
    const opts = {replace:true,warm:true};
    const stock = trial(exits[0], opts), run = trial(exits[0], {...opts,probe:true});
    assert.deepEqual(run.trace, stock.trace);
    assert.equal(run.lines.length, 2);
    assert.match(run.lines[0], /anim=40 n=2 .*end=replaced$/);
    // The interrupted fade's stock background listeners remain live. Its last
    // global animationend gates this replacement's callback, even for Snap.
    assert.match(run.lines[1], /Snap .*anim=360 .*end=animationend$/);
    assert.equal(run.cancelled.length, 2);
    assert.notEqual(run.fired[1], run.fired[2]);
    assert.ok(run.fired.slice(2).every(fn => fn === run.fired[2]));
    console.log(run.lines.join('\n'));
});

test('both items observe the Fadeover after synchronous setup', () => {
    const opts = {fade:true, warm:true, setupMs:7};
    const baseline = trial(exits[0], opts), run = trial(exits[0], {...opts, probe:true});
    assert.deepEqual(run.trace, baseline.trace);
    assert.match(run.lines[0], /Fadeover warm pre=37 anim=200 .*end=animationend$/);
});
test('stock media-panel cleanup timer has its own reason', () => {
    const opts = {kind:'UMP Depart + Crossfade',warm:true};
    const run = trial(exits[0], {...opts,probe:true});
    assert.deepEqual(run.trace, trial(exits[0], opts).trace);
    assert.match(run.lines[0], /anim=400 .*end=timer$/);
    console.log(run.lines[0]);
});

// The probe must never throw into stock code nor skip stock cleanup: with each
// injected probe failure the stock sequence equals the run without the probe.
for (const [title, faults] of [
    ['a failing receipt stamp', {stamp: true}],
    ['a clock failing in the probe helper at completion', {clockAt: 425}],
    ['a clock failing only inside the completion hook', {clockInCompletion: true}],
    ['performance.now failing at completion', {perfAt: 425}],
    ['performance.now failing from the start', {perfAt: 0}],
    ['Uint32Array missing', {noUint32: true}]
]) test('stock sequence is unchanged with ' + title, () => {
    const opts = {warm: true};
    const stock = trial(exits[0], opts), run = trial(exits[0], {...opts, probe: true, faults});
    assert.equal(stock.callbacks, 1);
    assert.equal(run.callbacks, 1);
    assert.deepEqual(run.trace, stock.trace);
    assert.deepEqual(run.results, stock.results);
    if (faults.noUint32) assert.deepEqual(run.lines, trial(exits[0], {...opts, probe: true}).lines);
    else assert.deepEqual(run.lines, []);
});

// The car's Opera runs ES5 only. Everything the items insert into the stock
// files (patches/uiprobe.js and the snippets in patches/ui_transitions.py)
// must parse there. Comments and strings are removed before the scan.
function es5Problems(text) {
    const code = text.replace(/\/\*[\s\S]*?\*\//g, ' ').replace(/\/\/[^\n]*/g, ' ')
        .replace(/"(?:[^"\\\n]|\\.)*"|'(?:[^'\\\n]|\\.)*'/g, '""');
    return [['arrow function', /=>/], ['let/const/class/async/await/yield', /\b(?:let|const|class|async|await|yield)\b/],
        ['template string', /`/], ['spread or rest', /\.\.\./], ['for-of', /\bfor\s*\([^;)]*\bof\b/],
        ['default parameter', /\bfunction\s*[\w$]*\s*\([^)]*=/]].filter(([, re]) => re.test(code)).map(([what]) => what);
}
function insertedText(file) {
    const rel = {'GuiFramework.js': 'framework/js/', 'Transitions.js': 'common/transitions/js/',
                 'TransitionsGen.js': 'common/transitions/js/'}[file];
    const stock = new Set(fs.readFileSync(path.join(gui, rel, file), 'utf8').split('\n'));
    return fs.readFileSync(path.join(oracle, file), 'utf8').split('\n').filter(line => !stock.has(line)).join('\n');
}
test('the ES5 check recognises post-ES5 syntax', () => {
    for (const bad of ['x => 1', 'let a = 1;', 'const a = 1;', 'var s = `a`;', 'class A {}', 'f(...a);',
                       'for (var a of b) {}', 'function f(a = 1) {}'])
        assert.equal(es5Problems(bad).length, 1, bad);
    assert.deepEqual(es5Problems('var a = "let x => `"; // const\nfunction f(a, b) { return a === b; } /* class */'), []);
});
test('inserted JavaScript is ES5', () => {
    assert.deepEqual(es5Problems(fs.readFileSync(path.join(__dirname, '..', 'patches/uiprobe.js'), 'utf8')), []);
    if (oracle === 'stock') return;
    for (const file of ['GuiFramework.js', 'Transitions.js', 'TransitionsGen.js']) {
        const text = insertedText(file);
        assert.ok(text.length > 100, file + ' has inserted text');
        assert.deepEqual(es5Problems(text), [], file);
    }
});
