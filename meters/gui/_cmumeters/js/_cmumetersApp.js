/*
 * cmu-tune Meters: GUI framework app (Opera Presto 2.12, ES5 only).
 * Shown when the Applications entry added by cmumetersHook.js is selected. One context ("Start")
 * with one template that draws the dashboard on a canvas.
 */
log.addSrcFile("_cmumetersApp.js", "_cmumeters");

function _cmumetersApp(uiaId)
{
    baseApp.init(this, uiaId);
}

_cmumetersApp.prototype.appInit = function()
{
    this._contextTable = {
        "Start" : {
            "sbName" : "Meters",
            "template" : "CmuMetersTmplt",
            "templatePath" : "apps/_cmumeters/templates/CmuMeters",
            "readyFunction" : this._startReady.bind(this)
        }
    };
    // MMUI messages for the proxy app arrive here while the dashboard is up; none are needed
    this._messageTable = {};
};

_cmumetersApp.prototype._startReady = function()
{
    log.info("cmu-tune meters: dashboard shown");
};

framework.registerAppLoaded("_cmumeters", null, false);
