// The stock GUI logger (/jci/gui/framework/js/Log.js with /jci/gui/common/js/logDefaults.js) and the
// same two files as item logquiet edits them (patches/gui_log_quiet.py), as the car runs them
// (guiConfig.pcLogging false, the JCILogger plugin): what reaches the log.
// Usage: node gui_log_quiet_test.js <stock Log.js> <stock logDefaults.js> <edited Log.js> <edited logDefaults.js>
// (exit 77 when a file is missing: the private stock root is not on this machine)
'use strict';
const fs = require('fs');
const vm = require('vm');
const files = process.argv.slice(2, 6);
if (files.length !== 4 || !files.every((f) => fs.existsSync(f))) { console.log('skip: stock GUI files not found'); process.exit(77); }
let fails = 0;
function check(c, what) { console.log((c ? 'ok   ' : 'FAIL ') + what); if (!c) fails++; }

function load(logJs, defaults) {
  const lines = [];
  const ctx = { guiConfig: { pcLogging: false }, console: { warn() {}, info() {}, log() {}, error() {} },
    JCILogger: function () { this.JCILog = (m) => lines.push(m); } };
  ctx.window = ctx;
  vm.createContext(ctx);
  vm.runInContext(fs.readFileSync(defaults, 'latin1'), ctx, { filename: 'logDefaults.js' });
  vm.runInContext(fs.readFileSync(logJs, 'latin1') + '\nvar log = new Log();', ctx, { filename: 'Log.js' });
  // each app logs from a file of its own name (Log.js finds the app by the caller's file name)
  const app = (file, uia) => {
    vm.runInContext(`log.addSrcFile("${file}", "${uia}"); function say_${uia}(l, m) { log[l](m); }`, ctx, { filename: file });
    return (level, m) => vm.runInContext(`say_${uia}(${JSON.stringify(level)}, ${JSON.stringify(m)})`, ctx, { filename: file });
  };
  return { lines, sched: app('schedmaintApp.js', 'schedmaint'), sys: app('systemApp.js', 'system'),
           framework: app('BaseApp.js', 'framework'), meters: app('_cmumetersApp.js', '_cmumeters') };
}
const stock = load(files[0], files[1]), quiet = load(files[2], files[3]);
const ready = '* * * * * Sending InitializeGuiComplete event to MMUI_System. * * * * *';
for (const t of [stock, quiet]) {
  t.framework('info', ready);
  t.sched('info', 'maintenance distance 1234'); t.sched('warn', 'maintenance warning'); t.sched('error', 'maintenance error');
  t.sys('info', 'system info'); t.meters('info', 'meters info'); t.sys('debug', 'system debug');
}
const has = (t, m) => t.lines.some((l) => l.indexOf(m) >= 0);
check(has(stock, ready) && has(quiet, ready), 'BaseApp GUI completion reaches JCILogger with stock and edited levels');
check(has(stock, 'maintenance distance 1234') && has(stock, 'system info') && !has(stock, 'system debug'),
      `stock on the car: only __global__ gates (the maintenance Info line passes, Debug does not) (${stock.lines.length} lines)`);
check(!has(quiet, 'maintenance distance 1234'), 'edited: the maintenance app\'s Info line is dropped');
check(has(quiet, 'maintenance warning') && has(quiet, 'maintenance error'), 'edited: its Warn and Error lines still pass');
check(has(quiet, 'system info') && has(quiet, 'meters info') && !has(quiet, 'system debug'),
      'edited: other apps\' Info lines pass as before (system, Meters), Debug as before');
check(quiet.lines.length === stock.lines.length - 1, `edited: exactly one line fewer (${stock.lines.length} -> ${quiet.lines.length})`);
process.exit(fails ? 1 : 0);
