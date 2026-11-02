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
    BACK_W: 130, BACK_H: 64,      // touch area of "< BACK" in the lower left corner               // bars and dot follow the data with this time constant
    DIGIT_MS: 250,            // numbers change at most 4 times a second
    STALE_MS: 600,            // no message for this long: every value is "--"
    FPS_REPORT_MS: 10000,
    RPM_MAX: 8000, RPM_WARN: 7000, RPM_RED: 7500, SHIFT_AT: 7200,
    COOL_HOT_ON: 105, COOL_HOT_OFF: 102, COOL_RED: 110, COOL_OK: 80, COOL_COLD: 60,
    VOLT_LOW: 12.0, VOLT_CRIT: 11.8,   // colour only (cranking dips below these for a moment)
    G_TRAIL_MS: 1500, G_SECTORS: 24,
    C: { bg: "#0b0d0e", ink: "#e8ecea", dim: "#7d8783", line: "#262c2e", cold: "#5aa7e0",
         warn: "#f0a33a", crit: "#e5483b", thr: "#7fcf8f" },
    FONT: "Tipperary, Arial, Helvetica, sans-serif",
    page: 0                    // kept while the GUI runs, so the dashboard reopens on the same page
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
    this.coolHot = false;
    this.lastStep = 0;
    var i;
    for (i = 0; i < CMUMETERS.G_SECTORS; i++) { this.gmax.push(0); }
}

CmuMetersModel.prototype.onMessage = function (text)
{
    var d;
    try { d = JSON.parse(text); } catch (e) { return false; }
    if (!d || typeof d !== "object") { return false; }
    this.data = d;
    this.dataAt = this.now();
    return true;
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

    // coolant warning with hysteresis
    var ct = this.val("ct");
    if (ct !== null) {
        if (ct >= CMUMETERS.COOL_HOT_ON) { this.coolHot = true; }
        else if (ct <= CMUMETERS.COOL_HOT_OFF) { this.coolHot = false; }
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
    var ct = this.val("ct");
    if (ct === null) { return null; }
    if (ct >= CMUMETERS.COOL_RED) { return "HOT"; }
    if (this.coolHot) { return "HOT"; }
    if (ct < CMUMETERS.COOL_COLD) { return "COLD"; }
    if (ct < CMUMETERS.COOL_OK) { return "WARMING"; }
    return "OK";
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
    this.ws.onmessage = function (ev) { self.model.onMessage(ev.data); };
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

CmuMetersTmplt.prototype._onDown = function (ev)
{
    var p = this._point(ev);
    this._down = { x: p.x, y: p.y, t: new Date().getTime() };
};

CmuMetersTmplt.prototype._onUp = function (ev)
{
    var d = this._down, p = this._point(ev);
    this._down = null;
    if (!d) { return; }
    var dx = p.x - d.x, dy = p.y - d.y;
    // swipe: mostly sideways, far enough, not a slow drag (the finger moves the page like a phone)
    if (Math.abs(dx) >= CMUMETERS.SWIPE_PX && Math.abs(dx) > 1.5 * Math.abs(dy) &&
            new Date().getTime() - d.t <= CMUMETERS.SWIPE_MS) {
        this._setPage(CMUMETERS.page + (dx < 0 ? 1 : -1));
        return;
    }
    if (Math.abs(dx) > 20 || Math.abs(dy) > 20) { return; }   // neither a swipe nor a tap
    this._onTap(p.x, p.y);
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

CmuMetersTmplt.prototype._rpmBar = function (y, h, rpm, segs)
{
    var C = CMUMETERS.C, i, w = 752 / segs;
    if (!this._rpmCols || this._rpmCols.length !== segs) {   // colours per segment, computed once
        this._rpmCols = [];
        for (i = 0; i < segs; i++) { this._rpmCols.push(cmuRpmColor((i + 0.5) / segs * CMUMETERS.RPM_MAX)); }
    }
    for (i = 0; i < segs; i++) {
        var lo = i / segs * CMUMETERS.RPM_MAX;
        var off = lo >= CMUMETERS.RPM_RED ? "#3a2422" : C.line;   // the red zone stays visible when unlit
        this._rect(24 + i * w + 1, y, w - 3, h, (rpm !== null && lo < rpm) ? this._rpmCols[i] : off);
    }
};

CmuMetersTmplt.prototype._rpmScale = function (y)   // ticks every 500 rpm, numbers every 1000
{
    var C = CMUMETERS.C, k, x;
    for (k = 0; k <= CMUMETERS.RPM_MAX; k += 500) {
        x = 24 + k / CMUMETERS.RPM_MAX * 752;
        var major = k % 1000 === 0;
        this._rect(Math.round(x) - 1, y, 2, major ? 9 : 5, k >= CMUMETERS.RPM_RED ? C.crit : C.dim);
        if (major) {
            this._text(x, y + 28, String(k / 1000), 16, k >= CMUMETERS.RPM_RED ? C.crit : C.dim,
                       k === 0 ? "left" : (k === CMUMETERS.RPM_MAX ? "right" : "center"));
        }
    }
    this._text(776, y + 48, "\u00d71000 rpm", 12, C.dim, "right");
};

CmuMetersTmplt.prototype._coolChip = function ()
{
    var st = this.model.coolState();
    if (st === "COLD" || st === "WARMING") { this._text(776, 36, st, 18, CMUMETERS.C.cold, "right", true); }
};

CmuMetersTmplt.prototype._warning = function ()
{
    if (this.model.coolState() !== "HOT") { return; }
    var C = CMUMETERS.C, ct = this.model.val("ct");
    this._rect(0, 0, CMUMETERS.W, 78, C.crit);
    this._text(24, 50, "COOLANT HOT", 30, "#ffffff", "left", true);
    this._text(776, 50, cmuFmt(ct, 0, " \u00b0C"), 30, "#ffffff", "right", true);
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
    this._vbar(600, 90, 46, 250, s.brk === null ? null : s.brk / 100, C.crit, "BRK");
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
    this._rpmBar(56, 64, s.rpm, 40);
    this._rpmScale(122);
    this._text(24, 200, "RPM", 15, C.dim);
    this._text(24, 250, cmuFmt(d.rpm, 0), 48, d.rpm === null ? C.dim : C.ink, "left", true);
    this._text(270, 390, d.gear ? String(d.gear) : "-", 220, d.gear ? C.ink : C.dim, "center", true);
    this._text(270, 420, "GEAR", 15, C.dim, "center");
    this._text(470, 182, "THROTTLE", 15, C.dim); this._text(770, 182, cmuFmt(d.thr, 0, " %"), 15, C.ink, "right");
    this._hbar(470, 190, 300, 22, s.thr === null ? null : s.thr / 100, C.thr);
    this._text(470, 240, "BRAKE", 15, C.dim); this._text(770, 240, cmuFmt(d.brk, 0, " %"), 15, C.ink, "right");
    this._hbar(470, 248, 300, 22, s.brk === null ? null : s.brk / 100, C.crit);
    this._text(470, 312, "OUTSIDE", 15, C.dim); this._text(470, 348, cmuFmt(d.ot, 0, " \u00b0C"), 36, d.ot === null ? C.dim : C.ink, "left", true);
    this._text(640, 312, "INTAKE", 15, C.dim); this._text(640, 348, cmuFmt(d.it, 0, " \u00b0C"), 36, d.it === null ? C.dim : C.ink, "left", true);
    this._text(470, 392, "SPEED", 15, C.dim); this._text(470, 428, cmuFmt(d.v, 0), 36, d.v === null ? C.dim : C.ink, "left", true);
    this._text(640, 392, "COOLANT", 15, C.dim); this._text(640, 428, cmuFmt(d.ct, 0, " \u00b0C"), 36, d.ct === null ? C.dim : C.ink, "left", true);
};

CmuMetersTmplt.prototype._drawVitals = function ()
{
    var C = CMUMETERS.C, m = this.model, d = m.digits || {};
    var x0 = 24, w = 752, lo = 20, hi = 120;
    function px(v) { return x0 + (v - lo) / (hi - lo) * w; }
    this._text(24, 36, "VITALS", 18, C.dim);
    this._text(24, 96, "COOLANT", 18, C.dim);
    this._text(24, 214, cmuFmt(d.ct, 0), 120, d.ct === null ? C.dim : C.ink, "left", true);
    this._text(24 + (d.ct === null ? 120 : (String(Math.round(d.ct)).length * 66)), 214, "\u00b0C", 40, C.dim);
    var st = m.coolState();
    if (st) {
        var col = st === "HOT" ? C.crit : (st === "OK" ? C.dim : C.cold);
        var c = this.ctx;
        c.strokeStyle = col; c.lineWidth = 2;
        c.beginPath();
        c.moveTo(590, 120); c.lineTo(746, 120); c.arc(746, 150, 30, -Math.PI / 2, Math.PI / 2, false);
        c.lineTo(590, 180); c.arc(590, 150, 30, Math.PI / 2, 3 * Math.PI / 2, false); c.stroke();
        this._text(668, 160, st, 26, col, "center", true);
    }
    this._rect(px(20), 262, px(60) - px(20), 14, "rgba(90,167,224,0.55)");
    this._rect(px(60), 262, px(80) - px(60), 14, "rgba(90,167,224,0.25)");
    this._rect(px(80), 262, px(105) - px(80), 14, C.line);
    this._rect(px(105), 262, px(110) - px(105), 14, C.warn);
    this._rect(px(110), 262, px(120) - px(110), 14, C.crit);
    if (d.ct !== null && d.ct !== undefined) {
        var mx = px(Math.max(lo, Math.min(hi, d.ct))), cc = this.ctx;
        cc.beginPath(); cc.moveTo(mx, 254); cc.lineTo(mx - 10, 238); cc.lineTo(mx + 10, 238); cc.closePath();
        cc.fillStyle = C.ink; cc.fill();
    }
    this._text(px(20), 300, "20", 14, C.dim); this._text(px(60), 300, "60", 14, C.dim, "center");
    this._text(px(80), 300, "80", 14, C.dim, "center"); this._text(px(105), 300, "105", 14, C.dim, "center");
    this._text(px(120), 300, "120", 14, C.dim, "right");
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
    var flash = s.rpm !== null && s.rpm >= CMUMETERS.SHIFT_AT && (Math.floor(m.now() / 250) % 2 === 0);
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
    this._warning();
};

/* ---------- standard template API ---------- */

CmuMetersTmplt.prototype.handleControllerEvent = function (eventID)
{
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
        return "consumed";
    case "selectStart": case "leftStart": case "rightStart": case "up": case "down": case "upStart": case "downStart":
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
    if (this.ws) {
        this.ws.onclose = null;
        try { this.ws.close(); } catch (e) { /* already closed */ }
        this.ws = null;
    }
    if (this.divElt) {
        this.divElt.removeEventListener("mousedown", this._downHandler, false);
        this.divElt.removeEventListener("mouseup", this._upHandler, false);
    }
};

framework.registerTmpltLoaded("CmuMetersTmplt");
