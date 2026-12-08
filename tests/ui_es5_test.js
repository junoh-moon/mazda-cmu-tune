// The car's Opera runs ES5 only. Parse the five complete generated GUI files
// (as the recipes produce them from the stock files) and patches/uiprobe.js with
// a real ES5 parser: acorn, which node ships as an internal dependency, so
// run with `node --expose-internals`. Nothing is downloaded or vendored.
// Usage: node --expose-internals tests/ui_es5_test.js <stock rootfs> <oracle dir>
'use strict';
const assert = require('assert').strict;
const fs = require('fs');
const path = require('path');
const [root, oracle] = process.argv.slice(2);
if (!root || !oracle || oracle === 'stock' || !fs.existsSync(root)) {
    console.log('SKIP ES5 parse: no stock root or generated files');
    process.exit(0);
}
let acorn;
try {
    acorn = require('internal/deps/acorn/acorn/dist/acorn');
} catch (err) {
    console.log('SKIP ES5 parse: the acorn parser is unavailable in this node (' + process.version + ', ' + err.code + ')');
    process.exit(0);
}
const parse = text => acorn.parse(text, {ecmaVersion: 5});
let failed = false;
function test(title, fn) {
    try {fn(); console.log('PASS', title);}
    catch (e) {console.error('FAIL', title, e.stack); failed = true;}
}
const files = ['GuiFramework.js', 'Transitions.js', 'TransitionsGen.js', 'List2Ctrl.js', 'MainMenuCtrl.js']
    .map(name => [name, path.join(oracle, name)])
    .concat([['patches/uiprobe.js', path.join(__dirname, '..', 'patches/uiprobe.js')]]);
for (const [name, file] of files) test('ES5 parse of ' + name, () => parse(fs.readFileSync(file, 'utf8')));
// Each of these, appended to a real file's text (a scratch copy in memory), must be rejected.
const mutations = {
    arrow: 'var f = () => 1;', 'arrow after a URL string': 'var u = "http://example/"; var f = () => 1;',
    let: 'let a = 1;', const: 'const a = 1;', template: 'var s = `a`;', class: 'class A {}',
    spread: 'f(...a);', 'for-of': 'for (var a of b) {}', 'default parameter': 'function f(a = 1) {}',
    'shorthand property': 'var o = {a};', 'shorthand method': 'var o = {m() {}};',
    destructuring: 'var {a} = o;', 'trailing call comma': 'f(1,);', 'computed property': 'var o = {[k]: 1};',
    'optional chaining': 'a?.b;', 'nullish coalescing': 'a ?? b;'
};
for (const [name, file] of files) {
    const text = fs.readFileSync(file, 'utf8');
    test('ES5 check rejects every mutation of ' + name, () => {
        for (const [what, code] of Object.entries(mutations))
            assert.throws(() => parse(text + '\n' + code + '\n'), SyntaxError, what);
    });
}
process.exitCode = failed ? 1 : 0;
