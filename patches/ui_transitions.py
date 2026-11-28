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
         'system.WaitForEnding', 'phone.ActiveCall')
FADE = [(TABLE, TABLE[:-1] + ' // cmu-tune aafade\r\n' + '\r\n'.join(
    f'        "androidauto.AndroidAutoUI..{dest}" : "Fadeover",' for dest in EXITS) + '\r')]

CLOCK = """function cmuUiNow() {
    return window.performance && window.performance.now ?
           Math.round(window.performance.now()) : Date.now();
}

function cmuUiStamp(obj, time, generation) {
    // Non-enumerable: queue replay, stock JSON and app-visible context fields stay intact.
    Object.defineProperty(obj, "_cmuUiReceipt", {configurable: true,
        value: {time: time, generation: generation || 0}});
}
"""
FRAMEWORK = [
    ('function GuiFramework()', CLOCK + '\nfunction GuiFramework() // cmu-tune uiprobe'),
    before(QUEUE, """    var target = jsObject.msgType === "ctxtChg" ? jsObject :
                 jsObject.msgType === "focusStack" ? jsObject.appIdList : null;
    if (target && typeof target === "object" && !target._cmuUiReceipt)
        cmuUiStamp(target, cmuUiNow(), this._cmuUiGeneration);"""),
    after('    this._templatesLoaded[templateName] = {isLoaded:true, nameCounter:0};',
          """    this._cmuUiGeneration = (this._cmuUiGeneration || 0) + 1;
    this._templatesLoaded[templateName]._cmuUiGeneration = this._cmuUiGeneration;"""),
    before('                    var tempTemplate = this.instantiateTemplate(newUiaId, this._offscreenTemplateParent, ctxtTableEntry.template, ctxtTableEntry.controlProperties, ctxtTableEntry.templatePath);',
           """                    var receipt = ctxtObj._cmuUiReceipt || this._focusStack._cmuUiReceipt;
                    if (!receipt) {
                        cmuUiStamp(ctxtObj, null, this._cmuUiGeneration);
                        receipt = ctxtObj._cmuUiReceipt;
                    }"""),
    after('                    this._commonTransitionData = this.common.getCommonTransitionData(this._currTmpltInstance);',
          """                    var entry = this._templatesLoaded[ctxtTableEntry.template];
                    this._commonTransitionData._cmuUiReceipt = {time: receipt.time,
                        warm: !!(entry && entry.isLoaded && (entry._cmuUiGeneration || 0) <= receipt.generation)};
                    delete ctxtObj._cmuUiReceipt;
                    delete this._focusStack._cmuUiReceipt;"""),
]
SAMPLER = Path(__file__).with_name('uiprobe.js').read_text().rstrip()
MANAGER = [
    ('function Transitions()', SAMPLER + '\n\nfunction Transitions() // cmu-tune uiprobe'),
    after('    if (transitionFunction) {', """        if (this._cmuUiProbe) this._cmuUiProbe.finish("replaced");
        if (commonTransitionData._cmuUiReceipt) {
            try {
                this._cmuUiProbe = cmuUiSample(this, prevTemplate, currentTemplate,
                    transitionElements.transitionName, commonTransitionData._cmuUiReceipt);
            } catch (err) { /* The transition still runs if observation is unavailable. */ }
        }"""),
    after('Transitions.prototype._animateGlobalCtrlComplete = function(evt) {',
          '    if (this._cmuUiProbe) this._cmuUiProbe.reason = "animationend";'),
    after('Transitions.prototype._cleanupAfterTransition = function() {',
          """    var probe = this._cmuUiProbe;
    if (probe && probe.reason !== "snap") {
        var target = this._animationTargetDescriptions[this._TRANSITION_ELEMENT_PREFIX + "Non-Global-Control"];
        probe.reason = target && target.target ? "animationend" : "timer";
    }"""),
    after('Transitions.prototype._watchdogTimerCallback = function() {',
          '    if (this._cmuUiProbe) this._cmuUiProbe.reason = "watchdog";'),
    before('    // Call the user-defined transition complete function (if any)',
           '    if (this._cmuUiProbe) this._cmuUiProbe.finish(this._cmuUiProbe.reason);'),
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
