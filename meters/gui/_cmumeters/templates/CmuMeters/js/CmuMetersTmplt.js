/*
 * cmu-tune Meters dashboard template (Opera Presto 2.12, ES5 only; canvas, the GPU-accelerated
 * path of this engine). Design: design/meters_mockup.html, rules: meters/README.md section 4.
 *
 * Data: the cmu-tune meters daemon on ws://127.0.0.1:52764 sends a JSON object about every 50 ms
 * (values about 10 Hz; null = no trustworthy value). Bars, needles and the G dot follow the data
 * every frame (time constant 70 ms); numbers change 4 times a second. A value with no fresh data
 * shows "--". A frame is painted only when it would look different from the one on the screen (see
 * _sig). The frame rate and the frames painted are reported to the daemon's log every 10 s.
 * DRIVE and TRACE draw what never changes once into a static background canvas, TRACE keeps its
 * plot in a scrolling layer; both fall back to drawing straight onto the screen (see _gfxOpen).
 *
 * Commander: rotate = next/previous page, press = clear the G maxima (DRIVE), open the shift panel
 * (ENGINE), change the time window (TRACE); other keys go to the stock handling (BACK leaves).
 * Touch (mouse events, as the stock main menu): swipe left or right = next/previous page, tap a
 * page dot = that page, "< BACK" in the lower left corner leaves.
 *
 * TRACE: throttle (%) and brake (bar) on one 0-100 axis over the last 10/20/60 s. The daemon keeps
 * 60 s of 100 ms slots and sends them when a page connects ({"hist":1,...}); frames extend it.
 *
 * FUEL (design/meters_next_mockup.html): this drive's economy from the ECU's fuel and distance
 * counters. The daemon sends the values once a second ({"fuel":1,...}); "cut" comes with every frame.
 */
log.addSrcFile("CmuMetersTmplt.js", "_cmumeters");

var CMUMETERS = {
    URL: "ws://127.0.0.1:52764/",
    W: 800, H: 480,
    PAGES: ["DRIVE", "ENGINE", "TRACE", "VITALS", "FUEL", "QUIET"],
    TRACE_N: 600, TRACE_SLOT_MS: 100,   // history: 60 s of 100 ms slots (as the daemon)
    TRACE_FILL_MS: 300,          // skipped slots up to this gap take the new value; longer gaps stay empty
    TRACE_WINDOWS: [10, 20, 60],  // seconds shown, chosen by touch or the knob
    DS_GRADES: [["?", "dim"], ["OVER", "crit"], ["UNDER", "crit"], ["OK", "ok"]],   // TRACE downshift grade (daemon: 0-3): word, colour
    TRACE_TOL_PX: 0.3,           // TRACE plot: a point this close (px) to a level line is left out of the path
    TRACE_REDRAW_RPM: 12, TRACE_REDRAW_PCT: 0.2,   // a newest-slot change below these (< 0.3 px) does not redraw
    TRACE_TAIL_MAX: 10,          // TRACE plot layer: more new slots at once than this draw the whole layer
    traceSec: 10,                // the daemon keeps it (setting "win"), so it also survives a restart
    TAU_MS: 70,
    SWIPE_PX: 80, SWIPE_MS: 800,  // a page swipe: at least this far, at most this long
    BRK_FULL_BAR: 100,           // brake gauges are full at 100 bar (as the Civic Type R's 0-100 bar gauge;
                                 // ABS braking is roughly 55-85 bar); the number is shown unclamped
    SHIFT_MIN: 2000, SHIFT_MAX: 7500, SHIFT_STEP: 100, SHIFT_REARM: 300, BEEP_GAP_MS: 500,
    HOLD_MS: 1000,                // long press on the rpm bar opens the shift alert panel
    BACK_W: 130, BACK_H: 64,      // touch area of "< BACK" in the lower left corner               // bars and dot follow the data with this time constant
    DIGIT_MS: 250,            // numbers change at most 4 times a second
    STALE_MS: 600,            // no message for this long: every value is "--"
    FPS_REPORT_MS: 10000,
    REPAINT_MS: 2000,         // an unchanged page is still painted this often (what _sig cannot see heals itself)
    PAINT_GAP_MS: 50,         // DRIVE: between data frames (the daemon sends one every 50 ms) and inputs, at
                              // most one paint per 50 ms (the easing alone would paint every loop turn)
    RPM_MAX: 8000, RPM_WARN: 7000, RPM_RED: 7500,
    // coolant (Mazda service data for the SKYACTIV-G 2.0, each with ~3 degC hysteresis like Mazda's own):
    // blue cluster light off at 55 / on at 50; thermostat opens 86.5-89.5 (OK from 85); low fan
    // 100/97, high fan 108/105 (HIGH from 105); red cluster light flashes at 122 (HOT from 120)
    COOL_COLD_OFF: 55, COOL_COLD_ON: 50, COOL_OK_ON: 85, COOL_OK_OFF: 82,
    COOL_HIGH_ON: 105, COOL_HIGH_OFF: 102, COOL_HOT_ON: 120, COOL_HOT_OFF: 117,
    VOLT_LOW: 12.0, VOLT_CRIT: 11.8,   // colour only (cranking dips below these for a moment)
    FUEL_STALE_MS: 3000,          // the FUEL message comes once a second: older than this is "--"
    FUEL_BAR_FULL: 30,            // INSTANT bar 0-30 km/L
    FUEL_CHART_MIN: 25,           // the 60-minute chart is 0-25 km/L at least
    G_TRAIL_MS: 1500, G_TRAIL_STEP_MS: 40, G_SECTORS: 24,
    C: { bg: "#0b0d0e", ink: "#e8ecea", dim: "#7d8783", line: "#262c2e", cold: "#5aa7e0",
         warn: "#f0a33a", crit: "#e5483b", thr: "#7fcf8f", ok: "#8fbf9a",
         faint: "#5c6461", plot: "#0f1213", ref: "#aab2ae", good: "#7fcf8f" },
    FONT: "Tipperary, Arial, Helvetica, sans-serif",
    page: 0,                   // kept while the GUI runs, so the dashboard reopens on the same page
    // off-screen drawing (TRACE plot layer, DRIVE / TRACE static background): why a page went back to
    // drawing straight onto the screen (null = it did not), and whether the check at opening could read
    // its pixels back. Kept while the GUI runs: a page that failed once is not tried again
    gfx: { TRACE: null, DRIVE: null, checked: null },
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
    // TRACE history, index slot % TRACE_N; null = none; at = local time of the newest slot;
    // ds = downshifts [{slot, from, to, grade}] (slot: where the new gear appeared; grade 1 over, 2 under, 3 ok, 0 ?) oldest first
    this.tr = { slot: 0, thr: [], brk: [], rpm: [], ds: [], ver: 0, at: 0, drawn: null, hist: 0 };   // drawn: the newest slot as last drawn; hist: histories loaded
    this.fuel = null;          // the last FUEL message
    this.fuelAt = 0;
    var i;
    for (i = 0; i < CMUMETERS.TRACE_N; i++) { this.tr.thr.push(null); this.tr.brk.push(null); this.tr.rpm.push(null); }
    for (i = 0; i < CMUMETERS.G_SECTORS; i++) { this.gmax.push(0); }
}

CmuMetersModel.prototype.onMessage = function (text)
{
    var d;
    try { d = JSON.parse(text); } catch (e) { return false; }
    if (!d || typeof d !== "object") { return false; }
    if (d.hist) { return this._loadHist(d); }   // the history a new connection gets first
    if (d.fuel) { this.fuel = d; this.fuelAt = this.now(); return true; }   // FUEL values, once a second
    var prevAt = this.dataAt;
    this.data = d;
    this.dataAt = this.now();
    if (prevAt && this.dataAt - prevAt > CMUMETERS.STALE_MS) { this.armed = false; this.fired = false; }   // a gap is not a rise
    // each setting follows the daemon unless it was changed here in the last 3 s or is not sent yet
    var keys = ["shift", "shon", "beep", "scale", "win"], i, k, q = CMUMETERS.pending;
    for (i = 0; i < keys.length; i++) {
        k = keys[i];
        if (typeof d[k] !== "number") { continue; }
        if (q && q.hasOwnProperty(k)) { continue; }
        if (this.dataAt - (this.localAt[k] || 0) <= 3000) { continue; }
        if (k === "win") {   // the TRACE time window lives outside cfg (it outlives the screen)
            if (CMUMETERS.TRACE_WINDOWS.indexOf(d[k]) >= 0) { CMUMETERS.traceSec = d[k]; }
            continue;
        }
        this.cfg[k] = (k === "shift" || k === "scale") ? d[k] : (d[k] ? 1 : 0);
    }
    this._shiftCheck(typeof d.rpm === "number" && isFinite(d.rpm) && d.live ? d.rpm : null);
    if (typeof d.t === "number" && isFinite(d.t)) {
        this._trPut(Math.floor(d.t / CMUMETERS.TRACE_SLOT_MS), cmuNum(d.thr), cmuNum(d.brk), d.live ? cmuNum(d.rpm) : null);
    }
    if (d.ds && d.ds.length) { for (i = 0; i < d.ds.length; i++) { this._dsAdd(d.ds[i]); } }   // [[slot,from,to,grade],...]
    return true;
};

/* one downshift [slot, from, to, grade] (from a frame or the history); kept once, in order. Entries of
 * another length (an older daemon) are ignored */
CmuMetersModel.prototype._dsAdd = function (e)
{
    var T = this.tr, i;
    if (!e || e.length !== 4) { return; }
    for (i = 0; i < 4; i++) { if (typeof e[i] !== "number" || !isFinite(e[i])) { return; } }
    for (i = 0; i < T.ds.length; i++) { if (T.ds[i].slot === e[0] && T.ds[i].from === e[1] && T.ds[i].to === e[2]) { return; } }
    T.ds.push({ slot: e[0], from: e[1], to: e[2], grade: (e[3] === 1 || e[3] === 2 || e[3] === 3) ? e[3] : 0 });
    T.ds.sort(function (a, b) { return a.slot - b.slot; });
    while (T.ds.length > 16) { T.ds.shift(); }
    T.ver += 1;
};

function cmuNum(v) { return (typeof v === "number" && isFinite(v)) ? v : null; }

/* the gear as shown: 1-6, N (0) and R (-1) from the car's own signal, else the daemon's estimate */
function cmuGear(g)
{
    if (g === null || g === undefined) { return null; }
    if (g === 0) { return "N"; }
    if (g === -1) { return "R"; }
    return (g >= 1 && g <= 6) ? String(g) : null;
}

/* one 100 ms slot of the history (the same rules as the daemon's: rpm keeps the slot's highest).
 * The version (which redraws the TRACE plot) moves with a new slot, and within a slot only when a
 * value moved by a visible amount against what was last drawn (the plot's scales: 7,000 rpm in 180 px,
 * 100 % in 136 px); a smaller change is stored and drawn with the next redraw. */
function cmuMoved(a, b, tol) { return (a === null) !== (b === null) || (a !== null && Math.abs(a - b) >= tol); }
CmuMetersModel.prototype._trPut = function (slot, thr, brk, rpm)
{
    var T = this.tr, N = CMUMETERS.TRACE_N, k, fill, o;
    if (rpm === undefined) { rpm = null; }
    if (T.slot && slot < T.slot) { return; }
    if (T.slot && slot === T.slot) {
        o = T.rpm[slot % N];
        if (o !== null && (rpm === null || o > rpm)) { rpm = o; }
        T.thr[slot % N] = thr; T.brk[slot % N] = brk; T.rpm[slot % N] = rpm;
        T.at = this.now();
        if (T.drawn && !cmuMoved(T.drawn[0], thr, CMUMETERS.TRACE_REDRAW_PCT) && !cmuMoved(T.drawn[1], brk, CMUMETERS.TRACE_REDRAW_PCT) &&
                !cmuMoved(T.drawn[2], rpm, CMUMETERS.TRACE_REDRAW_RPM)) { return; }
        T.drawn = [thr, brk, rpm];
        T.ver += 1;
        return;
    }
    if (T.slot && slot > T.slot + 1) {
        fill = (slot - T.slot) * CMUMETERS.TRACE_SLOT_MS <= CMUMETERS.TRACE_FILL_MS;
        for (k = T.slot + 1; k < slot && k < T.slot + 1 + N; k++) {
            T.thr[k % N] = fill ? thr : null;
            T.brk[k % N] = fill ? brk : null;
            T.rpm[k % N] = fill ? rpm : null;
        }
    }
    T.thr[slot % N] = thr;
    T.brk[slot % N] = brk;
    T.rpm[slot % N] = rpm;
    T.slot = slot;
    T.at = this.now();
    T.drawn = [thr, brk, rpm];
    T.ver += 1;
};

/* {"hist":1,"slot":S,"thr":"..","brk":"..","rpm":"..","ds":[[slot,from,to,grade],...]}: TRACE_N
 * slots oldest first, two hex digits each, ff = none; rpm digits are rpm / 50 */
CmuMetersModel.prototype._loadHist = function (d)
{
    var T = this.tr, N = CMUMETERS.TRACE_N, i, s, a, b, r, hasR = typeof d.rpm === "string";
    if (typeof d.slot !== "number" || !isFinite(d.slot) || d.slot < 1 || Math.floor(d.slot) !== d.slot || typeof d.thr !== "string" ||
            typeof d.brk !== "string" || d.thr.length !== 2 * N || d.brk.length !== 2 * N ||
            (hasR && d.rpm.length !== 2 * N)) { return false; }
    if (T.slot && d.slot < T.slot) { return true; }   // already newer here
    for (i = 0; i < N; i++) {
        s = d.slot - N + 1 + i;
        a = parseInt(d.thr.substr(2 * i, 2), 16);
        b = parseInt(d.brk.substr(2 * i, 2), 16);
        r = hasR ? parseInt(d.rpm.substr(2 * i, 2), 16) : NaN;
        if (s < 1) { continue; }   // before the clock started (a page opened in the first minute)
        T.thr[s % N] = (isFinite(a) && a !== 255) ? a : null;
        T.brk[s % N] = (isFinite(b) && b !== 255) ? b : null;
        T.rpm[s % N] = (isFinite(r) && r !== 255) ? r * 50 : null;
    }
    if (d.ds && d.ds.length) { for (i = 0; i < d.ds.length; i++) { this._dsAdd(d.ds[i]); } }
    T.slot = d.slot;
    T.at = this.now();
    T.drawn = null;
    T.ver += 1;
    T.hist += 1;   // the TRACE plot layer is drawn whole again
    return true;
};

/* the slot shown as "now": the newest one, or later when the data stopped (the axis keeps
 * moving and the missing time shows as a gap instead of old values sitting at "now") */
CmuMetersModel.prototype.traceEnd = function ()
{
    var T = this.tr, lag;
    if (!T.slot) { return 0; }
    lag = this.now() - T.at;
    return lag <= CMUMETERS.STALE_MS ? T.slot : T.slot + Math.floor(lag / CMUMETERS.TRACE_SLOT_MS);
};

/* the n slots ending at slot end (default: the newest), oldest first ({thr, brk, rpm}; null = none) */
CmuMetersModel.prototype.traceTail = function (n, end)
{
    var T = this.tr, N = CMUMETERS.TRACE_N, out = { thr: [], brk: [], rpm: [] }, i, s, ok;
    if (end === undefined) { end = T.slot; }
    for (i = 0; i < n; i++) {
        s = end - n + 1 + i;
        ok = T.slot && s > 0 && s <= T.slot && s > T.slot - N;
        out.thr.push(ok ? T.thr[s % N] : null);
        out.brk.push(ok ? T.brk[s % N] : null);
        out.rpm.push(ok ? T.rpm[s % N] : null);
    }
    return out;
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

/* the FUEL values, or null when none came for FUEL_STALE_MS */
CmuMetersModel.prototype.fuelData = function ()
{
    return this.fuel && this.now() - this.fuelAt <= CMUMETERS.FUEL_STALE_MS ? this.fuel : null;
};

/* in a fuel cut now (from the newest frame) */
CmuMetersModel.prototype.cut = function ()
{
    return this.val("cut") === 1;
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
        // a trail point per frame at the painting rates seen on the car (13-23 a second), not per
        // turn of an idle loop (60 a second)
        if (!this.trail.length || t - this.trail[this.trail.length - 1].t >= CMUMETERS.G_TRAIL_STEP_MS) {
            this.trail.push({ t: t, x: s.gx, y: s.gy });
        }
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

    var me = this;
    // inside a frame the model reads the frame's one clock value: the step, the signature and the
    // drawing see the same instant, so what is painted is what the signature describes
    this._frameT = 0;
    this.model = new CmuMetersModel(function () { return me._frameT || new Date().getTime(); });
    this.ws = null;
    this.alive = true;
    this.frames = 0;             // loop turns since the last report
    this.drawMs = 0;
    this.paints = 0;             // and those of them that painted
    this.paintMs = 0;
    this._onScreen = null;       // signature of the frame on the screen (null: paint the next frame)
    this._headOnScreen = null;   // its common part (page, panel, settings, toast, coolant)
    this._news = false;          // a message or an input came since the last paint
    this._paintedAt = 0;
    this.fpsSince = new Date().getTime();
    this._openedAt = this.fpsSince;   // the first painted frame is reported once (first_frame, ms from here)
    this._wsAt = 0; this._ffSent = false;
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
    // the stock BACK key is handled by the framework before templates see it; the hook asks this
    // first, so BACK closes an open panel instead of leaving Meters
    CMUMETERS.interceptBack = function () {
        if (!me.panel) { return false; }
        me.panel = false;
        return true;
    };
    if (CMUMETERS.pending) {   // changes not yet sent from an earlier screen
        for (var pk in CMUMETERS.pending) {
            if (!CMUMETERS.pending.hasOwnProperty(pk)) { continue; }
            if (pk === "win") { this.model.localAt.win = this.model.now(); }   // traceSec already holds it
            else { this.model.setCfg(pk, CMUMETERS.pending[pk]); }
        }
    }
    this._gfxOpen();   // the off-screen canvases, checked once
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
    this.ws.onopen = function () { if (!self._wsAt) { self._wsAt = new Date().getTime(); } self._onScreen = null; self._flush(); };
    this.ws.onmessage = function (ev) {
        self._news = true;
        self._flush();
        self.model.onMessage(ev.data);
        if (self.model.beepPending) { self.model.beepPending = false; self._beep(); }
    };
    this.ws.onclose = function () {
        self.ws = null;
        self._onScreen = null;
        if (self.alive) { self._reconnectTimer = setTimeout(function () { self._connect(); }, 2000); }
    };
    this.ws.onerror = function () { /* onclose follows */ };
};

CmuMetersTmplt.prototype._loop = function ()
{
    var self = this, sig, painted = false;
    if (!this.alive) { return; }
    var t0 = new Date().getTime();
    this._frameT = t0;
    try {
        this.model.step();
        sig = this._sig();
        // paint when the frame would look different from the one on the screen, and every REPAINT_MS anyway.
        // DRIVE: a change that only the easing between two data frames made waits until PAINT_GAP_MS after
        // the last paint (data, inputs and everything else are painted at once, as before)
        if ((sig !== this._onScreen && (this._onScreen === null || this._news || this._sigHead !== this._headOnScreen ||
                                        t0 - this._paintedAt >= CMUMETERS.PAINT_GAP_MS || CMUMETERS.PAGES[CMUMETERS.page] !== "DRIVE")) ||
                t0 - this._paintedAt >= CMUMETERS.REPAINT_MS) {
            this._draw();
            this._onScreen = sig; this._headOnScreen = this._sigHead; this._paintedAt = t0; this._news = false;
            painted = true;
        }
    } finally { this._frameT = 0; }
    var t1 = new Date().getTime();
    this.frames += 1;
    this.drawMs += t1 - t0;
    if (painted) { this.paints += 1; this.paintMs += t1 - t0; }
    if (painted && !this._ffSent && this.model.data !== null && this.ws && this.ws.readyState === 1) {
        this._ffSent = true;
        try { this.ws.send('{"first_frame":' + (t1 - this._openedAt) + ',"ws_ms":' + (this._wsAt ? this._wsAt - this._openedAt : -1) + '}'); } catch (e0) { /* diagnostics only */ }
    }
    // every 10 s: fps = loop turns a second (how often the page looks at the data) and draw_ms = time
    // per turn, as ever; paints = the turns that painted, paint_ms = time per painting turn
    if (t1 - this.fpsSince >= CMUMETERS.FPS_REPORT_MS) {
        var secs = (t1 - this.fpsSince) / 1000, page = CMUMETERS.PAGES[CMUMETERS.page];
        var report = '{"fps":' + (this.frames / secs).toFixed(1) + ',"draw_ms":' + (this.drawMs / this.frames).toFixed(1) +
                     ',"page":"' + page + '"' +
                     (page === "TRACE" ? ',"win":' + CMUMETERS.traceSec : "") +
                     ',"paints":' + this.paints + ',"paint_ms":' + (this.paints ? this.paintMs / this.paints : 0).toFixed(1) +
                     // TRACE: the drawing path and the whole drawings of the plot in these 10 s
                     (page === "TRACE" || (page === "DRIVE" && CMUMETERS.gfx.DRIVE) ? ',"gfx":"' + this._gfxName(page) + '"' : "") +
                     (page === "TRACE" ? ',"whole":' + this._wholeN : "") + '}';
        try { if (this.ws && this.ws.readyState === 1) { this.ws.send(report); } } catch (e) { /* next time */ }
        this.frames = 0; this.drawMs = 0; this.paints = 0; this.paintMs = 0; this.fpsSince = t1; this._wholeN = 0;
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

// the TRACE time window: shown at once, kept by the daemon like the shift settings
CmuMetersTmplt.prototype._setWin = function (sec)
{
    CMUMETERS.traceSec = sec;
    this.model.localAt.win = this.model.now();
    this._send({ win: sec });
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
    this._news = true;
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
    this._news = true;
    if (this._holdTimer && (Math.abs(p.x - d.x) > 20 || Math.abs(p.y - d.y) > 20)) { clearTimeout(this._holdTimer); this._holdTimer = null; }
    if (this.drag && Math.abs(p.x - d.x) > 8) {
        this.drag.moved = true;
        this._setShift(this._xRpm(p.x), false);
    }
};

CmuMetersTmplt.prototype._onUp = function (ev)
{
    var d = this._down, p = this._point(ev);
    this._news = true;
    this._down = null;
    if (this._holdTimer) { clearTimeout(this._holdTimer); this._holdTimer = null; }
    if (this.drag) {
        // (a release 8 px or more away is a drag too when no move came between: codex 2026-11-25)
        var moved = this.drag.moved || (!!d && Math.abs(p.x - d.x) > 8), rpm = this._xRpm(p.x);   // still on the drag's scale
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
    if (CMUMETERS.PAGES[CMUMETERS.page] === "TRACE" && y < 60 && x >= 556) {   // 10 s / 20 s / 60 s
        var w = Math.floor((x - 556) / 74);
        if (w >= 0 && w < CMUMETERS.TRACE_WINDOWS.length) { this._setWin(CMUMETERS.TRACE_WINDOWS[w]); }
        return;
    }
    if (y > 430 && CMUMETERS.PAGES[CMUMETERS.page] !== "QUIET") {   // page dots (QUIET draws none): a target of 20 px around each
        var i = Math.round((x - cmuDotX(0)) / 20);
        if (i >= 0 && i < CMUMETERS.PAGES.length && Math.abs(x - cmuDotX(i)) <= 10) { this._setPage(i); }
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
    if (label !== null) { this._text(x + w / 2, y + h + 26, label, 16, C.dim, "center"); }   // null: on the static background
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

function cmuDotX(i) { return 400 - (CMUMETERS.PAGES.length - 1) * 10 + i * 20; }   // centred row

CmuMetersTmplt.prototype._dots = function ()
{
    var c = this.ctx, i;
    for (i = 0; i < CMUMETERS.PAGES.length; i++) {
        c.beginPath();
        c.arc(cmuDotX(i), 462, 4, 0, 2 * Math.PI, false);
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

function cmuRpmAt(f, track) { return track ? cmuTrackInv(f) : f * CMUMETERS.RPM_MAX; }   // rpm at a bar fraction

// lit segments of an rpm bar: those whose lower edge is below the rpm (the drawing and _sig both use this)
function cmuRpmLit(rpm, segs, track)
{
    var i = 0;
    if (rpm === null) { return 0; }
    while (i < segs && cmuRpmAt(i / segs, track) < rpm) { i++; }
    return i;
}

CmuMetersTmplt.prototype._rpmBar = function (y, h, rpm, segs, track)
{
    var C = CMUMETERS.C, i, w = 752 / segs, key = segs + (track ? "t" : "l"), lit = cmuRpmLit(rpm, segs, track);
    if (!this._rpmCols) { this._rpmCols = {}; }
    if (!this._rpmCols[key]) {   // colours per segment, computed once per layout
        this._rpmCols[key] = [];
        for (i = 0; i < segs; i++) { this._rpmCols[key].push(cmuRpmColor(cmuRpmAt((i + 0.5) / segs, track))); }
    }
    for (i = 0; i < segs; i++) {
        var off = cmuRpmAt(i / segs, track) >= CMUMETERS.RPM_RED ? "#3a2422" : C.line;   // the red zone stays visible when unlit
        this._rect(24 + i * w + 1, y, w - 3, h, i < lit ? this._rpmCols[key][i] : off);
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
    var c = this.ctx, C = CMUMETERS.C, x = this._markX();
    if (!this.model.shiftOn()) { return; }
    this._rect(Math.round(x) - 1, y - 8, 3, h + 16, C.ink);
    c.beginPath(); c.moveTo(x - 8, y - 18); c.lineTo(x + 8, y - 18); c.lineTo(x, y - 8); c.closePath();
    c.fillStyle = C.ink; c.fill();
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

var CMU_G_R = 185;   // DRIVE: radius of the 1.0 g circle
// DRIVE on the off-screen path: a G maximum drawn this far out (px, 0.97 g) can touch the circle's labels
// (BRAKE, ACCEL, L, R from 190 px, "1.0 g" from 211 px) in their direction, which then go on top of it again
// as before; the dot or a trail point this low (1.0 g) can touch the page dots and BACK, which also go on top
var CMU_DRV_OVER = 180, CMU_DRV_LOW = 185;
// the labels on the circle with the directions they cover (degrees counter-clockwise from the right, as the
// maxima's sectors), in the order they are drawn
var CMU_DRV_LABELS = [[80, 100, 250, 52, "BRAKE", 14, "center"], [260, 280, 250, 452, "ACCEL", 14, "center"],
                      [174, 186, 52, 250, "L", 16, "center"], [-6, 6, 448, 250, "R", 16, "center"],
                      [30, 50, 412, 85, "MAX", 14, "left"], [30, 50, 412, 106, "1.0 g", 14, "left"]];

function cmuGq(v) { return Math.round(Math.max(-1.2, Math.min(1.2, v)) * CMU_G_R); }   // G in pixels (as drawn and in _sig)

/* part: 0 or missing = everything, in the order of old (the direct drawing); 1 = what never changes (the
 * static background: title, circles, axes, labels); 2 = the rest, on top of that background */
CmuMetersTmplt.prototype._drawDrive = function (part)
{
    var C = CMUMETERS.C, c = this.ctx, m = this.model, s = m.shown, d = m.digits || {};
    var cx = 250, cy = 245, r = CMU_G_R, i, k, st = part !== 2, lv = part !== 1, over = [], low = false, Lb;
    if (st) { this._text(24, 36, "DRIVE", 18, C.dim); }
    if (lv) { this._coolChip(); }
    if (st) {
        c.strokeStyle = C.line; c.lineWidth = 2;
        c.beginPath(); c.arc(cx, cy, r, 0, 2 * Math.PI, false); c.stroke();
        c.lineWidth = 1.5;
        c.beginPath(); c.arc(cx, cy, r / 2, 0, 2 * Math.PI, false); c.stroke();
        c.beginPath(); c.moveTo(cx - r, cy); c.lineTo(cx + r, cy); c.moveTo(cx, cy - r); c.lineTo(cx, cy + r); c.stroke();
    }
    if (lv) {
        // maxima per direction (dashed outline is not in this engine for sure: dotted by short segments)
        c.strokeStyle = C.dim; c.lineWidth = 1.5;
        for (i = 0; i < m.gmax.length; i++) {
            if (m.gmax[i] <= 0) { continue; }
            var a0 = (i / m.gmax.length) * 2 * Math.PI, a1 = ((i + 0.6) / m.gmax.length) * 2 * Math.PI;
            var rr = Math.min(m.gmax[i], 1.2) * r;
            c.beginPath(); c.arc(cx, cy, rr, -a1, -a0, false); c.stroke();
            if (part === 2 && Math.round(rr) >= CMU_DRV_OVER) { over.push([a0 * 180 / Math.PI, a1 * 180 / Math.PI]); }
        }
    }
    for (k = 0; k < CMU_DRV_LABELS.length; k++) {
        Lb = CMU_DRV_LABELS[k];
        for (i = 0; !st && i < over.length; i++) {   // a maximum out there in its direction: on top again
            if ((over[i][0] <= Lb[1] && over[i][1] >= Lb[0]) || (over[i][0] <= Lb[1] + 360 && over[i][1] >= Lb[0] + 360)) { break; }
        }
        if (st || i < over.length) { this._text(Lb[2], Lb[3], Lb[4], Lb[5], C.dim, Lb[6]); }
    }
    if (lv) {
        for (i = 0; i < m.trail.length; i += 3) {
            var p = m.trail[i];
            c.globalAlpha = 0.12 + 0.5 * (i / Math.max(1, m.trail.length));
            c.beginPath(); c.arc(cx + Math.max(-1.2, Math.min(1.2, p.x)) * r, cy + Math.max(-1.2, Math.min(1.2, p.y)) * r, 5, 0, 2 * Math.PI, false);
            c.fillStyle = C.ink; c.fill();
            if (cmuGq(p.y) >= CMU_DRV_LOW) { low = true; }
        }
        c.globalAlpha = 1;
        if (s.gx !== null && s.gy !== null) {
            c.beginPath(); c.arc(cx + Math.max(-1.2, Math.min(1.2, s.gx)) * r, cy + Math.max(-1.2, Math.min(1.2, s.gy)) * r, 14, 0, 2 * Math.PI, false);
            c.fillStyle = C.ink; c.fill();
            if (cmuGq(s.gy) >= CMU_DRV_LOW) { low = true; }
        }
        this._vbar(520, 90, 46, 250, s.thr === null ? null : s.thr / 100, C.thr, st ? "THR" : null);
        this._vbar(600, 90, 46, 250, s.brk === null ? null : s.brk / CMUMETERS.BRK_FULL_BAR, C.crit, st ? "BRK" : null);
        this._text(543, 80, cmuFmt(d.thr, 0, " %"), 15, d.thr === null || d.thr === undefined ? C.dim : C.ink, "center", true);
        this._text(623, 80, cmuFmt(d.brk, 0, " bar"), 15, d.brk === null || d.brk === undefined ? C.dim : C.ink, "center", true);
    } else {   // the bars' names (under the bars)
        this._text(543, 366, "THR", 16, C.dim, "center"); this._text(623, 366, "BRK", 16, C.dim, "center");
    }
    if (st) { this._text(690, 120, "LAT", 15, C.dim); }
    if (lv) { this._text(690, 156, cmuFmt(d.lat === null || d.lat === undefined ? null : Math.abs(d.lat), 2), 36, d.lat === null ? C.dim : C.ink, "left", true); }
    if (st) { this._text(690, 210, "LONG", 15, C.dim); }
    if (lv) { this._text(690, 246, cmuFmt(d.lon, 2), 36, d.lon === null ? C.dim : C.ink, "left", true); }
    if (st) { this._text(690, 300, "SPEED", 15, C.dim); }
    if (lv) { this._text(690, 336, cmuFmt(d.v, 0), 36, d.v === null ? C.dim : C.ink, "left", true); }
    var eg = cmuGear(d.gear);
    if (st) { this._text(690, 390, "GEAR", 15, C.dim); }
    if (lv) { this._text(690, 426, eg !== null ? eg : "--", 36, eg !== null ? C.ink : C.dim, "left", true); }
    this._dvLow = part === 2 && low;   // the page dots and BACK go on top again (_drawPage)
};

CmuMetersTmplt.prototype._drawEngine = function ()
{
    var C = CMUMETERS.C, m = this.model, s = m.shown, d = m.digits || {};
    this._text(24, 36, "ENGINE", 18, C.dim);
    this._coolChip();
    this._rpmBar(56, 64, s.rpm, 40, this._track());
    this._rpmScale(122);
    // no unit label (x1000 rpm is obvious); only the TRACK scale is named, next to the title
    if (this._track()) { this._text(112, 36, "TRACK", 12, C.dim); }
    this._shiftMark(56, 64);
    if (this.drag && this.drag.moved) {   // dragging the mark: its value takes the rpm readout's place
        this._text(24, 200, "SHIFT BEEP", 15, C.dim);
        this._text(24, 250, cmuFmt(m.cfg.shift, 0), 48, C.ink, "left", true);
    } else {
        this._text(24, 200, "RPM", 15, C.dim);
        this._text(24, 250, cmuFmt(d.rpm, 0), 48, d.rpm === null ? C.dim : C.ink, "left", true);
    }
    var gg = cmuGear(d.gear);
    this._text(270, 390, gg !== null ? gg : "-", 220, gg !== null ? C.ink : C.dim, "center", true);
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

/* TRACE plot (x 24-640): rpm lane y 70-250, pedal lane y 274-410 (throttle %, brake bar, 0-100).
 * The rpm axis follows the window (_traceAxis): the lowest and highest rpm shown plus TRACE_RPM_PAD,
 * on TRACE_RPM_STEP boundaries, at least TRACE_RPM_SPAN wide (an idle trace is not blown up). It widens
 * at once when the line would leave it and narrows only after the narrower axis has been enough for
 * TRACE_SHRINK_MS, so it does not jump about while driving. 1,000-8,000 until there is an rpm. The plot is
 * brought up to date only when the history or the window changes (10 times a second at most): on the
 * off-screen path a scrolling layer (_traceLayer), else a cache canvas drawn whole (_tracePlot); either is
 * copied to the screen with every painted frame. */
var CMU_TR = { x0: 24, x1: 640, rTop: 70, rBot: 250, pTop: 274, pBot: 410, rLo: 1000, rHi: 8000,
               cx1: 658, cy0: 44, cy1: 422 };   // what the plot draws on (lane labels, downshift marks): copied with each painted frame
var TRACE_RPM_PAD = 200, TRACE_RPM_STEP = 500, TRACE_RPM_SPAN = 2000, TRACE_SHRINK_MS = 5000;

/* the rpm axis for the window ending at slot `end` ({lo, hi}); kept on this so it can lag when narrowing */
CmuMetersTmplt.prototype._traceAxis = function (rpm, end)
{
    var lo = Infinity, hi = -Infinity, i, R = this._trAxis, S = TRACE_RPM_STEP;
    for (i = 0; i < rpm.length; i++) { if (rpm[i] !== null && rpm[i] !== undefined) { lo = Math.min(lo, rpm[i]); hi = Math.max(hi, rpm[i]); } }
    if (lo > hi) { return R ? { lo: R.lo, hi: R.hi } : { lo: CMU_TR.rLo, hi: CMU_TR.rHi }; }
    var wlo = Math.max(0, Math.floor((lo - TRACE_RPM_PAD) / S) * S), whi = Math.ceil((hi + TRACE_RPM_PAD) / S) * S;
    if (whi - wlo < TRACE_RPM_SPAN) {   // grow around the middle, on step boundaries
        wlo = Math.max(0, Math.floor(((wlo + whi) / 2 - TRACE_RPM_SPAN / 2) / S) * S); whi = wlo + TRACE_RPM_SPAN;
    }
    var hold = TRACE_SHRINK_MS / CMUMETERS.TRACE_SLOT_MS;
    if (!R || end < R.at) { R = { lo: wlo, hi: whi, at: end }; }   // first, or the window was moved back
    else if (wlo < R.lo || whi > R.hi) { R = { lo: Math.min(R.lo, wlo), hi: Math.max(R.hi, whi), at: end }; }   // widen now
    else if (wlo === R.lo && whi === R.hi) { R.at = end; }   // still needed as it is
    else if (end - R.at >= hold) { R = { lo: wlo, hi: whi, at: end }; }   // narrower for long enough
    this._trAxis = R;
    return { lo: R.lo, hi: R.hi };
};

/* the rpm axis and its grid lines for the window ending at slot end ({lo, hi, grid}); calls _traceAxis,
 * which keeps state: once per drawing of the plot */
CmuMetersTmplt.prototype._traceGrid = function (d, end)
{
    var A = this._traceAxis(d.rpm, end), k, grid = [];
    var gstep = A.hi - A.lo <= 2500 ? 500 : (A.hi - A.lo <= 5000 ? 1000 : 2000);
    for (k = Math.floor(A.lo / gstep) * gstep + gstep; k < A.hi; k += gstep) { grid.push(k); }
    return { lo: A.lo, hi: A.hi, grid: grid };
};

/* The lanes of the plot for the window indices from..n-1, at x = (the exact place) - off: lane backgrounds,
 * grid lines, gap hatching, brake fill, brake, throttle, over-100 marks, rpm. xa: left edge of the lane
 * fills and grid lines. direct: drawn into the plot as it always was (with the lane names, in the order of
 * old); else into the plot layer (CMU_TRL), whose area is filled with the background first. part: only
 * the newest slots of the layer (no gap hatching, every point drawn: a few points, no level-stretch thinning) */
CmuMetersTmplt.prototype._traceLanes = function (c, d, n, G, from, off, xa, part, direct)
{
    var C = CMUMETERS.C, P = CMU_TR, L = CMU_TRL, i, j, k, tol = part ? -1 : CMUMETERS.TRACE_TOL_PX;
    function xi(i) { return P.x0 + (P.x1 - P.x0) * i / (n - 1) - off; }
    function yr(v) { return P.rBot - (P.rBot - P.rTop) * (Math.max(G.lo, Math.min(G.hi, v)) - G.lo) / (G.hi - G.lo); }
    function yp(v) { return P.pBot - (P.pBot - P.pTop) * Math.max(0, Math.min(100, v)) / 100; }
    function runs(ok) {   // [start, end] index pairs where ok(i)
        var r = [], a = -1;
        for (i = from; i <= n; i++) {
            if (i < n && ok(i)) { if (a < 0) { a = i; } }
            else if (a >= 0) { r.push([a, i - 1]); a = -1; }
        }
        return r;
    }
    // the points of run r as one subpath. Along a level stretch (a released pedal, a steady rpm) a
    // point whose own y and next y are within TRACE_TOL_PX of the last point drawn is left out: the
    // line moves by less than that, and a 60 s window has 600 points per series to stroke
    function trace(v, f, r, from2) {
        var yl = f(v[r[0]]), y1;
        if (from2 === undefined) { c.moveTo(xi(r[0]), yl); } else { c.lineTo(xi(r[0]), yl); }
        for (j = r[0] + 1; j <= r[1]; j++) {
            y1 = f(v[j]);
            if (j < r[1] && Math.abs(y1 - yl) <= tol && Math.abs(f(v[j + 1]) - yl) <= tol) { continue; }
            c.lineTo(xi(j), y1); yl = y1;
        }
    }
    function line(v, f, color, rs) {   // all runs of a series in one stroke
        c.beginPath();
        for (k = 0; k < rs.length; k++) { trace(v, f, rs[k]); }
        c.strokeStyle = color; c.lineWidth = 2.5; c.lineJoin = "round"; c.stroke();
    }
    function label(x, y, s, size, color, align) {
        c.font = "bold " + size + "px " + CMUMETERS.FONT; c.fillStyle = color; c.textAlign = align; c.textBaseline = "alphabetic";
        c.fillText(s, x, y);
    }
    if (!direct) { c.fillStyle = C.bg; c.fillRect(Math.min(xa, L.x), L.y, L.x + L.w - Math.min(xa, L.x), L.h); }
    c.fillStyle = "#0f1213";
    c.fillRect(xa, P.rTop, P.x1 - xa, P.rBot - P.rTop); c.fillRect(xa, P.pTop, P.x1 - xa, P.pBot - P.pTop);
    if (direct) { label(P.x0, P.rTop - 6, "RPM", 12, C.dim, "left"); label(P.x0, P.pTop - 6, "THROTTLE \u00b7 BRAKE", 12, C.dim, "left"); }
    c.fillStyle = C.line;
    for (k = 0; k < G.grid.length; k++) { c.fillRect(xa, yr(G.grid[k]), P.x1 - xa, 1); }
    c.fillRect(xa, yp(50), P.x1 - xa, 1);
    if (!part) {   // no record (Meters closed, no data): hatched in both lanes
        var gaps = runs(function (i) { return d.thr[i] === null && d.brk[i] === null && d.rpm[i] === null; });
        c.strokeStyle = C.line; c.lineWidth = 1;
        for (k = 0; k < gaps.length; k++) {   // 45 degree lines, clipped to the gap
            var gx0 = xi(gaps[k][0]), gx1 = Math.max(gx0 + 2, xi(gaps[k][1])), Ln, lanes = [[P.rTop, P.rBot], [P.pTop, P.pBot]];
            for (Ln = 0; Ln < 2; Ln++) {
                var gt = lanes[Ln][0], gb = lanes[Ln][1], gh = gb - gt;
                c.save();
                c.beginPath(); c.rect(gx0, gt, gx1 - gx0, gh); c.clip();
                c.beginPath();
                for (j = gx0 - gh; j < gx1; j += 16) { c.moveTo(j, gb); c.lineTo(j + gh, gt); }
                c.stroke();
                c.restore();
            }
        }
    }
    // brake: filled under the line, then the line; throttle on top
    var br = runs(function (i) { return d.brk[i] !== null; });
    c.beginPath();
    for (k = 0; k < br.length; k++) {
        c.moveTo(xi(br[k][0]), P.pBot);
        trace(d.brk, yp, br[k], P.pBot);
        c.lineTo(xi(br[k][1]), P.pBot); c.closePath();
    }
    c.globalAlpha = 0.22; c.fillStyle = C.crit; c.fill(); c.globalAlpha = 1;
    line(d.brk, yp, C.crit, br);
    line(d.thr, yp, C.thr, runs(function (i) { return d.thr[i] !== null; }));
    // above 100 bar the line stays on the lane's top edge, which turns red there (PEAK has the value)
    var over = runs(function (i) { return d.brk[i] !== null && d.brk[i] > 100; });
    c.fillStyle = C.crit;
    for (k = 0; k < over.length; k++) { var ox = xi(over[k][0]); c.fillRect(ox, P.pTop, Math.max(3, xi(over[k][1]) - ox), 6); }
    line(d.rpm, yr, C.ink, runs(function (i) { return d.rpm[i] !== null; }));
};

/* the plot's labels at their exact places: the downshift marks, then the grid numbers */
CmuMetersTmplt.prototype._traceLabels = function (c, n, end, G)
{
    var C = CMUMETERS.C, P = CMU_TR, k, ds = this.model.tr.ds, first = end - n + 1;
    function xi(i) { return P.x0 + (P.x1 - P.x0) * i / (n - 1); }
    function yr(v) { return P.rBot - (P.rBot - P.rTop) * (Math.max(G.lo, Math.min(G.hi, v)) - G.lo) / (G.hi - G.lo); }
    function yp(v) { return P.pBot - (P.pBot - P.pTop) * Math.max(0, Math.min(100, v)) / 100; }
    function label(x, y, s, size, color, align) {
        c.font = "bold " + size + "px " + CMUMETERS.FONT; c.fillStyle = color; c.textAlign = align; c.textBaseline = "alphabetic";
        c.fillText(s, x, y);
    }
    // downshifts, where the new gear appeared: the gears and the grade above them (OVER / UNDER red, OK
    // green, ? grey; no number: the take-up moment cannot be pinned), only for the newest of labels closer than 44 px
    var lastX = Infinity;
    for (k = ds.length - 1; k >= 0; k--) {
        var e = ds[k], ei = e.slot - first, ex, g = CMUMETERS.DS_GRADES[e.grade];
        if (ei < 0 || ei >= n) { continue; }
        ex = xi(ei);
        if (lastX - ex >= 44) {
            lastX = ex;
            label(ex - 8, P.rBot - 26, g[0], 15, C[g[1]], "center");
            label(ex - 8, P.rBot - 8, e.from + "\u2192" + e.to, 13, C.dim, "center");
        }
    }
    // grid numbers last, on a small backing, so the lines never cross them
    var gl = [[50, yp(50), 22]];
    for (k = 0; k < G.grid.length; k++) { gl.push([G.grid[k], yr(G.grid[k]), 34]); }
    for (k = 0; k < gl.length; k++) {
        c.fillStyle = "#0f1213"; c.fillRect(P.x0, gl[k][1] - 17, gl[k][2], 16);
        c.font = "12px " + CMUMETERS.FONT; c.fillStyle = C.dim; c.textAlign = "left"; c.fillText(String(gl[k][0]), P.x0 + 4, gl[k][1] - 4);
    }
};

function cmuPeak(v) { var i, p = null; for (i = 0; i < v.length; i++) { if (v[i] !== null && (p === null || v[i] > p)) { p = v[i]; } } return p; }

/* the whole plot drawn onto c as it always was (the direct drawing: the fallback, and tests). Returns the
 * highest brake in the window */
CmuMetersTmplt.prototype._tracePlot = function (c, sec, end)
{
    var n = sec * 1000 / CMUMETERS.TRACE_SLOT_MS, d = this.model.traceTail(n, end), G = this._traceGrid(d, end);
    c.clearRect(0, 0, CMUMETERS.W, CMUMETERS.H);
    this._traceLanes(c, d, n, G, 0, 0, CMU_TR.x0, false, true);
    this._traceLabels(c, n, end, G);
    return cmuPeak(d.brk);
};

/* TRACE plot layer (off-screen path): the lanes live in two off-screen canvases of the layer's size. A new
 * slot shifts the layer left by whole pixels (one copy onto the other canvas, then the two swap) and only
 * the newest slots are drawn, clipped to the columns right of the last-but-one slot drawn before. The whole
 * layer is drawn again on another window, rpm axis or history, a slot without a record in the part to draw
 * (hatching), stopped data ("now" runs ahead of the newest slot), a step back, or more than TRACE_TAIL_MAX
 * new slots. The layer keeps the x frame of its last whole drawing moved by whole pixels: at most 0.5 px
 * from the exact place (exact again at each whole drawing); its newest part has no level-stretch thinning
 * (0.3 px). The labels (downshift marks, grid numbers) are drawn on the screen with each paint. */
var CMU_TRL = { x: CMU_TR.x0 - 2, y: CMU_TR.rTop - 2, w: CMU_TR.x1 - CMU_TR.x0 + 6, h: CMU_TR.pBot - CMU_TR.rTop + 4 };   // the layer on the screen

/* bring the layer to the window ending at end; returns the highest brake in the window */
CmuMetersTmplt.prototype._traceLayer = function (sec, end)
{
    var P = CMU_TR, L = CMU_TRL, T = this.model.tr, S = this._tl, n = sec * 1000 / CMUMETERS.TRACE_SLOT_MS, i, c, from = 0, j0 = 0;
    var d = this.model.traceTail(n, end), G = this._traceGrid(d, end), s = (P.x1 - P.x0) / (n - 1), first = end - n + 1;
    var whole = !S || S.sec !== sec || S.lo !== G.lo || S.hi !== G.hi || S.hist !== T.hist || end < S.end ||
                end - S.end > CMUMETERS.TRACE_TAIL_MAX || end !== T.slot;
    if (!whole) {
        // what changes lies right of the last-but-one slot drawn, but a steep segment from there reaches half
        // a line width (1.25 px) to its left, plus a pixel of edge smoothing: the clip starts 2.5 px further
        // left, and the path starts early enough that every segment reaching into it is drawn again
        j0 = S.end - 1 - first;
        from = Math.max(0, j0 - 1 - Math.ceil((2.5 + 1.25) / s));
        for (i = from; i < n; i++) { if (d.thr[i] === null && d.brk[i] === null && d.rpm[i] === null) { whole = true; break; } }
    }
    if (whole) {
        c = this._trL[0].ctx;
        c.save(); c.translate(-L.x, -L.y);
        this._traceLanes(c, d, n, G, 0, 0, P.x0, false, false);
        c.restore();
        this._tl = { sec: sec, lo: G.lo, hi: G.hi, hist: T.hist, full: end, px: 0, end: end };
        this._wholeN += 1;
    } else {
        var px = Math.round((end - S.full) * s), dpx = px - S.px, off = px - (end - S.full) * s;
        if (dpx > 0) {   // shift: the other canvas gets this one moved left, then they swap
            this._trL[1].ctx.drawImage(this._trL[0].canvas, -dpx, 0);
            this._trL.reverse();
        }
        var xc = Math.floor(P.x0 + (P.x1 - P.x0) * j0 / (n - 1) - off - 2.5);
        c = this._trL[0].ctx;
        c.save(); c.translate(-L.x, -L.y);
        c.beginPath(); c.rect(xc, L.y, L.x + L.w - xc, L.h); c.clip();
        this._traceLanes(c, d, n, G, from, off, xc, true, false);
        c.restore();
        S.px = px; S.end = end;
    }
    this._trG = G; this._trN = n; this._trEnd = end;
    return cmuPeak(d.brk);
};

CmuMetersTmplt.prototype._traceKey = function ()   // changes when the plot does: the history, the window, "now"
{
    return this.model.tr.ver + "/" + CMUMETERS.traceSec + "/" + this.model.traceEnd();
};

/* title, window buttons and time axis */
CmuMetersTmplt.prototype._traceFrame = function ()
{
    var C = CMUMETERS.C, P = CMU_TR, sec = CMUMETERS.traceSec, k;
    this._text(24, 36, "TRACE", 18, C.dim);
    for (k = 0; k < CMUMETERS.TRACE_WINDOWS.length; k++) {   // window buttons
        var w = CMUMETERS.TRACE_WINDOWS[k], bx = 560 + k * 74, on = w === sec;
        if (on) { this._rect(bx, 16, 66, 30, C.ink); }
        else { this.ctx.strokeStyle = C.line; this.ctx.lineWidth = 2; this.ctx.strokeRect(bx, 16, 66, 30); }
        this._text(bx + 33, 37, w + " s", 15, on ? C.bg : C.dim, "center", true);
    }
    for (k = 0; k <= 4; k++) {   // time axis
        var tx = P.x0 + (P.x1 - P.x0) * k / 4;
        this._text(tx, 432, k === 4 ? "now" : "\u2212" + (sec * (4 - k) / 4) + " s", 13, C.dim, k === 0 ? "left" : (k === 4 ? "right" : "center"));
    }
};

/* TRACE's static background: title, window buttons, time axis, lane names (drawn again for another window) */
CmuMetersTmplt.prototype._traceStatic = function ()
{
    var C = CMUMETERS.C, P = CMU_TR;
    this._traceFrame();
    this._text(P.x0, P.rTop - 6, "RPM", 12, C.dim, "left", true); this._text(P.x0, P.pTop - 6, "THROTTLE \u00b7 BRAKE", 12, C.dim, "left", true);
};

/* lay: the plot from the layer (the page's off-screen path); else as it always was (one cache canvas
 * of the screen's size, or straight onto the screen) */
CmuMetersTmplt.prototype._drawTrace = function (lay)
{
    var C = CMUMETERS.C, P = CMU_TR, L = CMU_TRL, m = this.model, d = m.digits || {}, sec = CMUMETERS.traceSec, k, c = this.ctx;
    var end = m.traceEnd(), key = this._traceKey();
    if (lay) {
        if (this._tlKey !== key || !this._tl) { this._trPeak = this._traceLayer(sec, end); this._tlKey = key; }
        // the two lanes (a line reaches 1.25 px past its lane); between them the static background shows,
        // with the pedal lane's name. Title, buttons, time axis and lane names are on that background
        var lx = P.x0 - L.x, lw = L.w - lx, h1 = P.rBot + 2 - L.y, y2 = P.pTop - 2 - L.y;
        c.drawImage(this._trL[0].canvas, lx, 0, lw, h1, P.x0, L.y, lw, h1);
        c.drawImage(this._trL[0].canvas, lx, y2, lw, L.h - y2, P.x0, L.y + y2, lw, L.h - y2);
        // the plot's labels, where the cached plot had them (clipped to its area)
        c.save(); c.beginPath(); c.rect(0, P.cy0, P.cx1, P.cy1 - P.cy0); c.clip();
        this._traceLabels(c, this._trN, this._trEnd, this._trG);
        c.restore();
    } else {
        if (this._trKey !== key) {
            if (this._trCanvas === undefined) {   // one cache canvas; without one, draw straight to the screen
                try {
                    this._trCanvas = document.createElement("canvas");
                    this._trCanvas.width = CMUMETERS.W; this._trCanvas.height = CMUMETERS.H;
                    this._trCtx = this._trCanvas.getContext("2d");
                } catch (e) { this._trCanvas = null; }
                if (!this._trCtx) { this._trCanvas = null; }
            }
            if (this._trCanvas) { this._trPeak = this._tracePlot(this._trCtx, sec, end); this._trKey = key; this._wholeN += 1; }
        }
        if (this._trCanvas) { c.drawImage(this._trCanvas, 0, CMU_TR.cy0, CMU_TR.cx1, CMU_TR.cy1 - CMU_TR.cy0, 0, CMU_TR.cy0, CMU_TR.cx1, CMU_TR.cy1 - CMU_TR.cy0); }
        else { this._trPeak = this._tracePlot(c, sec, end); this._wholeN += 1; }
        this._traceFrame();
    }
    this._rect(P.x1, 64, 1, 350, "#5c6461");   // "now"
    // right: rpm now, the last downshift (its gears and grade), then small pedal rows
    this._text(660, 80, "RPM", 15, C.dim);
    this._text(776, 126, cmuFmt(d.rpm, 0), 34, d.rpm === null || d.rpm === undefined ? C.dim : C.ink, "right", true);
    var last = m.tr.ds.length ? m.tr.ds[m.tr.ds.length - 1] : null;   // shown while it is on the graph
    this._text(660, 196, "DOWNSHIFT", 15, C.dim);
    if (last && last.slot > end - sec * 1000 / CMUMETERS.TRACE_SLOT_MS && last.slot <= end) {
        var lg = CMUMETERS.DS_GRADES[last.grade];
        // two lines: the gears, then the grade in its colour
        this._text(660, 232, last.from + "\u2192" + last.to, 26, C.ink, "left", true);
        this._text(776, 266, lg[0], 26, C[lg[1]], "right", true);
    } else {
        this._text(660, 232, "--", 26, C.dim, "left", true);
    }
    var pk = this._trPeak === undefined ? null : this._trPeak;
    var rows = [[314, "THROTTLE", cmuFmt(d.thr, 0, " %"), C.thr, d.thr === null || d.thr === undefined ? C.dim : C.ink],
                [360, "BRAKE", cmuFmt(d.brk, 0, " bar"), C.crit, d.brk === null || d.brk === undefined ? C.dim : C.ink],
                [406, "PEAK", cmuFmt(pk, 0, " bar"), C.dim, pk === null ? C.dim : (pk > 100 ? C.crit : C.ink)]];
    for (k = 0; k < rows.length; k++) {
        this._rect(660, rows[k][0] - 33, 4, 11, rows[k][3]);
        this._text(669, rows[k][0] - 23, rows[k][1], 12, C.dim);
        this._text(776, rows[k][0], rows[k][2], 22, rows[k][4], "right", true);
    }
};

CmuMetersTmplt.prototype._drawVitals = function ()
{
    var C = CMUMETERS.C, m = this.model, d = m.digits || {};
    var x0 = 24, w = 752, lo = 20, hi = 130;
    function px(v) { return x0 + (v - lo) / (hi - lo) * w; }
    this._text(24, 36, "VITALS", 18, C.dim);
    this._text(24, 96, "COOLANT", 18, C.dim);
    var cts = cmuFmt(d.ct, 0);
    this._text(24, 214, cts, 120, d.ct === null ? C.dim : C.ink, "left", true);
    // place the unit after the measured width: the car's Tipperary digits are wider than Arial's
    var ctw = this.ctx.measureText ? this.ctx.measureText(cts) : null;
    ctw = ctw && isFinite(ctw.width) && ctw.width > 0 ? ctw.width : cts.length * 72;
    this._text(24 + ctw + 14, 214, "\u00b0C", 40, C.dim);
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
    var vg = cmuGear(d.gear);
    this._text(214, 368, "GEAR", 15, C.dim); this._text(214, 410, vg !== null ? vg : "--", 36, vg !== null ? C.ink : C.dim, "left", true);
    this._text(404, 368, "OUTSIDE", 15, C.dim); this._text(404, 410, cmuFmt(d.ot, 0, " \u00b0C"), 36, d.ot === null ? C.dim : C.ink, "left", true);
    var vcol = d.volt === null || d.volt === undefined ? C.dim : (d.volt <= CMUMETERS.VOLT_CRIT ? C.crit : (d.volt < CMUMETERS.VOLT_LOW ? C.warn : C.ink));
    this._text(594, 368, "VOLTAGE", 15, C.dim); this._text(594, 410, cmuFmt(d.volt, 1, " V"), 36, vcol, "left", true);
};

/* FUEL (design/meters_next_mockup.html, B4): DRIVE AVG, INSTANT bar (0-30 km/L, white tick = DRIVE
 * AVG, grey triangle = TOTAL AVG), the 60-minute chart (six 5-minute bars, dimmer, then thirty 1-minute
 * bars, one pitch; the current minute rightmost and lighter; DRIVE AVG dashed) and five tiles. The
 * daemon sends the values once a second ({"fuel":1,...}); the CUT state comes with every frame. */
var CMU_FUEL = { x0: 484, x1: 776, yT: 84, yB: 214, pitch: (776 - 484) / 30,   // chart: 1-min bars at x 484-776
                 bx0: 24, bx1: 560, by: 290, bh: 26 };                            // INSTANT bar

function cmuHm(sec)   // uptime as h:mm
{
    if (sec === null || sec === undefined) { return "--"; }
    var m = Math.floor(sec / 60);
    return Math.floor(m / 60) + ":" + (m % 60 < 10 ? "0" : "") + (m % 60);
}

// the chart's top: 25 km/L, or more in steps of 5 with about 8 % room over the highest bar or the line
function cmuFuelTop(f)
{
    var top = cmuNum(f.avg) || 0, all = (f.bars || []).concat(f.coarse || []), i;
    for (i = 0; i < all.length; i++) { if (cmuNum(all[i]) !== null && all[i] > top) { top = all[i]; } }
    return Math.max(CMUMETERS.FUEL_CHART_MIN, Math.ceil(top * 1.08 / 5) * 5);
}

CmuMetersTmplt.prototype._measure = function (s, size)
{
    var w = this.ctx.measureText ? this.ctx.measureText(s) : null;
    return w && isFinite(w.width) && w.width > 0 ? w.width : s.length * size * 0.6;
};

// a value with a small dim unit after it (none for "--"); a value wider than maxw shrinks, never spills
CmuMetersTmplt.prototype._valUnit = function (x, y, s, unit, size, color, align, maxw)
{
    var c = this.ctx, us = Math.round(size * 0.42), u = unit && s !== "--" ? " " + unit : "", sw, uw, k;
    c.font = "bold " + size + "px " + CMUMETERS.FONT; sw = this._measure(s, size);
    c.font = "bold " + us + "px " + CMUMETERS.FONT; uw = u ? this._measure(u, us) : 0;
    if (maxw && sw + uw > maxw) {
        k = maxw / (sw + uw);
        size = Math.floor(size * k * 10) / 10; us = Math.floor(us * k * 10) / 10; sw *= k; uw *= k;
    }
    if (align === "right") { x -= sw + uw; }
    this._text(x, y, s, size, color, "left", true);
    if (u) { this._text(x + sw, y, u, us, CMUMETERS.C.dim, "left", true); }
};

CmuMetersTmplt.prototype._tri = function (x0, y0, x1, y1, x2, y2, color)
{
    var c = this.ctx;
    c.beginPath(); c.moveTo(x0, y0); c.lineTo(x1, y1); c.lineTo(x2, y2); c.closePath();
    c.fillStyle = color; c.fill();
};

CmuMetersTmplt.prototype._dash = function (x0, x1, y)   // a 2 px dashed line (6 on, 4 off) from rectangles
{
    var x;
    for (x = x0; x < x1; x += 10) { this._rect(x, y - 1, Math.min(6, x1 - x), 2, CMUMETERS.C.ink); }
};

CmuMetersTmplt.prototype._fuelChart = function (f)
{
    var C = CMUMETERS.C, P = CMU_FUEL, xo0 = P.x0 - 6 * P.pitch, max = f ? cmuFuelTop(f) : CMUMETERS.FUEL_CHART_MIN, i, g, v;
    var avg = f ? cmuNum(f.avg) : null, self = this;
    function y(v) { return P.yB - (P.yB - P.yT) * Math.min(max, v) / max; }
    function bar(x, v, color) { if (cmuNum(v) !== null) { self._rect(x + 1.5, y(v), P.pitch - 3, P.yB - y(v), color); } }
    this._text(xo0, 74, "5 min", 13, C.dim);
    this._text(P.x0, 74, "1 min \u00b7 km/L", 13, C.dim);
    this._rect(xo0, P.yT, P.x1 - xo0, P.yB - P.yT, C.plot);
    for (g = 10; g < max; g += 10) { this._rect(xo0, y(g), P.x1 - xo0, 1, C.line); }
    if (f && f.coarse) { for (i = 0; i < 6; i++) { bar(xo0 + i * P.pitch, f.coarse[i], C.faint); } }   // older: dimmer
    if (f && f.bars) { for (i = 0; i < 30; i++) { v = f.bars[i]; bar(P.x0 + i * P.pitch, v, i === 29 ? C.faint : C.dim); } }
    if (avg !== null) { this._dash(xo0, P.x1, y(avg)); }
    this._text(xo0, 232, "\u221260", 13, C.dim);
    this._text(P.x0, 232, "\u221230", 13, C.dim);
    if (avg !== null) { this._dash(600, 622, 228); this._text(628, 232, "DRIVE", 13, C.dim); }
    this._text(P.x1, 232, "now", 13, C.dim, "right");
};

CmuMetersTmplt.prototype._drawFuel = function ()
{
    var C = CMUMETERS.C, P = CMU_FUEL, m = this.model, f = m.fuelData(), cut = m.cut(), K = CMUMETERS.FUEL_BAR_FULL;
    var avg = f ? cmuNum(f.avg) : null, inst = f ? cmuNum(f.inst) : null, total = f ? cmuNum(f.total) : null, i;
    function bx(v) { return P.bx0 + (P.bx1 - P.bx0) * Math.max(0, Math.min(K, v)) / K; }
    function col(v) { return v === null ? C.dim : C.ink; }
    this._text(24, 36, "FUEL", 18, C.dim);
    this._text(24, 96, "DRIVE AVG", 18, C.dim);
    // DRIVE AVG cut to 0.1 like the car's Fuel Efficiency Monitor (14.39 shows 14.3), not rounded
    this._valUnit(24, 214, cmuFmt(avg === null ? null : Math.floor(avg * 10 + 1e-6) / 10, 1), "km/L", 120, col(avg), "left", 390);   // ends by x 414, clear of the chart
    this._fuelChart(f);
    // INSTANT
    // the TOTAL marker runs along the label row: a label it would cover is left out (only at TOTAL
    // AVG below about 5 or above about 21 km/L). Label spans allow for the wider car font.
    var tx = total !== null ? bx(total) : null, self = this;
    function free(x0, x1) { return tx === null || tx + 9 < x0 || tx - 9 > x1; }
    if (free(24, 100)) { this._text(24, 276, "INSTANT", 15, C.dim); }
    this._rect(P.bx0, P.by, P.bx1 - P.bx0, P.bh, C.line);
    if (free(P.bx1 - 154, P.bx1 - 94)) {
        this._rect(P.bx1 - 152, 266, 2, 12, C.ink); this._text(P.bx1 - 144, 276, "DRIVE", 13, C.dim);
    }
    if (free(P.bx1 - 66, P.bx1)) {
        this._tri(P.bx1 - 66, 267, P.bx1 - 54, 267, P.bx1 - 60, 276, C.ref); this._text(P.bx1, 276, "TOTAL", 13, C.dim, "right");
    }
    if (cut) { this._rect(P.bx0, P.by, P.bx1 - P.bx0, P.bh, C.good); }
    else if (inst !== null) { this._rect(P.bx0, P.by, bx(inst) - P.bx0, P.bh, C.ink); }
    if (avg !== null) { this._rect(bx(avg) - 2, P.by - 8, 4, P.bh + 16, C.bg); this._rect(bx(avg) - 1, P.by - 8, 2, P.bh + 16, C.ink); }
    if (tx !== null) { self._tri(tx - 7, P.by - 20, tx + 7, P.by - 20, tx, P.by - 9, C.ref); }
    for (i = 0; i <= K; i += 10) { this._text(bx(i), P.by + P.bh + 22, String(i), 13, C.dim, i === 0 ? "left" : (i === K ? "right" : "center")); }
    if (cut) { this._text(776, P.by + P.bh - 2, "CUT", 40, C.good, "right", true); }
    else { this._valUnit(776, P.by + P.bh - 2, cmuFmt(inst, 1), "km/L", 40, col(inst), "right", 196); }
    // tiles
    var X = [24, 174, 324, 474, 624], tiles = [["TOTAL AVG", total, 1, "km/L"], ["USED", f ? cmuNum(f.used) : null, 2, "L"],
                 ["CUT", f ? cmuNum(f.cutpct) : null, 0, "%"], ["TIME", null, 0, ""], ["DISTANCE", f ? cmuNum(f.dist) : null, 1, "km"]];
    this._rect(24, 364, 752, 1, C.line);
    for (i = 0; i < tiles.length; i++) {
        var s = i === 3 ? cmuHm(f ? cmuNum(f.up) : null) : cmuFmt(tiles[i][1], tiles[i][2]);
        this._text(X[i], 390, tiles[i][0], 15, C.dim);
        this._valUnit(X[i], 427, s, tiles[i][3], 32, s === "--" ? C.dim : C.ink, "left", i === 4 ? 152 : 144);
    }
};

// QUIET: at or above the shift point the strip is amber every other 250 ms
CmuMetersTmplt.prototype._flash = function ()
{
    var m = this.model, rpm = m.shown.rpm;
    return m.shiftOn() && rpm !== null && rpm >= m.cfg.shift && (Math.floor(m.now() / 250) % 2 === 0);
};

CmuMetersTmplt.prototype._drawQuiet = function ()
{
    var m = this.model, s = m.shown, d = m.digits || {};
    if (this._flash()) { this._rect(0, 0, CMUMETERS.W, 14, CMUMETERS.C.warn); }
    else { this._rpmBar(0, 14, s.rpm, 60); }
    var qg = cmuGear(d.gear);
    this._text(776, 456, qg !== null ? qg : "", 54, "#5c6461", "right", true);
};

/* ---------- off-screen drawing (TRACE plot layer) ----------
 * The off-screen path uses what the stock pages never needed: an off-screen canvas drawn onto another
 * with a negative offset, the 9-argument drawImage, translate and clip. When the screen opens, the
 * canvases are made and a tiny copy is tried on canvases of its own; the pixels are read back when the
 * engine allows it. A canvas that cannot be made, a check that throws or reads wrong, and any exception
 * on the path later switch that page to the drawing of old (straight onto the screen) for as long as the
 * GUI runs, and the frame is painted that way at once. The 10 s report says which path is in use. */
function cmuCanvas(w, h)   // {canvas, ctx} of w x h, or null
{
    var cv = null, cx = null;
    try {
        cv = document.createElement("canvas");
        cv.width = w; cv.height = h;
        cx = cv.getContext("2d");
    } catch (e) { cx = null; }
    if (!cx || cv.width !== w || cv.height !== h) { cmuFree({ canvas: cv }); return null; }
    return { canvas: cv, ctx: cx };
}

function cmuFree(o)   // gives an off-screen canvas's memory back
{
    if (!o || !o.canvas) { return; }
    try { o.canvas.width = 0; o.canvas.height = 0; } catch (e) { /* gone anyway */ }
    o.canvas = null; o.ctx = null;
}

function cmuErrName(e)   // an exception's name, log-safe
{
    var n = e && e.name ? String(e.name).replace(/[^A-Za-z0-9]/g, "").substring(0, 24) : "";
    return n || "x";
}

/* when the screen opens: the check of what the off-screen path uses. Its canvases are made when a page
 * first needs them (_gfxNeed): FUEL, VITALS, ENGINE and QUIET never use them (3.2 MB of 4-byte pixels) */
CmuMetersTmplt.prototype._gfxOpen = function ()
{
    var G = CMUMETERS.gfx, why;
    this._trL = null; this._tl = null; this._tlKey = null; this._wholeN = 0;
    this._bg = null; this._bgKey = null; this._dvLow = false;
    if (G.TRACE && G.DRIVE) { return; }
    why = this._gfxTest();
    if (why) { this._gfxFail("DRIVE", why); this._gfxFail("TRACE", why); }
};

/* the canvases page needs, made the first time it is drawn on this screen: the static background (DRIVE
 * or TRACE, one page at a time) and the two plot layers (TRACE) */
CmuMetersTmplt.prototype._gfxNeed = function (page)
{
    var K = CMUMETERS, G = K.gfx, L = CMU_TRL;
    if ((page !== "DRIVE" && page !== "TRACE") || G[page]) { return; }
    if (!this._bg) {
        this._bg = cmuCanvas(K.W, K.H);
        if (!this._bg) { this._gfxFail("DRIVE", "create"); this._gfxFail("TRACE", "create"); return; }
    }
    if (page === "TRACE" && !this._trL) {
        this._trL = [cmuCanvas(L.w, L.h), cmuCanvas(L.w, L.h)];
        if (!this._trL[0] || !this._trL[1]) { this._gfxFail("TRACE", "create"); }
    }
};

/* a tiny copy with each operation of the path: null when it worked (or ran without exceptions where the
 * pixels cannot be read), else why not ("create", "test": an exception, "pixel": a wrong picture) */
CmuMetersTmplt.prototype._gfxTest = function ()
{
    var a = cmuCanvas(4, 2), b = cmuCanvas(4, 2), t = cmuCanvas(4, 2), why = null, d = null, p;
    function is(i, r, g) {   // pixel i of the 3 x 2 read-back: red or green full, the rest dark
        return (r ? p[4 * i] > 200 : p[4 * i] < 60) && (g ? p[4 * i + 1] > 200 : p[4 * i + 1] < 60) && p[4 * i + 2] < 60;
    }
    if (!a || !b || !t) { why = "create"; }
    else {
        try {
            a.ctx.fillStyle = "#000000"; a.ctx.fillRect(0, 0, 4, 2);
            a.ctx.fillStyle = "#ff0000"; a.ctx.fillRect(1, 0, 1, 1);
            b.ctx.fillStyle = "#000000"; b.ctx.fillRect(0, 0, 4, 2);
            b.ctx.drawImage(a.canvas, -1, 0);                       // negative offset: a's (1,0) red to b's (0,0)
            b.ctx.save(); b.ctx.translate(-2, 0);
            b.ctx.beginPath(); b.ctx.rect(4, 1, 1, 1); b.ctx.clip();   // translated clip: only b's (2,1)
            b.ctx.fillStyle = "#00ff00"; b.ctx.fillRect(0, 0, 8, 2);
            b.ctx.restore();
            t.ctx.drawImage(b.canvas, 0, 0, 3, 2, 0, 0, 3, 2);      // 9 arguments
        } catch (e) { why = "test"; }
        if (!why) {
            try { d = t.ctx.getImageData(0, 0, 3, 2); } catch (e2) { d = null; }   // not readable: exceptions only
            p = d && d.data && d.data.length >= 24 ? d.data : null;
            CMUMETERS.gfx.checked = !!p;
            if (p && !(is(0, 1, 0) && is(1, 0, 0) && is(3, 0, 0) && is(4, 0, 0) && is(5, 0, 1))) { why = "pixel"; }
        }
    }
    cmuFree(a); cmuFree(b); cmuFree(t);
    return why;
};

/* page goes back to the drawing of old for as long as the GUI runs (the first reason is kept) */
CmuMetersTmplt.prototype._gfxFail = function (page, why)
{
    var G = CMUMETERS.gfx;
    if (!G[page]) { G[page] = why; }
    if (page === "TRACE" && this._trL) { cmuFree(this._trL[0]); cmuFree(this._trL[1]); this._trL = null; this._tl = null; this._tlKey = null; }
    if (G.TRACE && G.DRIVE && this._bg) { cmuFree(this._bg); this._bg = null; }
    this._bgKey = null;   // drawn again before it is used next
};

CmuMetersTmplt.prototype._gfxOn = function (page)
{
    var G = CMUMETERS.gfx;
    this._gfxNeed(page);
    if (page === "TRACE") { return !G.TRACE && !!this._trL && !!this._bg; }
    return page === "DRIVE" && !G.DRIVE && !!this._bg;
};

/* the static background of the page (everything on it that never changes, the page dots and BACK
 * included), drawn when the page or its key changes, copied to the screen in place of the background fill */
CmuMetersTmplt.prototype._bgShow = function (page)
{
    var K = CMUMETERS, key = page + "/" + (page === "TRACE" ? K.traceSec : ""), c = this.ctx;
    if (this._bgKey !== key) {
        this._bgKey = null;
        this.ctx = this._bg.ctx;   // the drawing helpers draw onto this.ctx
        try {
            this._rect(0, 0, K.W, K.H, K.C.bg);
            if (page === "DRIVE") { this._drawDrive(1); } else { this._traceStatic(); }
            this._dots();
            this._back(false);
        } finally { this.ctx = c; }
        this._bgKey = key;
    }
    c.drawImage(this._bg.canvas, 0, 0);
};

/* the path in use, for the report: layer (the opening check read the right pixels), layer/unchecked (it
 * ran without exceptions, pixels not readable), direct/<why> */
CmuMetersTmplt.prototype._gfxName = function (page)
{
    var G = CMUMETERS.gfx;
    return G[page] ? "direct/" + G[page] : (G.checked ? "layer" : "layer/unchecked");
};

CmuMetersTmplt.prototype._gfxClose = function ()
{
    if (this._trL) { cmuFree(this._trL[0]); cmuFree(this._trL[1]); this._trL = null; }
    cmuFree(this._bg); this._bg = null; this._bgKey = null;
    if (this._trCanvas) { cmuFree({ canvas: this._trCanvas }); }
    this._trCanvas = undefined; this._trCtx = undefined; this._tl = null;
};

/* a frame: on the off-screen path when the page has one; an exception there switches the page to the
 * drawing of old and the frame is painted that way at once */
CmuMetersTmplt.prototype._draw = function ()
{
    var page = CMUMETERS.PAGES[CMUMETERS.page];
    if (this._gfxOn(page)) {
        try { this._drawPage(page, true); return; }
        catch (e) {
            this._gfxFail(page, "error:" + cmuErrName(e));
            try { this.ctx.restore(); } catch (e2) { /* nothing was saved */ }
            this.ctx.globalAlpha = 1;
        }
    }
    this._drawPage(page, false);
};

CmuMetersTmplt.prototype._drawPage = function (page, lay)
{
    var bg = lay;   // (DRIVE, TRACE) the static background holds the background fill, page dots and BACK
    this._dvLow = false;
    if (this._bgPage !== page) { this._bgKey = null; this._bgPage = page; }   // drawn again each time the page is shown
    if (bg) { this._bgShow(page); }
    else { this._rect(0, 0, CMUMETERS.W, CMUMETERS.H, page === "QUIET" ? "#000000" : CMUMETERS.C.bg); }
    if (this.model.data === null) {   // no frame yet (a first open took 2 s on the car): said, not dashes
        this._text(400, 250, "connecting\u2026", 28, CMUMETERS.C.dim, "center");
    }
    else if (page === "DRIVE") { this._drawDrive(lay ? 2 : 0); }
    else if (page === "ENGINE") { this._drawEngine(); }
    else if (page === "TRACE") { this._drawTrace(lay); }
    else if (page === "VITALS") { this._drawVitals(); }
    else if (page === "FUEL") { this._drawFuel(); }
    else { this._drawQuiet(); }
    if (!bg || this._dvLow) {   // (on the background: again only where the G dot reached them, so they stay on top)
        if (page !== "QUIET") { this._dots(); }
        this._back(page === "QUIET");
    }
    if (this.panel) { this._drawPanel(); }
    if (this.toast) {
        if (this.model.now() > this.toast.until) { this.toast = null; }
        else {
            this._rect(250, 200, 300, 64, "#15191a");
            this._text(400, 242, this.toast.text, 24, CMUMETERS.C.ink, "center", true);
        }
    }
    this._warning();
};

/* ---------- what a frame would show ---------- */

/* The browser shares one core with Android Auto and a painted frame costs tens of ms of it, so a
 * frame is painted only when it would look different. _sig describes the frame _draw would paint
 * now: the values the drawing uses, read the same way and rounded as far as the screen can show
 * (pixels, lit segments, the numbers as text). _loop paints when it differs from the frame on the
 * screen. Everything a _draw function shows that can change belongs in here, the clock included
 * (stale data, the toast's end, the QUIET flash, the trail and "now" on TRACE moving on). */
function cmuPx(v, full, px) { return v === null ? "" : Math.round(Math.max(0, Math.min(1, v / full)) * px); }   // a bar's length

// FUEL: what one message shows, worked out once per message ("up" counts seconds, shown as h:mm)
CmuMetersTmplt.prototype._fuelSig = function (f)
{
    if (this._fuelOf !== f) {
        this._fuelOf = f;
        this._fuelStr = JSON.stringify([f.avg, f.inst, f.total, f.used, f.cutpct, cmuHm(cmuNum(f.up)), f.dist, f.bars, f.coarse]);
    }
    return this._fuelStr;
};

CmuMetersTmplt.prototype._sig = function ()
{
    var K = CMUMETERS, m = this.model, s = m.shown, d = m.digits || {}, page = K.PAGES[K.page], st = m.coolState();
    var a, i, n, x, y, dx = null, dy = null, g = "", tr = "", f;
    function q(v) { return Math.round(Math.max(-1.2, Math.min(1.2, v)) * CMU_G_R); }   // G in pixels
    // every page: the panel and its settings, the toast, the coolant chip and band
    a = [page, this.panel ? 1 : 0, m.cfg.shift, m.shiftOn() ? 1 : 0, m.cfg.scale,
         this.toast && m.now() <= this.toast.until ? this.toast.text : "",
         st, st === "HIGH" || st === "HOT" ? cmuFmt(m.val("ct"), 0) : "", m.data === null ? "connecting" : ""];
    this._sigHead = a.join("|");
    if (page === "DRIVE") {
        for (i = 0; i < m.gmax.length; i++) { g += (m.gmax[i] > 0 ? Math.round(Math.min(m.gmax[i], 1.2) * CMU_G_R) : "") + ","; }
        if (s.gx !== null && s.gy !== null) { dx = q(s.gx); dy = q(s.gy); }
        // the trail: the drawn points that are not under the dot (a steady G leaves none, however many there are)
        for (i = 0, n = m.trail.length; i < n; i += 3) {
            x = q(m.trail[i].x); y = q(m.trail[i].y);
            if (x !== dx || y !== dy) { tr += i + ":" + x + "," + y + ";"; }
        }
        a.push(g, dx, dy, tr ? n + ";" + tr : "", cmuPx(s.thr, 100, 250), cmuPx(s.brk, K.BRK_FULL_BAR, 250),
               cmuFmt(d.thr, 0), cmuFmt(d.brk, 0), cmuFmt(d.lat === null || d.lat === undefined ? null : Math.abs(d.lat), 2),
               cmuFmt(d.lon, 2), cmuFmt(d.v, 0), cmuGear(d.gear));
    } else if (page === "ENGINE") {
        f = this._track();
        a.push(f ? "T" : "L", cmuRpmLit(s.rpm, 40, f), this.drag && this.drag.moved ? "drag" : cmuFmt(d.rpm, 0), cmuGear(d.gear),
               cmuFmt(d.thr, 0), cmuFmt(d.brk, 0), cmuPx(s.thr, 100, 300), cmuPx(s.brk, K.BRK_FULL_BAR, 300),
               cmuFmt(d.ot, 0), cmuFmt(d.it, 0), cmuFmt(d.v, 0), cmuFmt(d.ct, 0));
    } else if (page === "TRACE") {
        a.push(this._traceKey(), cmuFmt(d.rpm, 0), cmuFmt(d.thr, 0), cmuFmt(d.brk, 0));
    } else if (page === "VITALS") {
        a.push(cmuFmt(d.ct, 0), d.ct === null || d.ct === undefined ? "" : Math.round((Math.max(20, Math.min(130, d.ct)) - 20) / 110 * 752),
               cmuFmt(d.it, 0), cmuGear(d.gear), cmuFmt(d.ot, 0), cmuFmt(d.volt, 1));
    } else if (page === "FUEL") {
        f = m.fuelData();
        a.push(f ? this._fuelSig(f) : "", m.cut() ? 1 : 0);
    } else {
        a.push(this._flash() ? "F" : cmuRpmLit(s.rpm, 60, false), cmuGear(d.gear));
    }
    return a.join("|");
};

/* ---------- standard template API ---------- */

CmuMetersTmplt.prototype.handleControllerEvent = function (eventID)
{
    var self = this;
    this._news = true;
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
        else if (CMUMETERS.PAGES[CMUMETERS.page] === "TRACE") {   // next time window
            var ws = CMUMETERS.TRACE_WINDOWS, wi = ws.indexOf(CMUMETERS.traceSec);
            this._setWin(ws[(wi + 1) % ws.length]);
        }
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
    this._gfxClose();   // the off-screen canvases' memory back now, not when the page is collected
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
