// Inserted into Transitions.js. Only one callback is outstanding per transition.
// Nothing here may throw into stock code or skip stock cleanup: every hook the
// recipe adds wraps its call, and on any failure the probe detaches itself for
// that transition and stays quiet.
function cmuUiSample(manager, previous, current, kind, receipt) {
    var start = cmuUiNow();
    if (start === null) throw new Error("no clock");
    var first = 0, last = 0, count = 0, longest = 0, handle, active = true;
    // Exact millisecond counts for short gaps. 33 longer gaps alone would take
    // over four seconds (even the camera watchdog normally fires before that).
    var shortGaps, longGaps = new Array(32), longCount = 0;
    try { shortGaps = new Uint32Array(128); }
    catch (err) { shortGaps = []; for (var z = 0; z < 128; z++) shortGaps[z] = 0; }
    var request = window.requestAnimationFrame || window.oRequestAnimationFrame;
    var cancel = window.requestAnimationFrame ? window.cancelAnimationFrame :
                 (window.oCancelAnimationFrame || window.oCancelRequestAnimationFrame);
    var via = request ? (window.requestAnimationFrame ? "raf" : "oRAF") : "timer";

    function schedule() {
        if (request) {
            try { handle = request.call(window, sample); return; }
            catch (err) { request = null; via = "timer"; }
        }
        handle = setTimeout(sample, 16);
    }

    function stop() {
        active = false;
        try {
            if (!request) clearTimeout(handle);
            else if (cancel) cancel.call(window, handle);
        } catch (err) { /* A pending callback finds the probe inactive. */ }
    }

    function sample() {
        if (!active) return;
        try {
            var time = cmuUiNow();
            if (time === null) throw new Error("no clock");
            if (count) {
                var gap = Math.max(0, time - last);
                if (gap > longest) longest = gap;
                if (gap < shortGaps.length) shortGaps[gap]++;
                else {
                    if (longCount < longGaps.length) longGaps[longCount] = gap;
                    longCount++;
                }
            } else first = time;
            last = time;
            count++;
            schedule();
        } catch (err) {
            stop();
            if (manager._cmuUiProbe === probe) manager._cmuUiProbe = null;
        }
    }

    function percentile() {
        if (count < 2) return "-";
        var rank = Math.ceil((count - 1) * 0.95);
        for (var i = 0; i < shortGaps.length; i++) {
            rank -= shortGaps[i];
            if (rank <= 0) return i;
        }
        if (longCount > longGaps.length) return ">=128";
        longGaps.length = longCount;
        longGaps.sort(function(a, b) { return a - b; });
        return longGaps[rank - 1];
    }

    function label(template) {
        if (!template) return "-";
        var ctx = template.contextInfo;
        return ctx.uiaId + "." + ctx.ctxtId + "/" + template.templateName;
    }

    var probe = {
        reason: kind === "Snap" ? "snap" : "animationend",
        finish: function(reason) {
            // Detach before any fallible work so stock cleanup always follows.
            var wasActive = active;
            if (manager._cmuUiProbe === probe) manager._cmuUiProbe = null;
            stop();
            if (!wasActive) return;
            try {
                var end = cmuUiNow();
                if (end === null) return;
                log.info("uiprobe " + label(previous) + ">" + label(current) + " " + kind +
                         " " + (receipt.warm ? "warm" : "cold") +
                         " pre=" + (receipt.time === null ? "-" : start - receipt.time) +
                         " anim=" + (end - start) + " n=" + count +
                         " max=" + (count > 1 ? longest : "-") + " p95=" + percentile() +
                         " first=" + (count ? first - start : "-") +
                         " tail=" + (count ? end - last : "-") + " via=" + via + " end=" + reason);
            } catch (err) { /* Diagnostics must never interrupt stock cleanup. */ }
        }
    };
    schedule();
    return probe;
}

function cmuUiStart(manager, previous, current, kind, data) {
    var old = manager._cmuUiProbe;
    manager._cmuUiProbe = null;
    if (old) old.finish("replaced");
    if (data && data._cmuUiReceipt) manager._cmuUiProbe = cmuUiSample(manager, previous, current, kind, data._cmuUiReceipt);
}

function cmuUiMark(manager, reason) {
    var probe = manager._cmuUiProbe;
    if (probe) probe.reason = reason;
}

function cmuUiCleanupMark(manager) {
    var probe = manager._cmuUiProbe;
    if (probe && probe.reason !== "snap") {
        var target = manager._animationTargetDescriptions[manager._TRANSITION_ELEMENT_PREFIX + "Non-Global-Control"];
        probe.reason = target && target.target ? "animationend" : "timer";
    }
}

function cmuUiDone(manager) {
    var probe = manager._cmuUiProbe;
    manager._cmuUiProbe = null;
    if (probe) probe.finish(probe.reason);
}
