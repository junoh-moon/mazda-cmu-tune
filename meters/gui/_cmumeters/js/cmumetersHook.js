/*
 * cmu-tune Meters: Applications list entry and screen routing (Opera Presto 2.12, ES5 only).
 * Loaded by the one line cmu-tune adds to systemApp.js (_initApplicationsDataList).
 *
 * MMUI (the native UI controller) only switches to screens of apps it knows. Selecting "Meters"
 * therefore sends the event of a stock app this car does not show, Drive Record ("vdt"), and the
 * screen change MMUI answers with is shown as our app instead. Real Drive Record screens (never
 * requested through our entry) pass through untouched. The same idea is used by the community
 * MZD-AIO "additional apps"; this is an independent implementation.
 */
(function () {
    var NAME = '_cmumeters';
    var LABEL = 'Meters';
    var PROXY_APP = 'vdt';                  // stock Drive Record app, not visible on this car
    var PROXY_EVENT = 'SelectDriveRecord';
    var PROXY_CTXT = 'DriveChartDetails';
    var START_CTXT = 'Start';
    var PENDING_MS = 10000;                 // a proxy screen change must follow our selection

    var state = { pending: 0, active: false };

    function rewriteForUs(m) {
        if (!m || typeof m !== 'object') { return; }
        var now = new Date().getTime();
        switch (m.msgType) {
        case 'ctxtChg':
            if (m.uiaId === PROXY_APP && (state.active || (state.pending && now - state.pending < PENDING_MS))) {
                m.uiaId = NAME;
                m.ctxtId = START_CTXT;
                state.active = true;
                state.pending = 0;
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
            if (appData && appData.appName === NAME) { state.pending = new Date().getTime(); }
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
