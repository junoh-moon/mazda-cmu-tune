/*
 * cmu-tune Meters: Applications list entry and screen routing (Opera Presto 2.12, ES5 only).
 * Loaded by the one line cmu-tune adds to systemApp.js (_initApplicationsDataList).
 *
 * MMUI (the native UI controller) only switches to screens of apps it knows. Selecting "Meters"
 * therefore sends the event of a stock app this car does not show, Drive Record ("vdt"), and the
 * screen change MMUI answers with is shown as our app instead. Real Drive Record screens (never
 * requested through our entry) pass through untouched. The same idea is used by the community
 * MZD-AIO "additional apps"; this is an independent implementation.
 *
 * Diagnostics (2026-11: one boot in which the entry beeped but the screen never opened, and nothing
 * was recorded): every selection of the entry leaves lines in the daemon log (meters.txt, "hook ..."),
 * each through its own short WebSocket to cmumetersd's /hook path:
 *   tap n=N app=A active=0|1          the entry was selected (A = the app shown then)
 *   open ms=M app=A seen=...          MMUI's proxy context change came after M ms; A = the app shown 3 s later
 *   timeout app=A seen=...            no proxy context change within 10 s
 *   again ms=M app=A seen=...         selected again M ms after a selection that had no result yet
 * seen = the MMUI messages since the selection, "ms:c:app.context" (context change), "ms:f:app" (focus
 * stack, its first entry), "ms:m:id" (a message for the proxy app), at most 12, then "+N" more.
 * Nothing here changes the routing; without a daemon the lines are lost.
 */
(function () {
    var NAME = '_cmumeters';
    var LABEL = 'Meters';
    var PROXY_APP = 'vdt';                  // stock Drive Record app, not visible on this car
    var PROXY_EVENT = 'SelectDriveRecord';
    var PROXY_CTXT = 'DriveChartDetails';
    var START_CTXT = 'Start';
    var PENDING_MS = 10000;                 // a proxy screen change must follow our selection
    var NOTE_URL = 'ws://127.0.0.1:52764/hook';   // cmumetersd: one text frame = one log line
    var SHOWN_MS = 3000;                    // the app shown this long after the context change is reported
    var SEEN_MAX = 12;

    var state = { pending: 0, active: false };
    var taps = 0;
    var watch = null;                       // diagnostics of the newest selection

    function word(v) {
        return String(v === undefined || v === null ? '-' : v).replace(/[^A-Za-z0-9_.\-]/g, '?').slice(0, 24);
    }
    function shownApp() {
        try { return word(framework.getCurrentApp()); } catch (e) { return 'err'; }
    }
    function note(text) {
        try {
            var ws = new WebSocket(NOTE_URL);
            ws.onopen = function () { try { ws.send(text); } catch (e) { /* diagnostics only */ } };
            ws.onerror = function () {};
        } catch (e2) { /* diagnostics only */ }
    }
    function report(w, kind) {
        if (w.done) { return; }
        w.done = true;
        note(kind + ' app=' + shownApp() + ' seen=' + (w.seen.length ? w.seen.join(',') : '-') + (w.more ? '+' + w.more : ''));
    }
    function see(m, now) {
        var w = watch, what;
        if (!w || w.done) { return; }
        switch (m.msgType) {
        case 'ctxtChg': what = 'c:' + word(m.uiaId) + '.' + word(m.ctxtId); break;
        case 'focusStack': what = 'f:' + word(m.appIdList && m.appIdList[0] ? m.appIdList[0].id : '-'); break;
        case 'msg':
            if (m.uiaId !== PROXY_APP) { return; }
            what = 'm:' + word(m.msgId);
            break;
        default: what = word(m.msgType) + ':' + word(m.uiaId); break;
        }
        if (w.seen.length < SEEN_MAX) { w.seen.push((now - w.t0) + ':' + what); } else { w.more += 1; }
    }
    function watchSelection(now) {
        var w = { t0: now, seen: [], more: 0, done: false, opened: false };
        if (watch && !watch.opened) { report(watch, 'again ms=' + (now - watch.t0)); }
        taps += 1;
        note('tap n=' + taps + ' app=' + shownApp() + ' active=' + (state.active ? 1 : 0));
        watch = w;
        setTimeout(function () { if (!w.opened) { report(w, 'timeout'); } }, PENDING_MS);
    }
    function watchOpened(now) {
        var w = watch;
        if (!w || w.done || w.opened) { return; }
        w.opened = true;
        var ms = now - w.t0;
        setTimeout(function () { report(w, 'open ms=' + ms); }, SHOWN_MS);
    }

    function rewriteForUs(m) {
        if (!m || typeof m !== 'object') { return; }
        var now = new Date().getTime();
        try { see(m, now); } catch (e0) { /* diagnostics only */ }
        switch (m.msgType) {
        case 'ctxtChg':
            if (m.uiaId === PROXY_APP && (state.active || (state.pending && now - state.pending < PENDING_MS))) {
                m.uiaId = NAME;
                m.ctxtId = START_CTXT;
                state.active = true;
                state.pending = 0;
                try { watchOpened(now); } catch (e1) { /* diagnostics only */ }
            }
            break;
        case 'focusStack':
            var ours = false, i;
            var claim = state.active || (state.pending && now - state.pending < PENDING_MS);
            if (m.appIdList && m.appIdList.length) {
                for (i = 0; i < m.appIdList.length; i++) {
                    var e = m.appIdList[i];
                    if (!e) { continue; }
                    // also when the stack comes before the context change of our selection
                    if (claim && e.id === PROXY_APP) { e.id = NAME; }
                    if (e.id === NAME) { ours = true; }
                }
                if (ours) { state.active = true; }
                // our screen left the stack (BACK, HOME, another app): real Drive Record screens
                // from now on are not ours
                if (!ours) { state.active = false; }
            }
            break;
        case 'msg':
            if (state.active && m.uiaId === PROXY_APP) { m.uiaId = NAME; }
            break;
        // alerts stay addressed to vdt: the stock handler acknowledges them to MMUI with that id
        // directly (sendAlertCompleteMsg), and MMUI does not know ours
        default:
            break;
        }
    }

    function addName(list) {
        if (list && list.indexOf && list.indexOf(NAME) === -1) { list.push(NAME); }
    }

    function install() {
        if (typeof framework !== 'object' || !framework || typeof framework.getAppInstance !== 'function') { return false; }
        var sys = framework.getAppInstance('system');
        if (!sys || !sys._masterApplicationDataList || !sys._contextTable || !sys._contextTable.Applications) { return false; }
        if (sys.cmumetersInstalled) { return true; }
        sys.cmumetersInstalled = true;

        // 1) the Applications entry (last in the list, like the stock projection apps)
        sys._masterApplicationDataList.items.push({
            appData: { appName: NAME, isVisible: true, audioSourceId: 'None', mmuiEvent: PROXY_EVENT },
            text1: LABEL, disabled: false, itemStyle: 'style01', hasCaret: false
        });
        if (sys._applicationsCtxtWiseAppNames) { addName(sys._applicationsCtxtWiseAppNames.Applications); }
        if (typeof sys._updateApplicationStructure === 'function') {
            var origStructure = sys._updateApplicationStructure;
            sys._updateApplicationStructure = function () {
                var r = origStructure.apply(this, arguments);
                if (this._applicationsCtxtWiseAppNames) { addName(this._applicationsCtxtWiseAppNames.Applications); }
                return r;
            };
        }
        try {
            framework.common._contextCategory._contextCategoryTable[NAME + '.*'] = 'Applications';
        } catch (e1) { /* status bar category only */ }

        // 2) remember that the next Drive Record screen is ours
        var ctrl = sys._contextTable.Applications.controlProperties.List2Ctrl;
        var origSelect = ctrl.selectCallback;
        ctrl.selectCallback = function (listCtrlObj, appData, params) {
            if (appData && appData.appName === NAME) {
                state.pending = new Date().getTime();
                try { watchSelection(state.pending); } catch (e) { /* diagnostics only */ }
            }
            return origSelect(listCtrlObj, appData, params);
        };

        // 3) MMUI messages for the proxy app are routed to us while our screen is up
        var origRoute = framework.routeMmuiMsg;
        framework.routeMmuiMsg = function (m) {
            rewriteForUs(m);
            return origRoute.call(framework, m);
        };
        // 4) events we send (BACK, HOME) report the proxy app and context to MMUI
        var origSend = framework.sendEventToMmui;
        framework.sendEventToMmui = function (uiaId, eventId, params, fromVui) {
            if (framework.getCurrentApp && framework.getCurrentApp() === NAME) {
                if (uiaId === NAME) { uiaId = PROXY_APP; }
                framework.websockets.sendEventMsg(uiaId, eventId, params, fromVui, PROXY_APP, PROXY_CTXT);
                if (framework.debug && framework.debug.triggerEvtToMmuiCallbacks) {
                    framework.debug.triggerEvtToMmuiCallbacks(uiaId, eventId, params);
                }
                return;
            }
            return origSend.call(framework, uiaId, eventId, params, fromVui);
        };
        // 5) BACK while our screen shows a panel closes the panel: the stock Common sends
        //    Global.GoBack before the template sees the key, so ask the template first
        if (framework.common && typeof framework.common.handleControllerEvent === 'function') {
            var origCtrl = framework.common.handleControllerEvent;
            framework.common.handleControllerEvent = function (eventId, firstEvent) {
                if (eventId === 'goBack' && !firstEvent && framework.getCurrentApp && framework.getCurrentApp() === NAME &&
                        typeof CMUMETERS === 'object' && CMUMETERS && typeof CMUMETERS.interceptBack === 'function' &&
                        CMUMETERS.interceptBack()) {
                    return;
                }
                return origCtrl.apply(this, arguments);
            };
        }
        if (typeof log === 'object' && log && log.info) { log.info('cmu-tune meters: Applications entry installed'); }
        return true;
    }

    // for tests
    if (typeof window === 'object' && window) {
        window.cmumetersHookState = state;
        window.cmumetersHookInstall = install;
    }

    var tries = 0;
    (function retry() {
        if (install()) { return; }
        tries += 1;
        if (tries < 120) { setTimeout(retry, 500); }   // the system app may not be registered yet
    })();
})();
