#!/usr/bin/env node
// Static check for the glasses console (console.html): script syntax and
// the in-DOM Vue template compile with the vendored Vue build. Runs in a
// second; the Playwright E2E (console-e2e.py) is still the real proof.
//
//   node console-check.js ../../packages/regoggles-console-debug/files/console.html
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const htmlPath = process.argv[2] || path.join(__dirname, '..', '..', 'packages', 'regoggles-console-debug', 'files', 'console.html');
const html = fs.readFileSync(htmlPath, 'utf8');
let failed = 0;
const bad = (m) => { failed++; console.log('FAIL ' + m); };
const ok = (m) => console.log('PASS ' + m);

// ── script: syntax ─────────────────────────────────────────────
const scripts = [...html.matchAll(/<script>([\s\S]*?)<\/script>/g)].map((m) => m[1]);   // inline only
if (scripts.length !== 1) bad(`expected one inline <script>, found ${scripts.length}`);
try {
  new vm.Script(scripts[0], { filename: 'console-inline.js' });
  ok('inline script parses');
} catch (e) { bad('inline script syntax: ' + e.message); }

// ── template: compile with the vendored Vue ────────────────────
const appOpen = html.indexOf('<div id="app"');
const appTagEnd = html.indexOf('>', appOpen) + 1;
const scriptAt = html.indexOf('<script src=');
if (appOpen < 0 || scriptAt < 0) bad('#app markup not found');
const tpl = html.slice(appTagEnd, html.lastIndexOf('</div>', scriptAt));
// the page loads /vendor/vue.js; the tree keeps the vendored build
const vendor = path.join(path.dirname(htmlPath), 'vendor', 'vue.js');
const sandbox = { console };          // the global build wants window/self/globalThis
sandbox.window = sandbox.self = sandbox.globalThis = sandbox;
vm.createContext(sandbox);
try {
  vm.runInContext(fs.readFileSync(vendor, 'utf8'), sandbox, { filename: 'vue.js' });
} catch (e) { bad('vendored Vue does not load under node: ' + e.message); process.exit(1); }
// the page runs the same vendored build, so what compiles here compiles there
try {   // no DOM here: the browser's entity decoder is replaced by a no-op
  sandbox.Vue.compile(tpl, { decodeEntities: (raw) => raw });
  ok(`template compiles with the vendored Vue ${sandbox.Vue.version} (${tpl.length} bytes)`);
}
catch (e) { bad('template does not compile: ' + String(e.message).split('\n').slice(0, 6).join(' | ')); }

// ── every t('key') used in markup or code exists in both locales ──
// the dictionaries are built in several places (base block + later
// additions), so evaluate them instead of grepping
const i18nSrc = scripts[0].slice(scripts[0].indexOf('const I18N = '), scripts[0].indexOf('const ORIGIN_HOST'))
  .replace('const I18N =', 'var I18N =');
// t('key') only: t('prefix.' + x) is dynamic and checked by the sets below
const keys = new Set([...html.matchAll(/\bt\('([a-z0-9._-]+)'\s*([+,)])/g)].filter((m) => m[2] !== '+').map((m) => m[1]));
const sets = { 'rec.state.': ['recording', 'closed', 'interrupted', 'unknown'], '': ['imu0', 'imu1'],
  'cap.state.': ['starting', 'recording'],
  // peripheral names nice() may look up
  'n.': ['camera-0', 'camera-1', 'imu-0', 'imu-1', 'wq', 'wifi', 'py32', 'tof', 'wq:white', 'regoggles:green'] };
try {
  vm.runInContext(i18nSrc, sandbox, { filename: 'console-i18n.js' });
  const zh = sandbox.I18N.zh, en = sandbox.I18N.en;
  for (const [pre, names] of Object.entries(sets)) names.forEach((n) => keys.add(pre + n));
  const miss = [...keys].filter((k) => !(k in zh) || !(k in en));
  if (miss.length) bad('i18n keys missing in zh/en: ' + miss.join(', ')); else ok(`i18n: ${keys.size} used keys present in zh and en`);
} catch (e) { bad('i18n dictionaries do not evaluate: ' + e.message); }

// ── CSS: every var(--x) is defined, and no block defines the same custom
// property twice (a later `--r:12px` next to `--r:#dc2626` silently turned
// every red that read var(--r) into "invalid at computed time")
{
  const css = [...html.matchAll(/<style>([\s\S]*?)<\/style>/g)].map((m) => m[1]).join('\n');
  const defined = new Set(), dup = [];
  for (const m of css.matchAll(/\{([^{}]*)\}/g)) {
    const seen = new Set();
    for (const d of m[1].matchAll(/(--[a-zA-Z0-9-]+)\s*:/g)) {
      defined.add(d[1]);
      if (seen.has(d[1]) && !dup.includes(d[1])) dup.push(d[1]);
      seen.add(d[1]);
    }
  }
  const undef = [...new Set([...css.matchAll(/var\((--[a-zA-Z0-9-]+)/g)].map((m) => m[1]))].filter((v) => !defined.has(v));
  if (dup.length) bad('CSS custom property defined twice in one block: ' + dup.join(', ')); else ok('CSS: no custom property defined twice');
  if (undef.length) bad('CSS var() without a definition: ' + undef.join(', ')); else ok(`CSS: ${defined.size} custom properties, every var() resolves`);
}

console.log(failed ? `\n${failed} problem(s)` : '\nconsole static check clean');
process.exit(failed ? 1 : 0);
