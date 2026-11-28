// Inserted into Transitions.js. Only one callback is outstanding per transition.
function cmuUiSample(manager, previous, current, kind, receipt) {
    var start = cmuUiNow();
    var first = 0, last = 0, count = 0, longest = 0, handle, active = true;
    // Exact millisecond counts for short gaps. 33 longer gaps alone would take
    // over four seconds (even the camera watchdog normally fires before that).
    var shortGaps = new Uint32Array(128), longGaps = new Array(32), longCount = 0;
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

    function sample() {
        if (!active) return;
        var time = cmuUiNow();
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
            var end = cmuUiNow();
            active = false;
            manager._cmuUiProbe = null;
            try {
                if (!request) clearTimeout(handle);
                else if (cancel) cancel.call(window, handle);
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
