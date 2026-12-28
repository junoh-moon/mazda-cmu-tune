/*
 * CMU TUNE fast start (Zoom): keep HomeScreen first during startup and defer
 * unrelated data/lazy apps until after HomeScreen is displayed.
 *
 * It is deliberately fail-open: before initGui and on any internal error it lets
 * the stock router continue; every held message is replayed in order after the
 * HomeScreen is stable, with a time limit if HomeScreen never appears. Android
 * Auto and CarPlay are not lazy apps, so their startup messages replay right
 * after HomeScreen rather than being parked.
 */
var cmuZoomAllow = { system: true, common: true };
var cmuZoomLazy = { vdt: true, schedmaint: true, idm: true, ecoenergy: true };
var cmuZoomCap = 200;
var cmuZoomSettleMs = 1000;
var cmuZoomMaxHoldMs = 30000;
var cmuZoomHomeWaitMs = 12000;
var cmuZoomBurstMs = 25;
var cmuZoomGapMs = 45;

function cmuZoomNow() {
    try { return Date.now(); } catch (err) { return 0; }
}

function cmuZoomSay(text) {
    try { log.info("cmuZoom " + text); } catch (err) { /* logging must not stop startup */ }
}

function cmuZoomState(fw) {
    if (!fw._cmuZoomState) {
        fw._cmuZoomState = {
            started: false, released: false, replaying: false, startAt: 0, homeAt: 0, readyAt: 0,
            pending: [], held: [], parked: [], parkedCount: {}, opened: {},
            timer: null
        };
    }
    return fw._cmuZoomState;
}

function cmuZoomApp(m) {
    if (!m || typeof m !== "object") return null;
    if (m.msgType === "focusStack") {
        return m.appIdList && m.appIdList.length ? m.appIdList[0].id : null;
    }
    if (m.msgType === "msg" || m.msgType === "ctxtChg" || m.msgType === "alert") {
        return m.uiaId || null;
    }
    return null;
}

function cmuZoomIsHome(m) {
    return !!(m && m.msgType === "ctxtChg" && m.uiaId === "system" && m.ctxtId === "HomeScreen");
}

function cmuZoomIsIdle(fw) {
    return fw._frameworkState === fw._FWK_STATE_IDLE;
}

function cmuZoomAtHome(fw) {
    try { return !!(fw.getCurrCtxtId && fw.getCurrCtxtId() === "HomeScreen"); }
    catch (err) { return false; }
}

function cmuZoomLater(fw, fn, ms) {
    try { return setTimeout(function () { fn(fw); }, ms); }
    catch (err) { return null; }
}

function cmuZoomTick(fw) {
    var s = fw._cmuZoomState;
    if (!s || s.released) return;
    var now = cmuZoomNow();
    if (!s.homeAt) {
        if (cmuZoomAtHome(fw)) s.homeAt = now;
        else if (now - s.startAt >= cmuZoomMaxHoldMs) {
            cmuZoomRelease(fw, "no-home");
            return;
        }
    } else {
        if (cmuZoomIsIdle(fw) && cmuZoomAtHome(fw)) {
            if (!s.readyAt) s.readyAt = now;
            if (now - s.readyAt >= cmuZoomSettleMs) {
                cmuZoomRelease(fw, "home");
                return;
            }
        } else {
            s.readyAt = 0;
        }
        if (now - s.homeAt >= cmuZoomHomeWaitMs) {
            cmuZoomRelease(fw, "home-not-shown");
            return;
        }
    }
    s.timer = cmuZoomLater(fw, cmuZoomTick, 250);
}

function cmuZoomStart(fw) {
    var s = cmuZoomState(fw);
    if (s.started) return s;
    s.started = true;
    s.startAt = cmuZoomNow();
    if (cmuZoomAtHome(fw)) {
        s.homeAt = s.startAt;
        cmuZoomRelease(fw, "home");
        return s;
    }
    s.timer = cmuZoomLater(fw, cmuZoomTick, 250);
    return s;
}

function cmuZoomReplayList(fw, list) {
    var s = fw._cmuZoomState;
    if (s) s.replaying = true;
    try {
        for (var i = 0; i < list.length; i++) {
            try { fw.routeMmuiMsg(list[i]); }
            catch (err) { cmuZoomSay("replay-error"); }
        }
    } finally {
        if (s) s.replaying = false;
    }
}

function cmuZoomFlushApp(fw, id) {
    var s = fw._cmuZoomState;
    if (!s) return;
    var keep = [], mine = [], i;
    for (i = 0; i < s.held.length; i++) {
        if (cmuZoomApp(s.held[i]) === id) mine.push(s.held[i]);
        else keep.push(s.held[i]);
    }
    s.held = keep;
    if (mine.length) cmuZoomReplayList(fw, mine);
}

function cmuZoomOpenLazy(fw, id, why) {
    var s = fw._cmuZoomState;
    if (!s || s.opened[id]) return;
    s.opened[id] = true;
    cmuZoomFlushApp(fw, id);
    var keep = [], mine = [], i;
    for (i = 0; i < s.parked.length; i++) {
        if (cmuZoomApp(s.parked[i]) === id) mine.push(s.parked[i]);
        else keep.push(s.parked[i]);
    }
    s.parked = keep;
    s.parkedCount[id] = 0;
    cmuZoomSay("open-lazy " + id + " why=" + why + " n=" + mine.length);
    if (mine.length) cmuZoomReplayList(fw, mine);
}

function cmuZoomDrain(fw) {
    var s = fw._cmuZoomState;
    if (!s || !s.released || !s.held.length) return;
    if (!cmuZoomIsIdle(fw)) {
        s.timer = cmuZoomLater(fw, cmuZoomDrain, 120);
        return;
    }
    var end = cmuZoomNow() + cmuZoomBurstMs;
    var count = 0;
    s.replaying = true;
    while (s.held.length && count < 10 && cmuZoomIsIdle(fw)) {
        var m = s.held.shift();
        try { fw.routeMmuiMsg(m); } catch (err) { cmuZoomSay("drain-error"); }
        count++;
        if (cmuZoomNow() > end) break;
    }
    s.replaying = false;
    if (s.held.length) s.timer = cmuZoomLater(fw, cmuZoomDrain, cmuZoomGapMs);
    else cmuZoomSay("drain-done ms=" + (cmuZoomNow() - s.startAt));
}

function cmuZoomRelease(fw, why) {
    var s = fw._cmuZoomState;
    if (!s || s.released) return;
    s.released = true;
    if (s.timer) {
        try { clearTimeout(s.timer); } catch (err) { /* ignore */ }
        s.timer = null;
    }
    var normal = (why === "home" || why === "user");
    var keep = [], i, e, m, id;
    for (i = 0; i < s.pending.length; i++) {
        e = s.pending[i];
        if (e.drop && normal) continue;
        m = e.m;
        id = cmuZoomApp(m);
        if (normal && m.msgType === "msg" && id && cmuZoomLazy[id] && !s.opened[id]) {
            s.parked.push(m);
            s.parkedCount[id] = (s.parkedCount[id] || 0) + 1;
        } else {
            keep.push(m);
        }
    }
    s.pending = [];
    s.held = keep;
    cmuZoomSay("release " + why + " held=" + s.held.length + " parked=" + s.parked.length +
               " ms=" + (cmuZoomNow() - s.startAt));
    if (s.held.length) s.timer = cmuZoomLater(fw, cmuZoomDrain, 20);
}

function cmuZoomAbort(fw) {
    var s = fw._cmuZoomState;
    if (!s || s.released) return;
    s.released = true;
    if (s.timer) {
        try { clearTimeout(s.timer); } catch (err) { /* ignore */ }
        s.timer = null;
    }
    var list = [];
    for (var j = 0; j < s.pending.length; j++) list.push(s.pending[j].m);
    s.pending = [];
    s.held = [];
    cmuZoomSay("abort");
    s.replaying = true;
    for (var i = 0; i < list.length; i++) {
        try { fw.routeMmuiMsg(list[i]); } catch (err) { /* fail open */ }
    }
    s.replaying = false;
}

function cmuZoomHold(fw, m) {
    if (!m || typeof m !== "object") return false;
    if (!fw.initGuiCalled) return false;
    var s = cmuZoomState(fw);
    if (!s.started) cmuZoomStart(fw);
    var id = cmuZoomApp(m);
    var type = m.msgType;
    if (s.released) {
        if (s.replaying) return false;
        if (id && !cmuZoomAllow[id] && cmuZoomLazy[id] && !s.opened[id]) {
            if (type === "msg") {
                s.parked.push(m);
                s.parkedCount[id] = (s.parkedCount[id] || 0) + 1;
                if (s.parkedCount[id] > cmuZoomCap) cmuZoomOpenLazy(fw, id, "cap");
                return true;
            }
            if (type === "alert" || (type === "ctxtChg" && m.ctxtId !== "Idle") || type === "focusStack") {
                cmuZoomOpenLazy(fw, id, type);
                return false;
            }
        }
        if (id && s.held.length && (type === "msg" || type === "ctxtChg")) cmuZoomFlushApp(fw, id);
        return false;
    }
    if (cmuZoomIsHome(m)) {
        if (!s.homeAt) s.homeAt = cmuZoomNow();
        return false;
    }
    if (type === "msg" && id && !cmuZoomAllow[id]) {
        s.pending.push({m: m, drop: false});
        return true;
    }
    if (id && !cmuZoomAllow[id] && ((type === "ctxtChg" && m.ctxtId !== "Idle") || type === "focusStack")) {
        if (!s.homeAt) {
            s.pending.push({m: m, drop: true});
            if (s.pending.length > 128) s.pending.shift();
            return true;
        }
        cmuZoomRelease(fw, "user");
        return false;
    }
    return false;
}
