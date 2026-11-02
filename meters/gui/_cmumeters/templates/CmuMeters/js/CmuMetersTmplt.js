/*
 * cmu-tune Meters dashboard template (Opera Presto 2.12, ES5 only; canvas, the GPU-accelerated
 * path of this engine). Design: design/meters_mockup.html, rules: PHASE2_KO.md section 4.
 *
 * Data: the cmu-tune meters daemon on ws://127.0.0.1:52764 sends a JSON object about every 50 ms
 * (values about 10 Hz; null = no trustworthy value). Bars, needles and the G dot follow the data
 * every frame (time constant 70 ms); numbers change 4 times a second. A value with no fresh data
 * shows "--". The drawing rate is measured and reported to the daemon's log every 10 s.
 *
 * Commander: rotate = next/previous page, press = clear the G maxima (DRIVE), other keys go to
 * the stock handling (BACK leaves). Touch (mouse events, as the stock main menu): swipe left or
 * right = next/previous page, tap a page dot = that page, "< BACK" in the lower left corner leaves.
 */
log.addSrcFile("CmuMetersTmplt.js", "_cmumeters");

var CMUMETERS = {
    URL: "ws://127.0.0.1:52764/",
    W: 800, H: 480,
    PAGES: ["DRIVE", "ENGINE", "VITALS", "QUIET"],
    TAU_MS: 70,
    SWIPE_PX: 80, SWIPE_MS: 800,  // a page swipe: at least this far, at most this long
    BRK_FULL_BAR: 130,           // brake gauges are full at 130 bar (this car, a firm press at a stop: 124)
    SHIFT_MIN: 2000, SHIFT_MAX: 7500, SHIFT_STEP: 100, SHIFT_REARM: 300, BEEP_GAP_MS: 500,
    HOLD_MS: 1000,                // long press on the rpm bar opens the shift alert panel
    BACK_W: 130, BACK_H: 64,      // touch area of "< BACK" in the lower left corner               // bars and dot follow the data with this time constant
    DIGIT_MS: 250,            // numbers change at most 4 times a second
    STALE_MS: 600,            // no message for this long: every value is "--"
    FPS_REPORT_MS: 10000,
    RPM_MAX: 8000, RPM_WARN: 7000, RPM_RED: 7500,
    // coolant (Mazda service data for the SKYACTIV-G 2.0, each with ~3 degC hysteresis like Mazda's own):
    // blue cluster light off at 55 / on at 50; thermostat opens 86.5-89.5 (OK from 85); low fan
    // 100/97, high fan 108/105 (HIGH from 105); red cluster light flashes at 122 (HOT from 120)
    COOL_COLD_OFF: 55, COOL_COLD_ON: 50, COOL_OK_ON: 85, COOL_OK_OFF: 82,
    COOL_HIGH_ON: 105, COOL_HIGH_OFF: 102, COOL_HOT_ON: 120, COOL_HOT_OFF: 117,
    VOLT_LOW: 12.0, VOLT_CRIT: 11.8,   // colour only (cranking dips below these for a moment)
    G_TRAIL_MS: 1500, G_SECTORS: 24,
    C: { bg: "#0b0d0e", ink: "#e8ecea", dim: "#7d8783", line: "#262c2e", cold: "#5aa7e0",
         warn: "#f0a33a", crit: "#e5483b", thr: "#7fcf8f" },
    FONT: "Tipperary, Arial, Helvetica, sans-serif",
    page: 0,                   // kept while the GUI runs, so the dashboard reopens on the same page
    pending: null              // shift alert settings not yet sent to the daemon (kept across screens)
};

/* ---------- data model (no DOM; unit-tested in node) ---------- */

function CmuMetersModel(nowFn)
{
    this.now = nowFn || function () { return new Date().getTime(); };
    this.data = null;          // last message
    this.dataAt = 0;           // receive time
    this.shown = { rpm: 0, thr: 0, brk: 0, gx: 0, gy: 0, v: 0 };
    this.digits = null;        // numbers as drawn, refreshed every DIGIT_MS
    this.digitsAt = 0;
    this.trail = [];           // [{t, x, y}]
    this.gmax = [];
    this.cool = null;          // COLD, WARMING, OK, HIGH, HOT (with hysteresis), null = no value
    this.lastStep = 0;
    // shift alert: kept by the daemon (echoed in every message); a local change wins for 3 s
    this.cfg = { shift: 7000, shon: 1, beep: 1, scale: 0 };
    this.localAt = {};         // per setting: when it was last changed here
    this.armed = false;        // a valid sample below the point was seen: the next rise beeps
    this.fired = false;        // beeped; ready again only SHIFT_REARM below the point
    this.lastBeep = 0;
    this.beepPending = false;
    var i;
    for (i = 0; i < CMUMETERS.G_SECTORS; i++) { this.gmax.push(0); }
}

CmuMetersModel.prototype.onMessage = function (text)
{
    var d;
    try { d = JSON.parse(text); } catch (e) { return false; }
    if (!d || typeof d !== "object") { return false; }
    var prevAt = this.dataAt;
    this.data = d;
    this.dataAt = this.now();
    if (prevAt && this.dataAt - prevAt > CMUMETERS.STALE_MS) { this.armed = false; this.fired = false; }   // a gap is not a rise
    // each setting follows the daemon unless it was changed here in the last 3 s or is not sent yet
    var keys = ["shift", "shon", "beep", "scale"], i, k, q = CMUMETERS.pending;
    for (i = 0; i < keys.length; i++) {
        k = keys[i];
        if (typeof d[k] !== "number") { continue; }
        if (q && q.hasOwnProperty(k)) { continue; }
        if (this.dataAt - (this.localAt[k] || 0) <= 3000) { continue; }
        this.cfg[k] = (k === "shift" || k === "scale") ? d[k] : (d[k] ? 1 : 0);
    }
    this._shiftCheck(typeof d.rpm === "number" && isFinite(d.rpm) && d.live ? d.rpm : null);
    return true;
};

/* shift beep: one switch. On = the mark on the ENGINE bar, a beep when the rpm rises through it
 * and the QUIET strip flashing above it; off = none of these. (The daemon keeps two flags, shon
 * and beep; both follow this switch.) */
CmuMetersModel.prototype.shiftOn = function ()
{
    return !!(this.cfg.shon && this.cfg.beep);
};

/* one beep when the rpm rises through the set point; armed again only below it by SHIFT_REARM */
CmuMetersModel.prototype._shiftCheck = function (rpm)
{
    var c = this.cfg, t = this.now();
    if (rpm === null || !this.shiftOn()) { this.armed = false; this.fired = false; return; }
    if (rpm < c.shift) {
        if (this.fired && rpm < c.shift - CMUMETERS.SHIFT_REARM) { this.fired = false; }
        if (!this.fired) { this.armed = true; }
        return;
    }
    if (this.armed) {
        this.armed = false;
        this.fired = true;
        if (t - this.lastBeep >= CMUMETERS.BEEP_GAP_MS) { this.lastBeep = t; this.beepPending = true; }
    }
};

CmuMetersModel.prototype.setCfg = function (k, v)
{
    if (k === "shift") {
        v = Math.round(v / CMUMETERS.SHIFT_STEP) * CMUMETERS.SHIFT_STEP;
        v = Math.max(CMUMETERS.SHIFT_MIN, Math.min(CMUMETERS.SHIFT_MAX, v));
    }
    this.cfg[k] = v;
    this.localAt[k] = this.now();
};

/* value of key, or null when missing, stale or not a number */
CmuMetersModel.prototype.val = function (key)
{
    if (!this.data || this.now() - this.dataAt > CMUMETERS.STALE_MS) { return null; }
    var v = this.data[key];
    return (typeof v === "number" && isFinite(v)) ? v : null;
};

CmuMetersModel.prototype.resetMax = function ()
{
    var i;
    for (i = 0; i < this.gmax.length; i++) { this.gmax[i] = 0; }
};

/* advance the smoothed values to time t (called every frame) */
CmuMetersModel.prototype.step = function ()
{
    var t = this.now(), dt = this.lastStep ? Math.min(t - this.lastStep, 200) : 0;
    var k = dt > 0 ? 1 - Math.exp(-dt / CMUMETERS.TAU_MS) : 1;
    var s = this.shown, self = this;
    this.lastStep = t;
    function follow(name, target) {
        if (target === null) { s[name] = null; return; }
        s[name] = (s[name] === null || s[name] === undefined) ? target : s[name] + (target - s[name]) * k;
    }
    follow("rpm", this.val("rpm"));
    follow("thr", this.val("thr"));
    follow("brk", this.val("brk"));
    follow("v", this.val("v"));
    var ax = this.val("ax"), ay = this.val("ay");
    // the dot moves the way the body is pushed: braking (ax < 0) up (screen y smaller), a left
    // turn (ay > 0, centripetal toward the left) pushes the body right (screen x larger)
    follow("gx", ay);
    follow("gy", ax === null ? null : ax);
    if (s.gx !== null && s.gy !== null) {
        this.trail.push({ t: t, x: s.gx, y: s.gy });
        var r = Math.sqrt(s.gx * s.gx + s.gy * s.gy);
        var a = Math.atan2(-s.gy, s.gx);          // screen up = braking
        var sec = Math.floor(((a + 2 * Math.PI) % (2 * Math.PI)) / (2 * Math.PI) * CMUMETERS.G_SECTORS) % CMUMETERS.G_SECTORS;
        if (r > this.gmax[sec]) { this.gmax[sec] = Math.min(r, 1.5); }
    }
    while (this.trail.length && t - this.trail[0].t > CMUMETERS.G_TRAIL_MS) { this.trail.shift(); }

    // coolant state with hysteresis at every boundary
    var ct = this.val("ct"), K = CMUMETERS, st = this.cool;
    if (ct === null) { this.cool = null; }
    else {
        if (st === null) {   // first value: plain thresholds
            st = ct >= K.COOL_HOT_ON ? "HOT" : ct >= K.COOL_HIGH_ON ? "HIGH" : ct >= K.COOL_OK_ON ? "OK" : ct >= K.COOL_COLD_OFF ? "WARMING" : "COLD";
        }
        if (ct >= K.COOL_HOT_ON) { st = "HOT"; }
        else if (st === "HOT" && ct > K.COOL_HOT_OFF) { st = "HOT"; }
        else if (ct >= K.COOL_HIGH_ON || ((st === "HOT" || st === "HIGH") && ct > K.COOL_HIGH_OFF)) { st = "HIGH"; }
        else if (ct >= K.COOL_OK_ON || ((st === "HOT" || st === "HIGH" || st === "OK") && ct > K.COOL_OK_OFF)) { st = "OK"; }
        else if (ct >= K.COOL_COLD_OFF || (st !== "COLD" && ct > K.COOL_COLD_ON)) { st = "WARMING"; }
        else { st = "COLD"; }
        this.cool = st;
    }

    if (!this.digits || t - this.digitsAt >= CMUMETERS.DIGIT_MS) {
        this.digitsAt = t;
        var round = cmuRound;
        this.digits = {
            v: round(self.val("v"), 1),
            rpm: round(self.val("rpm"), 50),
            gear: self.val("gear"),
            lat: round(self.val("ay"), 0.02),
            lon: round(self.val("ax"), 0.02),
            thr: round(self.val("thr"), 1),
            brk: round(self.val("brk"), 1),
            ct: self.val("ct"), it: self.val("it"), ot: self.val("ot"),
            volt: round(self.val("volt"), 0.1)
        };
    }
};

CmuMetersModel.prototype.coolState = function ()
{
    return this.val("ct") === null ? null : this.cool;
};

function cmuRound(v, step)
{
    return v === null ? null : Math.round(v / step) * step;
}

function cmuFmt(v, decimals, unit)
{
    if (v === null || v === undefined) { return "--"; }
    var s = decimals > 0 ? v.toFixed(decimals) : String(Math.round(v));
    if (decimals === 0 && Math.abs(v) >= 1000) { s = s.replace(/\B(?=(\d{3})+(?!\d))/g, ","); }
    if (s.charAt(0) === "-") {
        s = (/[1-9]/.test(s) ? "\u2212" : "") + s.substring(1);   // "-0" and "-0.00" show without a sign
    }
    return unit ? s + unit : s;
}

/* ---------- template ---------- */

function CmuMetersTmplt(uiaId, parentDiv, templateID, controlProperties)
{
    this.divElt = null;
    this.templateName = "CmuMetersTmplt";
    this.properties = {
        "statusBarVisible" : false,
        "leftButtonVisible" : false,
        "rightChromeVisible" : false,
        "hasActivePanel" : false,
        "isDialog" : false
    };
    this.divElt = document.createElement("div");
    this.divElt.id = templateID;
    this.divElt.className = "CmuMetersTmplt";
    this.canvas = document.createElement("canvas");
    this.canvas.width = CMUMETERS.W;
    this.canvas.height = CMUMETERS.H;
    this.canvas.className = "CmuMetersCanvas";
    this.divElt.appendChild(this.canvas);
    parentDiv.appendChild(this.divElt);
    this.ctx = this.canvas.getContext("2d");

    this.model = new CmuMetersModel();
    this.ws = null;
    this.alive = true;
    this.frames = 0;
    this.drawMs = 0;
    this.fpsSince = new Date().getTime();
    this._down = null;
    this._downHandler = this._onDown.bind(this);
    this._upHandler = this._onUp.bind(this);
    this.divElt.addEventListener("mousedown", this._downHandler, false);
    this.divElt.addEventListener("mouseup", this._upHandler, false);
    this._moveHandler = this._onMove.bind(this);
    this.divElt.addEventListener("mousemove", this._moveHandler, false);
    this.panel = false;          // shift alert panel (plan A) is open
    this.drag = null;            // dragging the shift mark (plan B)
    this.toast = null;           // { text, until }
    this._holdTimer = null;
    this._knobDown = false;      // the knob is pressed (selectStart came, select not yet)
    this._knobTimer = null;
    this._holdFired = false;     // this press already became a long press
    var me = this;
    // the stock BACK key is handled by the framework before templates see it; the hook asks this
    // first, so BACK closes an open panel instead of leaving Meters
    CMUMETERS.interceptBack = function () {
        if (!me.panel) { return false; }
        me.panel = false;
        return true;
    };
    if (CMUMETERS.pending) {   // changes not yet sent from an earlier screen
        for (var pk in CMUMETERS.pending) { if (CMUMETERS.pending.hasOwnProperty(pk)) { this.model.setCfg(pk, CMUMETERS.pending[pk]); } }
    }
    this._connect();
    this._loop();
}

CmuMetersTmplt.prototype._connect = function ()
{
    var self = this;
    if (!this.alive) { return; }
    try {
        this.ws = new WebSocket(CMUMETERS.URL);
    } catch (e) {
        this.ws = null;
        this._reconnectTimer = setTimeout(function () { self._connect(); }, 2000);
        return;
    }
    this.ws.onopen = function () { self._flush(); };
    this.ws.onmessage = function (ev) {
        self._flush();
        self.model.onMessage(ev.data);
        if (self.model.beepPending) { self.model.beepPending = false; self._beep(); }
    };
    this.ws.onclose = function () {
        self.ws = null;
        if (self.alive) { self._reconnectTimer = setTimeout(function () { self._connect(); }, 2000); }
    };
    this.ws.onerror = function () { /* onclose follows */ };
};

CmuMetersTmplt.prototype._loop = function ()
{
    var self = this;
    if (!this.alive) { return; }
    var t0 = new Date().getTime();
    this.model.step();
    this._draw();
    var t1 = new Date().getTime();
    this.frames += 1;
    this.drawMs += t1 - t0;
    if (t1 - this.fpsSince >= CMUMETERS.FPS_REPORT_MS) {
        var secs = (t1 - this.fpsSince) / 1000;
        var report = '{"fps":' + (this.frames / secs).toFixed(1) + ',"draw_ms":' + (this.drawMs / this.frames).toFixed(1) +
                     ',"page":"' + CMUMETERS.PAGES[CMUMETERS.page] + '"}';
        try { if (this.ws && this.ws.readyState === 1) { this.ws.send(report); } } catch (e) { /* next time */ }
        this.frames = 0; this.drawMs = 0; this.fpsSince = t1;
    }
    var raf = window.requestAnimationFrame || window.oRequestAnimationFrame;
    if (raf) { this._raf = raf.call(window, function () { self._loop(); }); }
    else { this._timer = setTimeout(function () { self._loop(); }, 16); }   // as fast as the engine allows
};

CmuMetersTmplt.prototype._setPage = function (p)
{
    var n = CMUMETERS.PAGES.length;
    CMUMETERS.page = ((p % n) + n) % n;
};

CmuMetersTmplt.prototype._point = function (ev)
{
    var rect = this.canvas.getBoundingClientRect ? this.canvas.getBoundingClientRect() : { left: 0, top: 0, width: CMUMETERS.W, height: CMUMETERS.H };
    return { x: (ev.clientX - rect.left) * CMUMETERS.W / (rect.width || CMUMETERS.W),
             y: (ev.clientY - rect.top) * CMUMETERS.H / (rect.height || CMUMETERS.H) };
};

CmuMetersTmplt.prototype._beep = function ()
{
    // the stock touch beep (system beep, no audio stream: music is not interrupted). It follows
    // Settings > Sound > Beep and is held back by the system during calls and voice recognition
    try { if (framework.common && framework.common.beep) { framework.common.beep("Short", "Touch"); } } catch (e) { /* no beep */ }
};

// settings go to the daemon (which keeps them); while it is not reachable they wait here and
// win over what the daemon echoes, then go out as soon as the socket is open again
CmuMetersTmplt.prototype._send = function (obj)
{
    var k;
    if (!CMUMETERS.pending) { CMUMETERS.pending = {}; }   // outlives the screen: sent on the next connection
    for (k in obj) { if (obj.hasOwnProperty(k)) { CMUMETERS.pending[k] = obj[k]; } }
    this._flush();
};

CmuMetersTmplt.prototype._flush = function ()
{
    var k, parts = [], q = CMUMETERS.pending;
    if (!q) { return; }
    if (!this.ws || this.ws.readyState !== 1) { return; }
    for (k in q) { if (q.hasOwnProperty(k)) { parts.push('"' + k + '":' + q[k]); } }
    try { this.ws.send('{"set":1,' + parts.join(",") + "}"); CMUMETERS.pending = null; } catch (e) { /* next message */ }
};

CmuMetersTmplt.prototype._setShift = function (rpm, save)
{
    this.model.setCfg("shift", rpm);
    if (save) { this._send({ shift: this.model.cfg.shift }); }
};

CmuMetersTmplt.prototype._toast = function (text)
{
    this.toast = { text: text, until: new Date().getTime() + 1500 };
};

CmuMetersTmplt.prototype._toggleBeep = function ()
{
    var on = this.model.shiftOn() ? 0 : 1;
    this.model.setCfg("shon", on); this.model.setCfg("beep", on);
    this._send({ shon: on, beep: on });
    this._toast(on ? "SHIFT BEEP ON" : "SHIFT BEEP OFF");
};

// ENGINE uses TRACK when chosen, or in AUTO when the shift point is 5,000 or more (the TRACK knee
// 4,000 + 1,000: from there the last 1,000 rpm before the point are all in the wide part)
CmuMetersTmplt.prototype._track = function ()
{
    var c = this.model.cfg;
    if (this.drag) { return this.drag.track; }   // one scale for a whole drag; AUTO decides again after it
    return c.scale === 2 || (c.scale === 0 && c.shift >= 5000);
};

CmuMetersTmplt.prototype._rpmX = function (rpm)   // x on the ENGINE bar
{
    return 24 + (this._track() ? cmuTrackF(rpm) : Math.max(0, Math.min(1, rpm / CMUMETERS.RPM_MAX))) * 752;
};

CmuMetersTmplt.prototype._xRpm = function (x)   // the inverse, for dragging the mark
{
    var f = (x - 24) / 752;
    return this._track() ? cmuTrackInv(f) : Math.max(0, Math.min(1, f)) * CMUMETERS.RPM_MAX;
};

CmuMetersTmplt.prototype._markX = function ()
{
    return this._rpmX(this.model.cfg.shift);
};

CmuMetersTmplt.prototype._onDown = function (ev)
{
    var p = this._point(ev), self = this, page = CMUMETERS.PAGES[CMUMETERS.page];
    this._down = { x: p.x, y: p.y, t: new Date().getTime() };
    if (this.panel || page !== "ENGINE") { return; }
    if (this.model.shiftOn() && p.y > 30 && p.y < 150 && Math.abs(p.x - this._markX()) < 40) {
        this.drag = { moved: false, track: this._track() };   // plan B: the mark follows the finger
    } else if (p.y > 40 && p.y < 136) {     // plan A: hold the bar for the panel
        this._holdTimer = setTimeout(function () { self._holdTimer = null; self._down = null; self.panel = true; }, CMUMETERS.HOLD_MS);
    }
};

CmuMetersTmplt.prototype._onMove = function (ev)
{
    var p = this._point(ev), d = this._down;
    if (!d) { return; }
    if (this._holdTimer && (Math.abs(p.x - d.x) > 20 || Math.abs(p.y - d.y) > 20)) { clearTimeout(this._holdTimer); this._holdTimer = null; }
    if (this.drag && Math.abs(p.x - d.x) > 8) {
        this.drag.moved = true;
        this._setShift(this._xRpm(p.x), false);
    }
};

CmuMetersTmplt.prototype._onUp = function (ev)
{
    var d = this._down, p = this._point(ev);
    this._down = null;
    if (this._holdTimer) { clearTimeout(this._holdTimer); this._holdTimer = null; }
    if (this.drag) {
        var moved = this.drag.moved, rpm = this._xRpm(p.x);   // still on the drag's scale
        this.drag = null;
        if (moved) { this._setShift(rpm, true); }
        else { this.panel = true; }        // a tap on the mark opens the panel
        return;
    }
    if (!d) { return; }
    var dx = p.x - d.x, dy = p.y - d.y;
    if (this.panel) {
        if (Math.abs(dx) <= 20 && Math.abs(dy) <= 20) { this._onPanelTap(p.x, p.y); }
        return;
    }
    // swipe: mostly sideways, far enough, not a slow drag (the finger moves the page like a phone)
    if (Math.abs(dx) >= CMUMETERS.SWIPE_PX && Math.abs(dx) > 1.5 * Math.abs(dy) &&
            new Date().getTime() - d.t <= CMUMETERS.SWIPE_MS) {
        this._setPage(CMUMETERS.page + (dx < 0 ? 1 : -1));
        return;
    }
    if (Math.abs(dx) > 20 || Math.abs(dy) > 20) { return; }   // neither a swipe nor a tap
    this._onTap(p.x, p.y);
};

// panel layout (plan A): - and + change 100 rpm, BEEP on/off, ALERT on/off; outside closes
var CMU_PANEL = { x: 150, y: 30, w: 500, h: 400,
                  minus: [180, 90, 110, 84], plus: [510, 90, 110, 84], beep: [180, 210, 440, 70],
                  scale: [[180, 330, 140, 64], [330, 330, 140, 64], [480, 330, 140, 64]] };   // LINEAR, AUTO, TRACK
var CMU_SCALES = [1, 0, 2];   // the scale value of each button (0 auto, 1 linear, 2 track)

function cmuIn(r, x, y) { return x >= r[0] && x <= r[0] + r[2] && y >= r[1] && y <= r[1] + r[3]; }

CmuMetersTmplt.prototype._onPanelTap = function (x, y)
{
    var P = CMU_PANEL, c = this.model.cfg;
    if (!cmuIn([P.x, P.y, P.w, P.h], x, y)) { this.panel = false; return; }
    if (cmuIn(P.minus, x, y)) { this._setShift(c.shift - CMUMETERS.SHIFT_STEP, true); }
    else if (cmuIn(P.plus, x, y)) { this._setShift(c.shift + CMUMETERS.SHIFT_STEP, true); }
    else if (cmuIn(P.beep, x, y)) { this._toggleBeep(); }
    else {
        for (var i = 0; i < P.scale.length; i++) {
            if (cmuIn(P.scale[i], x, y)) { this.model.setCfg("scale", CMU_SCALES[i]); this._send({ scale: CMU_SCALES[i] }); }
        }
    }
};

CmuMetersTmplt.prototype._onTap = function (x, y)
{
    if (x < CMUMETERS.BACK_W && y > CMUMETERS.H - CMUMETERS.BACK_H) {   // lower left corner
        framework.sendEventToMmui("common", "Global.GoBack");   // what the BACK key sends
        return;
    }
    if (y > 430) {   // page dots: 4 targets of 60 px around x = 370..430
        var i = Math.round((x - 370) / 20);
        if (i >= 0 && i < CMUMETERS.PAGES.length && Math.abs(x - (370 + i * 20)) < 30) { this._setPage(i); }
    }
};

/* ---------- drawing ---------- */

CmuMetersTmplt.prototype._text = function (x, y, s, size, color, align, bold)
{
    var c = this.ctx;
    c.font = (bold ? "bold " : "") + size + "px " + CMUMETERS.FONT;
    c.fillStyle = color;
    c.textAlign = align || "left";
    c.textBaseline = "alphabetic";
    c.fillText(s, x, y);
};

CmuMetersTmplt.prototype._rect = function (x, y, w, h, color)
{
    this.ctx.fillStyle = color;
    this.ctx.fillRect(x, y, w, h);
};

CmuMetersTmplt.prototype._vbar = function (x, y, w, h, frac, color, label)
{
    var C = CMUMETERS.C;
    this._rect(x, y, w, h, C.line);
    if (frac !== null) {
        frac = Math.max(0, Math.min(1, frac));
        this._rect(x, y + h * (1 - frac), w, h * frac, color);
    }
    this._text(x + w / 2, y + h + 26, label, 16, C.dim, "center");
};

CmuMetersTmplt.prototype._hbar = function (x, y, w, h, frac, color)
{
    this._rect(x, y, w, h, CMUMETERS.C.line);
    if (frac !== null) { this._rect(x, y, w * Math.max(0, Math.min(1, frac)), h, color); }
};

CmuMetersTmplt.prototype._back = function (quiet)
{
    this._text(24, 462, "\u2039 BACK", 16, quiet ? "#5c6461" : CMUMETERS.C.dim, "left", true);
};

CmuMetersTmplt.prototype._dots = function ()
{
    var c = this.ctx, i;
    for (i = 0; i < CMUMETERS.PAGES.length; i++) {
        c.beginPath();
        c.arc(370 + i * 20, 462, 4, 0, 2 * Math.PI, false);
        c.fillStyle = i === CMUMETERS.page ? CMUMETERS.C.ink : CMUMETERS.C.line;
        c.fill();
    }
};

// TRACK rpm scale (GR86 style): 0-4,000 in the first 20 % of the bar, 4,000-8,000 in the other 80 %
function cmuTrackF(r) { r = Math.max(0, Math.min(CMUMETERS.RPM_MAX, r)); return r <= 4000 ? 0.2 * r / 4000 : 0.2 + 0.8 * (r - 4000) / 4000; }
function cmuTrackInv(f) { f = Math.max(0, Math.min(1, f)); return f <= 0.2 ? f / 0.2 * 4000 : 4000 + (f - 0.2) / 0.8 * 4000; }

// colour of a lit rpm segment: cool green low, white in the middle, amber to red at the top
var CMU_RPM_STOPS = [[0, [60, 127, 108]], [4500, [232, 236, 234]], [6200, [240, 210, 122]],
                     [7000, [240, 163, 58]], [7500, [229, 72, 59]], [8000, [229, 72, 59]]];

function cmuRpmColor(rpm)
{
    var i, a, b, f;
    for (i = 1; i < CMU_RPM_STOPS.length; i++) {
        a = CMU_RPM_STOPS[i - 1]; b = CMU_RPM_STOPS[i];
        if (rpm <= b[0]) {
            f = (rpm - a[0]) / (b[0] - a[0]);
            return "rgb(" + Math.round(a[1][0] + (b[1][0] - a[1][0]) * f) + "," + Math.round(a[1][1] + (b[1][1] - a[1][1]) * f) +
                   "," + Math.round(a[1][2] + (b[1][2] - a[1][2]) * f) + ")";
        }
    }
    return "rgb(229,72,59)";
}

CmuMetersTmplt.prototype._rpmBar = function (y, h, rpm, segs, track)
{
    var C = CMUMETERS.C, i, w = 752 / segs, key = segs + (track ? "t" : "l");
    function at(f) { return track ? cmuTrackInv(f) : f * CMUMETERS.RPM_MAX; }   // rpm at a bar fraction
    if (!this._rpmCols) { this._rpmCols = {}; }
    if (!this._rpmCols[key]) {   // colours per segment, computed once per layout
        this._rpmCols[key] = [];
        for (i = 0; i < segs; i++) { this._rpmCols[key].push(cmuRpmColor(at((i + 0.5) / segs))); }
    }
    for (i = 0; i < segs; i++) {
        var lo = at(i / segs);
        var off = lo >= CMUMETERS.RPM_RED ? "#3a2422" : C.line;   // the red zone stays visible when unlit
        this._rect(24 + i * w + 1, y, w - 3, h, (rpm !== null && lo < rpm) ? this._rpmCols[key][i] : off);
    }
};

CmuMetersTmplt.prototype._rpmScale = function (y)   // ticks every 500 rpm, numbers every 1000
{
    var C = CMUMETERS.C, k, x, track = this._track();
    for (k = 0; k <= CMUMETERS.RPM_MAX; k += 500) {
        if (track && k < 4000 && k % 1000) { continue; }   // the narrow part: whole thousands only
        x = this._rpmX(k);
        var major = k % 1000 === 0, knee = track && k === 4000;
        this._rect(Math.round(x) - 1, y, knee ? 3 : 2, knee ? 14 : (major ? 9 : 5), knee ? C.ink : (k >= CMUMETERS.RPM_RED ? C.crit : C.dim));
        if (major && (!track || k >= 4000 || k % 2000 === 0)) {
            this._text(x, y + 28, String(k / 1000), 16, k >= CMUMETERS.RPM_RED ? C.crit : C.dim,
                       k === 0 ? "left" : (k === CMUMETERS.RPM_MAX ? "right" : "center"));
        }
    }
};

// the shift beep point on the rpm bar: line and triangle (none when the shift beep is off)
CmuMetersTmplt.prototype._shiftMark = function (y, h)
{
    var c = this.ctx, m = this.model.cfg, C = CMUMETERS.C, x = this._markX();
    if (!this.model.shiftOn()) { return; }
    this._rect(Math.round(x) - 1, y - 8, 3, h + 16, C.ink);
    c.beginPath(); c.moveTo(x - 8, y - 18); c.lineTo(x + 8, y - 18); c.lineTo(x, y - 8); c.closePath();
    c.fillStyle = C.ink; c.fill();
    if (this.drag && this.drag.moved) {   // the value while dragging, under the finger's side
        this._text(Math.max(80, Math.min(720, x)), y + h + 70, cmuFmt(m.shift, 0) + " rpm", 28, C.ink, "center", true);
    }
};

CmuMetersTmplt.prototype._drawPanel = function ()
{
    var P = CMU_PANEL, C = CMUMETERS.C, m = this.model.cfg, self = this;
    this.ctx.globalAlpha = 0.62; this._rect(0, 0, CMUMETERS.W, CMUMETERS.H, "#000000"); this.ctx.globalAlpha = 1;
    this._rect(P.x, P.y, P.w, P.h, "#15191a");
    function button(r, label, on) {
        if (on) { self._rect(r[0], r[1], r[2], r[3], C.ink); }
        else { self.ctx.strokeStyle = C.dim; self.ctx.lineWidth = 2; self.ctx.strokeRect(r[0], r[1], r[2], r[3]); }
        self._text(r[0] + r[2] / 2, r[1] + r[3] / 2 + 9, label, 24, on ? C.bg : C.ink, "center", true);
    }
    this._text(400, 70, "SHIFT BEEP", 20, C.dim, "center");
    button(P.minus, "\u2212", false); button(P.plus, "+", false);
    this._text(400, 150, cmuFmt(m.shift, 0), 60, this.model.shiftOn() ? C.ink : C.dim, "center", true);
    this._text(400, 176, "rpm", 16, C.dim, "center");
    button(P.beep, this.model.shiftOn() ? "SHIFT BEEP ON" : "SHIFT BEEP OFF", this.model.shiftOn());
    this._text(400, 318, "RPM SCALE", 16, C.dim, "center");
    var names = ["LINEAR", "AUTO", "TRACK"], i;
    for (i = 0; i < names.length; i++) { button(P.scale[i], names[i], m.scale === CMU_SCALES[i]); }
};

CmuMetersTmplt.prototype._coolChip = function ()
{
    var st = this.model.coolState();
    if (st === "COLD" || st === "WARMING") { this._text(776, 36, st, 18, CMUMETERS.C.cold, "right", true); }
    // HIGH and HOT show as the band over the top (_warning)
};

CmuMetersTmplt.prototype._warning = function ()
{
    var st = this.model.coolState();
    if (st !== "HIGH" && st !== "HOT") { return; }
    var C = CMUMETERS.C, ct = this.model.val("ct"), hot = st === "HOT", ink = hot ? "#ffffff" : "#111111";
    this._rect(0, 0, CMUMETERS.W, 78, hot ? C.crit : C.warn);
    this._text(24, 50, hot ? "COOLANT HOT" : "COOLANT HIGH", 30, ink, "left", true);
    this._text(776, 50, cmuFmt(ct, 0, " \u00b0C"), 30, ink, "right", true);
};

CmuMetersTmplt.prototype._drawDrive = function ()
{
    var C = CMUMETERS.C, c = this.ctx, m = this.model, s = m.shown, d = m.digits || {};
    var cx = 250, cy = 245, r = 185, i;
    this._text(24, 36, "DRIVE", 18, C.dim);
    this._coolChip();
    c.strokeStyle = C.line; c.lineWidth = 2;
    c.beginPath(); c.arc(cx, cy, r, 0, 2 * Math.PI, false); c.stroke();
    c.lineWidth = 1.5;
    c.beginPath(); c.arc(cx, cy, r / 2, 0, 2 * Math.PI, false); c.stroke();
    c.beginPath(); c.moveTo(cx - r, cy); c.lineTo(cx + r, cy); c.moveTo(cx, cy - r); c.lineTo(cx, cy + r); c.stroke();
    // maxima per direction (dashed outline is not in this engine for sure: dotted by short segments)
    c.strokeStyle = C.dim; c.lineWidth = 1.5;
    for (i = 0; i < m.gmax.length; i++) {
        if (m.gmax[i] <= 0) { continue; }
        var a0 = (i / m.gmax.length) * 2 * Math.PI, a1 = ((i + 0.6) / m.gmax.length) * 2 * Math.PI;
        var rr = Math.min(m.gmax[i], 1.2) * r;
        c.beginPath(); c.arc(cx, cy, rr, -a1, -a0, false); c.stroke();
    }
    this._text(cx, 52, "BRAKE", 14, C.dim, "center");
    this._text(cx, 452, "ACCEL", 14, C.dim, "center");
    this._text(52, 250, "L", 16, C.dim, "center");
    this._text(448, 250, "R", 16, C.dim, "center");
    this._text(412, 85, "MAX", 14, C.dim);
    this._text(412, 106, "1.0 g", 14, C.dim);
    for (i = 0; i < m.trail.length; i += 3) {
        var p = m.trail[i];
        c.globalAlpha = 0.12 + 0.5 * (i / Math.max(1, m.trail.length));
        c.beginPath(); c.arc(cx + Math.max(-1.2, Math.min(1.2, p.x)) * r, cy + Math.max(-1.2, Math.min(1.2, p.y)) * r, 5, 0, 2 * Math.PI, false);
        c.fillStyle = C.ink; c.fill();
    }
    c.globalAlpha = 1;
    if (s.gx !== null && s.gy !== null) {
        c.beginPath(); c.arc(cx + Math.max(-1.2, Math.min(1.2, s.gx)) * r, cy + Math.max(-1.2, Math.min(1.2, s.gy)) * r, 14, 0, 2 * Math.PI, false);
        c.fillStyle = C.ink; c.fill();
    }
    this._vbar(520, 90, 46, 250, s.thr === null ? null : s.thr / 100, C.thr, "THR");
    this._vbar(600, 90, 46, 250, s.brk === null ? null : s.brk / CMUMETERS.BRK_FULL_BAR, C.crit, "BRK");
    this._text(543, 80, cmuFmt(d.thr, 0, " %"), 15, d.thr === null || d.thr === undefined ? C.dim : C.ink, "center", true);
    this._text(623, 80, cmuFmt(d.brk, 0, " bar"), 15, d.brk === null || d.brk === undefined ? C.dim : C.ink, "center", true);
    this._text(690, 120, "LAT", 15, C.dim); this._text(690, 156, cmuFmt(d.lat === null || d.lat === undefined ? null : Math.abs(d.lat), 2), 36, d.lat === null ? C.dim : C.ink, "left", true);
    this._text(690, 210, "LONG", 15, C.dim); this._text(690, 246, cmuFmt(d.lon, 2), 36, d.lon === null ? C.dim : C.ink, "left", true);
    this._text(690, 300, "SPEED", 15, C.dim); this._text(690, 336, cmuFmt(d.v, 0), 36, d.v === null ? C.dim : C.ink, "left", true);
    this._text(690, 390, "GEAR", 15, C.dim); this._text(690, 426, d.gear ? String(d.gear) : "--", 36, d.gear ? C.ink : C.dim, "left", true);
};

CmuMetersTmplt.prototype._drawEngine = function ()
{
    var C = CMUMETERS.C, m = this.model, s = m.shown, d = m.digits || {};
    this._text(24, 36, "ENGINE", 18, C.dim);
    this._coolChip();
    this._rpmBar(56, 64, s.rpm, 40, this._track());
    this._rpmScale(122);
    // the unit sits at the right of the title line (under the scale it crowded the THROTTLE row);
    // a COLD/WARMING chip takes the corner, then the unit goes left of it
    var chip = m.coolState(), ux = (chip === "COLD" || chip === "WARMING") ? 660 : 776;
    this._text(ux, 36, this._track() ? "\u00d71000 rpm \u00b7 TRACK" : "\u00d71000 rpm", 12, C.dim, "right");
    this._shiftMark(56, 64);
    this._text(24, 200, "RPM", 15, C.dim);
    this._text(24, 250, cmuFmt(d.rpm, 0), 48, d.rpm === null ? C.dim : C.ink, "left", true);
    this._text(270, 390, d.gear ? String(d.gear) : "-", 220, d.gear ? C.ink : C.dim, "center", true);
    this._text(270, 420, "GEAR", 15, C.dim, "center");
    this._text(470, 182, "THROTTLE", 15, C.dim); this._text(770, 182, cmuFmt(d.thr, 0, " %"), 15, C.ink, "right");
    this._hbar(470, 190, 300, 22, s.thr === null ? null : s.thr / 100, C.thr);
    this._text(470, 240, "BRAKE", 15, C.dim); this._text(770, 240, cmuFmt(d.brk, 0, " bar"), 15, C.ink, "right");
    this._hbar(470, 248, 300, 22, s.brk === null ? null : s.brk / CMUMETERS.BRK_FULL_BAR, C.crit);
    this._text(470, 312, "OUTSIDE", 15, C.dim); this._text(470, 348, cmuFmt(d.ot, 0, " \u00b0C"), 36, d.ot === null ? C.dim : C.ink, "left", true);
    this._text(640, 312, "INTAKE", 15, C.dim); this._text(640, 348, cmuFmt(d.it, 0, " \u00b0C"), 36, d.it === null ? C.dim : C.ink, "left", true);
    this._text(470, 392, "SPEED", 15, C.dim); this._text(470, 428, cmuFmt(d.v, 0), 36, d.v === null ? C.dim : C.ink, "left", true);
    this._text(640, 392, "COOLANT", 15, C.dim); this._text(640, 428, cmuFmt(d.ct, 0, " \u00b0C"), 36, d.ct === null ? C.dim : C.ink, "left", true);
};

CmuMetersTmplt.prototype._drawVitals = function ()
{
    var C = CMUMETERS.C, m = this.model, d = m.digits || {};
    var x0 = 24, w = 752, lo = 20, hi = 130;
    function px(v) { return x0 + (v - lo) / (hi - lo) * w; }
    this._text(24, 36, "VITALS", 18, C.dim);
    this._text(24, 96, "COOLANT", 18, C.dim);
    this._text(24, 214, cmuFmt(d.ct, 0), 120, d.ct === null ? C.dim : C.ink, "left", true);
    this._text(24 + (d.ct === null ? 120 : (String(Math.round(d.ct)).length * 66)), 214, "\u00b0C", 40, C.dim);
    var st = m.coolState();
    if (st) {
        var col = st === "HOT" ? C.crit : st === "HIGH" ? C.warn : (st === "OK" ? C.dim : C.cold);
        var c = this.ctx;
        c.strokeStyle = col; c.lineWidth = 2;
        c.beginPath();
        c.moveTo(590, 120); c.lineTo(746, 120); c.arc(746, 150, 30, -Math.PI / 2, Math.PI / 2, false);
        c.lineTo(590, 180); c.arc(590, 150, 30, Math.PI / 2, 3 * Math.PI / 2, false); c.stroke();
        this._text(668, 160, st, 26, col, "center", true);
    }
    this._rect(px(20), 262, px(55) - px(20), 14, "rgba(90,167,224,0.55)");
    this._rect(px(55), 262, px(85) - px(55), 14, "rgba(90,167,224,0.25)");
    this._rect(px(85), 262, px(105) - px(85), 14, C.line);
    this._rect(px(105), 262, px(120) - px(105), 14, C.warn);
    this._rect(px(120), 262, px(130) - px(120), 14, C.crit);
    if (d.ct !== null && d.ct !== undefined) {
        var mx = px(Math.max(lo, Math.min(hi, d.ct))), cc = this.ctx;
        cc.beginPath(); cc.moveTo(mx, 254); cc.lineTo(mx - 10, 238); cc.lineTo(mx + 10, 238); cc.closePath();
        cc.fillStyle = C.ink; cc.fill();
    }
    this._text(px(20), 300, "20", 14, C.dim); this._text(px(55), 300, "55", 14, C.dim, "center");
    this._text(px(85), 300, "85", 14, C.dim, "center"); this._text(px(105), 300, "105", 14, C.dim, "center");
    this._text(px(120), 300, "120", 14, C.dim, "center"); this._text(px(130), 300, "130", 14, C.dim, "right");
    this._rect(24, 330, 752, 1, C.line);
    this._text(24, 368, "INTAKE", 15, C.dim); this._text(24, 410, cmuFmt(d.it, 0, " \u00b0C"), 36, d.it === null ? C.dim : C.ink, "left", true);
    this._text(214, 368, "GEAR", 15, C.dim); this._text(214, 410, d.gear ? String(d.gear) : "--", 36, d.gear ? C.ink : C.dim, "left", true);
    this._text(404, 368, "OUTSIDE", 15, C.dim); this._text(404, 410, cmuFmt(d.ot, 0, " \u00b0C"), 36, d.ot === null ? C.dim : C.ink, "left", true);
    var vcol = d.volt === null || d.volt === undefined ? C.dim : (d.volt <= CMUMETERS.VOLT_CRIT ? C.crit : (d.volt < CMUMETERS.VOLT_LOW ? C.warn : C.ink));
    this._text(594, 368, "VOLTAGE", 15, C.dim); this._text(594, 410, cmuFmt(d.volt, 1, " V"), 36, vcol, "left", true);
};

CmuMetersTmplt.prototype._drawQuiet = function ()
{
    var m = this.model, s = m.shown, d = m.digits || {};
    var flash = m.shiftOn() && s.rpm !== null && s.rpm >= m.cfg.shift && (Math.floor(m.now() / 250) % 2 === 0);
    if (flash) { this._rect(0, 0, CMUMETERS.W, 14, CMUMETERS.C.warn); }
    else { this._rpmBar(0, 14, s.rpm, 60); }
    this._text(776, 456, d.gear ? String(d.gear) : "", 54, "#5c6461", "right", true);
};

CmuMetersTmplt.prototype._draw = function ()
{
    var page = CMUMETERS.PAGES[CMUMETERS.page];
    this._rect(0, 0, CMUMETERS.W, CMUMETERS.H, page === "QUIET" ? "#000000" : CMUMETERS.C.bg);
    if (page === "DRIVE") { this._drawDrive(); }
    else if (page === "ENGINE") { this._drawEngine(); }
    else if (page === "VITALS") { this._drawVitals(); }
    else { this._drawQuiet(); }
    if (page !== "QUIET") { this._dots(); }
    this._back(page === "QUIET");
    if (this.panel) { this._drawPanel(); }
    if (this.toast) {
        if (new Date().getTime() > this.toast.until) { this.toast = null; }
        else {
            this._rect(250, 200, 300, 64, "#15191a");
            this._text(400, 242, this.toast.text, 24, CMUMETERS.C.ink, "center", true);
        }
    }
    this._warning();
};

/* ---------- standard template API ---------- */

CmuMetersTmplt.prototype.handleControllerEvent = function (eventID)
{
    var self = this;
    // the knob sends selectStart when pressed and select when released (no hold event): a press
    // held HOLD_MS toggles the shift beep, and its release is then not a press of its own
    if (eventID === "selectStart") {
        if (!this._knobDown) {   // key repeat sends more selectStart while held
            this._knobDown = true;
            this._holdFired = false;
            this._knobTimer = setTimeout(function () {
                self._knobTimer = null;
                if (self._knobDown) { self._holdFired = true; self._toggleBeep(); }
            }, CMUMETERS.HOLD_MS);
        }
        return "consumed";
    }
    if (eventID === "select") {
        var held = this._holdFired;
        this._knobDown = false; this._holdFired = false;
        if (this._knobTimer) { clearTimeout(this._knobTimer); this._knobTimer = null; }
        if (held) { return "consumed"; }
    }
    if (this.panel) {   // the knob adjusts the open panel
        switch (eventID) {
        case "cw": case "right": this._setShift(this.model.cfg.shift + CMUMETERS.SHIFT_STEP, true); return "consumed";
        case "ccw": case "left": this._setShift(this.model.cfg.shift - CMUMETERS.SHIFT_STEP, true); return "consumed";
        case "select": this.panel = false; return "consumed";
        default: break;
        }
    }
    switch (eventID) {
    case "cw":
    case "right":
        this._setPage(CMUMETERS.page + 1);
        return "consumed";
    case "ccw":
    case "left":
        this._setPage(CMUMETERS.page - 1);
        return "consumed";
    case "select":
        if (CMUMETERS.PAGES[CMUMETERS.page] === "DRIVE") { this.model.resetMax(); }
        else if (CMUMETERS.PAGES[CMUMETERS.page] === "ENGINE") { this.panel = true; }   // shift alert panel
        return "consumed";
    case "leftStart": case "rightStart": case "up": case "down": case "upStart": case "downStart":
        return "consumed";
    default:
        return "ignored";   // BACK, HOME and the rest: stock handling
    }
};

CmuMetersTmplt.prototype.cleanUp = function ()
{
    this.alive = false;
    if (this._timer) { clearTimeout(this._timer); }
    if (this._raf && window.cancelAnimationFrame) { window.cancelAnimationFrame(this._raf); }
    if (this._reconnectTimer) { clearTimeout(this._reconnectTimer); }
    if (this._holdTimer) { clearTimeout(this._holdTimer); }
    if (this._knobTimer) { clearTimeout(this._knobTimer); }
    CMUMETERS.interceptBack = null;
    if (this.ws) {
        this.ws.onclose = null;
        try { this.ws.close(); } catch (e) { /* already closed */ }
        this.ws = null;
    }
    if (this.divElt) {
        this.divElt.removeEventListener("mousedown", this._downHandler, false);
        this.divElt.removeEventListener("mouseup", this._upHandler, false);
        this.divElt.removeEventListener("mousemove", this._moveHandler, false);
    }
};

framework.registerTmpltLoaded("CmuMetersTmplt");
