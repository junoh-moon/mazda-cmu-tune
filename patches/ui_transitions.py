"""The AA-exit exception rows and the framework/manager observation points.

Each recipe verifies a unique stock line. Retain the generated table's CRLF.
The host patcher works on bytes so the recipe must preserve every other byte.
"""
from pathlib import Path
import sys


ROUTE = 'GuiFramework.prototype.routeMmuiMsg = function(jsObject)'
QUEUE = '    if (this._frameworkState != this._FWK_STATE_IDLE)'


def before(line, code):
    return line, code + '\n' + line


def after(line, code):
    return line, line + '\n' + code


TABLE = '    this._TRANSITION_EXCEPTIONS_TABLE = {\r'
EXITS = ('system.Entertainment', 'system.Applications', 'system.HomeScreen',
         'phone.ActiveCall')
FADE = [(TABLE, TABLE[:-1] + ' // cmu-tune aafade\r\n' + '\r\n'.join(
    f'        "androidauto.AndroidAutoUI..{dest}" : "Fadeover",' for dest in EXITS) + '\r')]

CLOCK = """function cmuUiNow() {
    // Never throws; null when this browser has no usable clock.
    try {
        var perf = window.performance;
        if (perf && perf.now) return Math.round(perf.now());
        if (Date.now) return Date.now();
    } catch (err) { /* fall through */ }
    return null;
}

function cmuUiStamp(obj, time, generation) {
    // Non-enumerable: queue replay, stock JSON and app-visible context fields stay intact.
    Object.defineProperty(obj, "_cmuUiReceipt", {configurable: true,
        value: {time: time, generation: generation || 0, seen: false}});
}

function cmuUiArrive(fw, msg) {
    var target = msg.msgType === "ctxtChg" ? msg :
                 msg.msgType === "focusStack" ? msg.appIdList : null;
    if (!target || typeof target !== "object" || target._cmuUiReceipt) return;
    var time = cmuUiNow();
    if (time === null) return;
    cmuUiStamp(target, time, fw._cmuUiGeneration);
    // Stock keeps the earlier context object when the same context arrives again,
    // so its receipt must follow the latest delivery. A focus message that finds a
    // receipt it has already seen is a return to a cached context without delivery.
    var app = fw._appInstances[msg.msgType === "ctxtChg" ? msg.uiaId : msg.appIdList[0].id];
    var held = app && app.getCurrentContext ? app.getCurrentContext() : null;
    if (!held || held === msg) return;
    // A transition that already began with this receipt keeps its first receipt.
    if (held._cmuUiReceipt && held._cmuUiReceipt.begun) return;
    if (msg.msgType === "ctxtChg") {
        if (app.isContextDifferentFrom && !app.isContextDifferentFrom(msg)) cmuUiStamp(held, time, fw._cmuUiGeneration);
    } else if (held._cmuUiReceipt) {
        if (held._cmuUiReceipt.seen) cmuUiStamp(held, time, fw._cmuUiGeneration);
        else held._cmuUiReceipt.seen = true;
    }
}

function cmuUiPick(fw, ctxtObj) {
    var receipt = ctxtObj._cmuUiReceipt || fw._focusStack._cmuUiReceipt;
    if (!receipt) {
        cmuUiStamp(ctxtObj, null, fw._cmuUiGeneration);
        receipt = ctxtObj._cmuUiReceipt;
    }
    return receipt;
}

function cmuUiWaiting(receipt) {
    // Stock returned to wait for template loading: this receipt's transition is pending.
    if (receipt) receipt.begun = true;
}

function cmuUiAttach(fw, ctxtObj, receipt, template) {
    try { delete ctxtObj._cmuUiReceipt; } catch (err) { /* stays quiet */ }
    try { delete fw._focusStack._cmuUiReceipt; } catch (err) { /* stays quiet */ }
    if (!receipt) return;
    var entry = fw._templatesLoaded[template];
    fw._commonTransitionData._cmuUiReceipt = {time: receipt.time,
        warm: !!(entry && entry.isLoaded && (entry._cmuUiGeneration || 0) <= receipt.generation)};
}
"""
ZOOM = Path(__file__).with_name('zoom_hold.js').read_text().rstrip()
FRAMEWORK = [
    ('function GuiFramework()', CLOCK + '\n' + ZOOM + '\nfunction GuiFramework() // cmu-tune uiprobe zoom'),
    before(QUEUE, """    try { cmuUiArrive(this, jsObject); } catch (err) { /* The probe never interrupts the router. */ }
    try { if (cmuZoomHold(this, jsObject)) return; } catch (err) { try { cmuZoomAbort(this); } catch (err2) { /* fail open */ } }"""),
    after('    this._templatesLoaded[templateName] = {isLoaded:true, nameCounter:0};',
          """    try {
        this._cmuUiGeneration = (this._cmuUiGeneration || 0) + 1;
        this._templatesLoaded[templateName]._cmuUiGeneration = this._cmuUiGeneration;
    } catch (err) { /* stays quiet */ }"""),
    before('                    var tempTemplate = this.instantiateTemplate(newUiaId, this._offscreenTemplateParent, ctxtTableEntry.template, ctxtTableEntry.controlProperties, ctxtTableEntry.templatePath);',
           """                    var receipt = null;
                    try { receipt = cmuUiPick(this, ctxtObj); } catch (err) { receipt = null; }"""),
    after('                        log.debug(this._frameworkState + " Waiting for template to load.");',
          """                        try { cmuUiWaiting(receipt); } catch (err) { /* stays quiet */ }"""),
    after('                    this._commonTransitionData = this.common.getCommonTransitionData(this._currTmpltInstance);',
          """                    try { cmuUiAttach(this, ctxtObj, receipt, ctxtTableEntry.template); } catch (err) { /* no probe */ }"""),
]
SAMPLER = Path(__file__).with_name('uiprobe.js').read_text().rstrip()
MANAGER = [
    ('function Transitions()', SAMPLER + '\n\nfunction Transitions() // cmu-tune uiprobe'),
    after('    if (transitionFunction) {', """        try {
            cmuUiStart(this, prevTemplate, currentTemplate, transitionElements.transitionName, commonTransitionData);
        } catch (err) { this._cmuUiProbe = null; /* The transition still runs. */ }"""),
    after('Transitions.prototype._animateGlobalCtrlComplete = function(evt) {',
          '    try { cmuUiMark(this, "animationend"); } catch (err) { /* stays quiet */ }'),
    after('Transitions.prototype._cleanupAfterTransition = function() {',
          '    try { cmuUiCleanupMark(this); } catch (err) { /* stays quiet */ }'),
    after('Transitions.prototype._watchdogTimerCallback = function() {',
          '    try { cmuUiMark(this, "watchdog"); } catch (err) { /* stays quiet */ }'),
    before('    // Call the user-defined transition complete function (if any)',
           '    try { cmuUiDone(this); } catch (err) { /* stock cleanup continues */ }'),
]
EDITS = {'GuiFramework.js': FRAMEWORK, 'Transitions.js': MANAGER, 'TransitionsGen.js': FADE}


def patch(name, data):
    lines = data.split(b'\n')
    for old, new in EDITS[name]:
        start, stop = 0, len(lines)
        if old == QUEUE:
            if lines.count(ROUTE.encode()) != 1:
                raise SystemExit(f'{name}: missing or ambiguous MMUI router')
            start = lines.index(ROUTE.encode())
            stop = lines.index(b'}', start)
        old = old.encode('ascii')
        if lines[start:stop].count(old) != 1:
            raise SystemExit(f'{name}: expected exactly one {old!r}')
        lines[lines.index(old, start, stop)] = new.encode('ascii')
    return b'\n'.join(lines)


if __name__ == '__main__':
    src, dst = map(Path, sys.argv[1:3])
    dst.write_bytes(patch(src.name, src.read_bytes()))
