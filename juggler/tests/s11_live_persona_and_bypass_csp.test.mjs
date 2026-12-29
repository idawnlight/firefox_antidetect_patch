// S11 verification:
// 1. Browser.applyLivePersona closed-whitelist protocol validation, atomic pref
//    rollback on error, explicit per-context override tracking, and live SW broadcast.
// 2. PageAgent.addScriptTag / addStyleTag importmap refusal, data-block <script>
//    insertion without waiting for load, per-element jugglerMarkBypassCSPElement
//    before DOM insertion, and synchronous token-based bypassCSP scope bracketing.
// 3. Runtime.ExecutionContext synchronous token-based bypassCSP scope bracketing
//    (released before awaiting returned Promises and on exceptions).
// 4. StealthWindowsVersion.sys.mjs TelemetryEnvironment & UsageReporting helpers.
//
// Run: node --test juggler/tests/s11_live_persona_and_bypass_csp.test.mjs

import { test } from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';

const JUGGLER = path.join(path.dirname(fileURLToPath(import.meta.url)), '..');
const REPO = path.join(JUGGLER, '..');
const readJuggler = rel => fs.readFileSync(path.join(JUGGLER, rel), 'utf8');
const plain = v => JSON.parse(JSON.stringify(v));

function loadModule(source, scope, names) {
  const transformed = source.replace(/^export /gm, '');
  vm.createContext(scope);
  vm.runInContext(transformed + `\n;globalThis.__exports = { ${names.join(', ')} };`, scope);
  return scope.__exports;
}

function loadProtocol() {
  const { t, checkScheme } = loadModule(readJuggler('protocol/PrimitiveTypes.js'), {}, ['t', 'checkScheme']);
  const { protocol } = loadModule(
    readJuggler('protocol/Protocol.js'),
    { ChromeUtils: { importESModule: () => ({ t }) } },
    ['protocol'],
  );
  return { protocol, checkScheme };
}

function makePrefsMock(initial = {}) {
  const store = new Map(Object.entries(initial));
  return {
    store,
    prefHasUserValue: name => store.has(name),
    getStringPref: (name, fallback = '') => store.has(name) ? String(store.get(name)) : fallback,
    getIntPref: (name, fallback = 0) => store.has(name) ? Number(store.get(name)) : fallback,
    setStringPref: (name, value) => { store.set(name, String(value)); },
    setIntPref: (name, value) => { store.set(name, Number(value)); },
    clearUserPref: name => { store.delete(name); },
  };
}

function loadTargetRegistry(prefs, swmCalls = []) {
  const sharedData = new Map();
  const swm = {
    stealthUpdateLanguageOverrideForUserContext(ucid, lang) {
      swmCalls.push(['lang', ucid, lang]);
    },
    stealthUpdateTimezoneOverrideForUserContext(ucid, tz) {
      swmCalls.push(['tz', ucid, tz]);
    },
  };
  const anything = new Proxy(function () {}, {
    get: (_t, prop) => {
      if (prop === 'Helper') {
        return class Helper {
          decorateAsEventEmitter() {}
          contextCookieKey(id) { return 'ctx-' + id; }
          pageCookieKey(id) { return 'page-' + id; }
        };
      }
      return class {};
    },
  });
  const scope = {
    Components: { classes: {}, interfaces: {}, utils: {}, results: {} },
    Cc: {
      '@mozilla.org/serviceworkers/manager;1': {
        getService: () => swm,
      },
    },
    Ci: { nsIServiceWorkerManager: {} },
    Services: {
      prefs,
      ppmm: { sharedData: { set: (k, v) => sharedData.set(k, v), flush() {}, has: k => sharedData.has(k), delete: k => sharedData.delete(k) } },
    },
    ChromeUtils: { importESModule: () => anything },
    dump: () => {},
    Intl,
  };
  return loadModule(readJuggler('TargetRegistry.js'), scope, ['TargetRegistry', 'BrowserContext']);
}

function makeMockContext(BrowserContext, registry, userContextId, browserContextId) {
  const ctx = Object.create(BrowserContext.prototype);
  ctx._registry = registry;
  ctx.browserContextId = browserContextId;
  ctx.userContextId = userContextId;
  ctx.languageOverride = 'en-US, en';
  ctx.hasExplicitLanguageOverride = false;
  ctx.timezoneOverride = 'America/New_York';
  ctx.hasExplicitTimezoneOverride = false;
  ctx.invalidTimezoneId = undefined;
  ctx.hasExplicitGeolocationOverride = false;
  ctx.crossProcessCookie = { initScripts: [], bindings: [], settings: {} };
  ctx.pages = new Set();
  registry._browserContextIdToBrowserContext.set(browserContextId, ctx);
  return ctx;
}

function makeMockPage(ctx, { failGeo = false } = {}) {
  const calls = [];
  const browsingContext = {
    timezoneOverride: ctx.timezoneOverride !== undefined ? ctx.timezoneOverride : '',
    languageOverride: ctx.languageOverride !== undefined ? ctx.languageOverride : '',
  };
  const page = {
    calls,
    _linkedBrowser: { browsingContext },
    updateLanguageOverride() {
      if (ctx.languageOverride === undefined)
        return;
      browsingContext.languageOverride = ctx.languageOverride;
      calls.push(['lang', ctx.languageOverride]);
    },
    updateTimezoneOverride() {
      if (ctx.timezoneOverride === undefined)
        return;
      browsingContext.timezoneOverride = ctx.timezoneOverride;
      calls.push(['tz', ctx.timezoneOverride]);
    },
    async applyContextSetting(name, value) {
      if (failGeo && name === 'geolocation' && value !== undefined)
        throw new Error('simulated geolocation broadcast failure');
      calls.push(['setting', name, value]);
    },
  };
  ctx.pages.add(page);
  return page;
}

test('Protocol.js closed whitelist for Browser.applyLivePersona and Page.addScriptTag/addStyleTag', () => {
  const { protocol, checkScheme } = loadProtocol();
  const scheme = protocol.domains.Browser.methods.applyLivePersona.params;

  const fullValid = {
    timezoneId: 'Europe/Berlin',
    locale: 'de-DE, de, en-US, en',
    uiLocale: 'de-DE',
    geolocation: { latitude: 52.52, longitude: 13.405, accuracy: 25 },
    hardwareConcurrency: 8,
    storageQuotaMb: 65536,
    prefersReducedMotion: true,
    prefersReducedTransparency: 0,
    mediaEnumerationMs: 240,
    voicesList: 'Microsoft Hedda - German (Germany)|de-DE|1|1',
    noiseSeed: 123456,
    webgl: {
      vendor: 'Google Inc. (NVIDIA)',
      renderer: 'ANGLE (NVIDIA, NVIDIA GeForce RTX 3060 Direct3D11 vs_5_0 ps_5_0)',
      extensions: 'ANGLE_instanced_arrays,EXT_blend_minmax',
      webgl2Extensions: 'EXT_color_buffer_float',
      intParams: '3379|16384',
      floatParams: '33901|1:1',
      int2Params: '3386|32767:32767',
      shaderPrecisions: '35633*36338|-127:127:23',
    },
  };
  const d1 = {};
  assert.equal(checkScheme(scheme, fullValid, d1), true, d1.error);

  const d2 = {};
  assert.equal(checkScheme(scheme, { timezoneId: 'UTC', arbitraryPref: 'evil' }, d2), false);
  assert.match(d2.error, /arbitraryPref/);

  const d3 = {};
  assert.equal(checkScheme(scheme, { webgl: { vendor: 'x', unknownField: 'y' } }, d3), false);
  assert.match(d3.error, /unknownField/);

  const scriptScheme = protocol.domains.Page.methods.addScriptTag.params;
  assert.equal(checkScheme(scriptScheme, { frameId: 'f1', content: '1+1', type: 'application/json' }, {}), true);
  const styleScheme = protocol.domains.Page.methods.addStyleTag.params;
  assert.equal(checkScheme(styleScheme, { frameId: 'f1', url: 'https://example.com/a.css' }, {}), true);
});

test('Browser.applyLivePersona applies whitelisted prefs, respects explicit per-context overrides, and broadcasts to SWs', async () => {
  const prefs = makePrefsMock({
    'juggler.timezone.override': 'America/New_York',
    'juggler.locale.override': 'en-US, en',
  });
  const swmCalls = [];
  const { TargetRegistry, BrowserContext } = loadTargetRegistry(prefs, swmCalls);

  const registry = Object.create(TargetRegistry.prototype);
  registry._browserContextIdToBrowserContext = new Map();
  registry._sessionGeolocation = undefined;

  const ctxDefault = makeMockContext(BrowserContext, registry, 0, undefined);
  const ctxPinned = makeMockContext(BrowserContext, registry, 1, 'ctx-1');
  const pageDefault = makeMockPage(ctxDefault);
  const pagePinned = makeMockPage(ctxPinned);

  // Pin explicit overrides on ctxPinned.
  ctxPinned.setLanguageOverride('ja-JP, ja');
  ctxPinned.setTimezoneOverride('Asia/Tokyo');
  await ctxPinned.applySetting('geolocation', { latitude: 35.68, longitude: 139.76, accuracy: 10 });
  assert.equal(ctxPinned.hasExplicitLanguageOverride, true);
  assert.equal(ctxPinned.hasExplicitTimezoneOverride, true);
  assert.equal(ctxPinned.hasExplicitGeolocationOverride, true);
  pagePinned.calls.length = 0;

  await registry.applyLivePersona({
    timezoneId: 'Europe/Paris',
    locale: 'fr-FR, fr, en-US, en',
    uiLocale: 'fr-FR',
    geolocation: { latitude: 48.8566, longitude: 2.3522, accuracy: 15 },
    hardwareConcurrency: 12,
    storageQuotaMb: 32768,
    prefersReducedMotion: true,
    prefersReducedTransparency: false,
    mediaEnumerationMs: 255,
    voicesList: 'Microsoft Hortense - French (France)|fr-FR|1|1',
    noiseSeed: 987654,
    webgl: { vendor: 'V1', renderer: 'R1', extensions: 'E1', webgl2Extensions: 'E2', intParams: '1|2', floatParams: '3|4', int2Params: '5|6:7', shaderPrecisions: '8*9|1:2:3' },
  });

  assert.equal(prefs.getStringPref('juggler.timezone.override'), 'Europe/Paris');
  assert.equal(prefs.getStringPref('juggler.locale.override'), 'fr-FR, fr, en-US, en');
  assert.equal(prefs.getStringPref('intl.accept_languages'), 'fr-FR, fr, en-US, en');
  assert.equal(prefs.getStringPref('intl.locale.requested'), 'fr-FR');
  assert.equal(prefs.getIntPref('zoom.stealth.hw_concurrency'), 12);
  assert.equal(prefs.getIntPref('zoom.stealth.storage.quota_mb'), 32768);
  assert.equal(prefs.getIntPref('ui.prefersReducedMotion'), 1);
  assert.equal(prefs.getIntPref('ui.prefersReducedTransparency'), 0);
  assert.equal(prefs.getIntPref('zoom.stealth.media.enumeration_ms'), 255);
  assert.equal(prefs.getStringPref('zoom.stealth.voices.list'), 'Microsoft Hortense - French (France)|fr-FR|1|1');
  assert.equal(prefs.getIntPref('zoom.stealth.fpp.hw_seed'), 987654);
  assert.equal(prefs.getStringPref('zoom.stealth.webgl.vendor'), 'V1');
  assert.equal(prefs.getStringPref('zoom.stealth.webgl2.extensions'), 'E2');

  // Default context (no explicit overrides) got all three live updates + SW broadcast.
  assert.equal(ctxDefault.timezoneOverride, 'Europe/Paris');
  assert.equal(ctxDefault.languageOverride, 'fr-FR, fr, en-US, en');
  assert.deepEqual(plain(ctxDefault.crossProcessCookie.settings.geolocation), { latitude: 48.8566, longitude: 2.3522, accuracy: 15 });
  assert.deepEqual(swmCalls, [
    ['tz', 0, 'Europe/Paris'],
    ['lang', 0, 'fr-FR, fr, en-US, en'],
  ]);

  // Pinned context kept its explicit overrides untouched.
  assert.equal(ctxPinned.languageOverride, 'ja-JP, ja');
  assert.equal(ctxPinned.timezoneOverride, 'Asia/Tokyo');
  assert.deepEqual(plain(ctxPinned.crossProcessCookie.settings.geolocation), { latitude: 35.68, longitude: 139.76, accuracy: 10 });
  assert.deepEqual(pagePinned.calls, []);

  // Clearing explicit overrides restores session values and re-enables session tracking.
  ctxPinned.setLanguageOverride(undefined);
  ctxPinned.setTimezoneOverride(undefined);
  await ctxPinned.applySetting('geolocation', undefined);
  assert.equal(ctxPinned.hasExplicitLanguageOverride, false);
  assert.equal(ctxPinned.hasExplicitTimezoneOverride, false);
  assert.equal(ctxPinned.hasExplicitGeolocationOverride, false);
  assert.equal(ctxPinned.languageOverride, 'fr-FR, fr, en-US, en');
  assert.equal(ctxPinned.timezoneOverride, 'Europe/Paris');
  assert.deepEqual(plain(ctxPinned.crossProcessCookie.settings.geolocation), { latitude: 48.8566, longitude: 2.3522, accuracy: 15 });
});

test('Browser.applyLivePersona rejects unknown/invalid fields and rolls back atomically on runtime failure', async () => {
  const prefs = makePrefsMock({
    'juggler.timezone.override': 'America/New_York',
    'zoom.stealth.hw_concurrency': 4,
  });
  const { TargetRegistry, BrowserContext } = loadTargetRegistry(prefs);
  const registry = Object.create(TargetRegistry.prototype);
  registry._browserContextIdToBrowserContext = new Map();
  registry._sessionGeolocation = undefined;

  const ctx = makeMockContext(BrowserContext, registry, 0, undefined);
  makeMockPage(ctx, { failGeo: true });

  // Validation rejections leave all prefs untouched.
  await assert.rejects(() => registry.applyLivePersona({ hardwareConcurrency: 8, unknownKey: 1 }), /unknown field/);
  await assert.rejects(() => registry.applyLivePersona({ timezoneId: '+05:00' }), /timezoneId/);
  await assert.rejects(() => registry.applyLivePersona({ locale: 'en-US, ' }), /locale/);
  await assert.rejects(() => registry.applyLivePersona({ voicesList: 'BadEntryWithoutPipes' }), /voicesList/);
  await assert.rejects(() => registry.applyLivePersona({ webgl: { badSubKey: 'x' } }), /unknown webgl field/);
  assert.equal(prefs.getIntPref('zoom.stealth.hw_concurrency'), 4);
  assert.equal(prefs.getStringPref('juggler.timezone.override'), 'America/New_York');

  // Runtime failure during geolocation broadcast rolls back ALL previously written prefs and context fields.
  await assert.rejects(
    () => registry.applyLivePersona({
      timezoneId: 'Europe/London',
      hardwareConcurrency: 16,
      noiseSeed: 777,
      geolocation: { latitude: 51.5, longitude: -0.12 },
    }),
    /simulated geolocation broadcast failure/,
  );
  assert.equal(prefs.getStringPref('juggler.timezone.override'), 'America/New_York');
  assert.equal(prefs.getIntPref('zoom.stealth.hw_concurrency'), 4);
  assert.equal(prefs.prefHasUserValue('zoom.stealth.fpp.hw_seed'), false);
  assert.equal(ctx.timezoneOverride, 'America/New_York');
  assert.equal(registry._sessionGeolocation, undefined);
});

test('Browser.applyLivePersona rollback restores browsingContext and SW overrides when ctx overrides were undefined', async () => {
  const prefs = makePrefsMock({
    'juggler.timezone.override': 'America/New_York',
    'juggler.locale.override': 'en-US, en',
    'intl.accept_languages': 'en-US, en',
  });
  const swmCalls = [];
  const { TargetRegistry, BrowserContext } = loadTargetRegistry(prefs, swmCalls);
  const registry = Object.create(TargetRegistry.prototype);
  registry._browserContextIdToBrowserContext = new Map();
  registry._sessionGeolocation = undefined;

  // Simulate a fresh BrowserContext before any explicit override: fields are undefined,
  // while BrowsingContext::Attach already seeded browsingContext from session prefs.
  const ctx = makeMockContext(BrowserContext, registry, 0, undefined);
  ctx.timezoneOverride = undefined;
  ctx.languageOverride = undefined;
  const page = makeMockPage(ctx, { failGeo: true });
  page._linkedBrowser.browsingContext.timezoneOverride = 'America/New_York';
  page._linkedBrowser.browsingContext.languageOverride = 'en-US, en';

  await assert.rejects(
    () => registry.applyLivePersona({
      timezoneId: 'Europe/Berlin',
      locale: 'de-DE, de',
      geolocation: { latitude: 52.52, longitude: 13.405 },
    }),
    /simulated geolocation broadcast failure/,
  );

  // Prefs rolled back.
  assert.equal(prefs.getStringPref('juggler.timezone.override'), 'America/New_York');
  assert.equal(prefs.getStringPref('juggler.locale.override'), 'en-US, en');
  // Context fields restored to undefined.
  assert.equal(ctx.timezoneOverride, undefined);
  assert.equal(ctx.languageOverride, undefined);
  // Live browsingContext directly restored to session prefs (not stuck on Europe/Berlin / de-DE!).
  assert.equal(page._linkedBrowser.browsingContext.timezoneOverride, 'America/New_York');
  assert.equal(page._linkedBrowser.browsingContext.languageOverride, 'en-US, en');
  // ServiceWorker broadcast rolled back to restored session prefs (NOT empty string '').
  assert.deepEqual(swmCalls, [
    ['tz', 0, 'Europe/Berlin'],
    ['lang', 0, 'de-DE, de'],
    ['tz', 0, 'America/New_York'],
    ['lang', 0, 'en-US, en'],
  ]);
});

test('PageAgent.addScriptTag and addStyleTag handle importmap refusal, data blocks, and bypassCSP marking order', async () => {
  const anything = new Proxy(function () {}, {
    get: (_t, prop) => {
      if (prop === 'Helper') return class {};
      return class {};
    },
  });
  const { PageAgent } = loadModule(
    readJuggler('content/PageAgent.js'),
    {
      Components: { interfaces: {}, results: {}, utils: {} },
      Cc: {
        '@mozilla.org/widget/dragservice;1': { getService: () => ({}) },
        '@mozilla.org/observer-service;1': { getService: () => ({}) },
      },
      Ci: { nsIDragService: {}, nsIObserverService: {} },
      ChromeUtils: { importESModule: () => anything },
    },
    ['PageAgent'],
  );

  const events = [];
  let nextToken = 1;
  function makeAgent(bypassCSPEnabled) {
    events.length = 0;
    const appended = [];
    const windowUtils = {
      jugglerMarkBypassCSPElement(el) { events.push(['mark', el.tagName, el.type || el.rel || '']); },
      jugglerEnterBypassCSPScope() {
        const tok = nextToken++;
        events.push(['enter', tok]);
        return tok;
      },
      jugglerLeaveBypassCSPScope(tok) { events.push(['leave', tok]); },
    };
    const doc = {
      createElement(tag) {
        const listeners = new Map();
        return {
          tagName: tag.toUpperCase(),
          type: '',
          rel: '',
          src: '',
          href: '',
          textContent: '',
          addEventListener(name, fn) { listeners.set(name, fn); },
          removeEventListener(name) { listeners.delete(name); },
          _fire(name) { const fn = listeners.get(name); if (fn) fn(); },
        };
      },
      head: {
        appendChild(el) {
          events.push(['append', el.tagName, el.type || el.rel || '', el.textContent || el.src || el.href]);
          appended.push(el);
          if (el.src || el.href)
            queueMicrotask(() => el._fire('load'));
        },
      },
    };
    const win = { docShell: { bypassCSPEnabled }, windowUtils, document: doc };
    const ctx = { rawValueToRemoteObject: el => ({ objectId: 'obj-' + el.tagName, type: 'object', subtype: 'node' }) };
    const frame = { domWindow: () => win, mainExecutionContext: () => ctx };
    const agent = Object.create(PageAgent.prototype);
    agent._frameTree = { frame: id => (id === 'f1' ? frame : null) };
    agent._runtime = { findExecutionContext: () => ctx };
    return { agent, appended };
  }

  // 1. Refuse importmap with inline content (case-insensitive) without appending anything.
  {
    const { agent, appended } = makeAgent(true);
    await assert.rejects(
      () => agent._addScriptTag({ frameId: 'f1', type: 'ImportMap', content: '{"imports":{}}' }),
      /importmap/i,
    );
    assert.equal(appended.length, 0);
    assert.deepEqual(events, []);
  }

  // 1b. Refuse importmap with url unconditionally (prevents indefinite hang waiting for non-existent load).
  {
    const { agent, appended } = makeAgent(true);
    await assert.rejects(
      () => agent._addScriptTag({ frameId: 'f1', type: 'importmap', url: 'https://example.com/map.json' }),
      /importmap/i,
    );
    assert.equal(appended.length, 0);
    assert.deepEqual(events, []);
  }

  // 2. Data-block <script type="application/json"> inserts directly without waiting for load or marking.
  {
    const { agent, appended } = makeAgent(true);
    const res = await agent._addScriptTag({ frameId: 'f1', type: 'application/ld+json', content: '{"@type":"WebPage"}' });
    assert.equal(res.objectId, 'obj-SCRIPT');
    assert.equal(appended.length, 1);
    assert.equal(appended[0].textContent, '{"@type":"WebPage"}');
    assert.deepEqual(events, [['append', 'SCRIPT', 'application/ld+json', '{"@type":"WebPage"}']]);
  }

  // 3. Executable inline <script> under bypassCSPEnabled marks element BEFORE appendChild and brackets scope.
  {
    const { agent } = makeAgent(true);
    const tok = nextToken;
    await agent._addScriptTag({ frameId: 'f1', content: 'window.x = 1;' });
    assert.deepEqual(events, [
      ['mark', 'SCRIPT', ''],
      ['enter', tok],
      ['append', 'SCRIPT', '', 'window.x = 1;'],
      ['leave', tok],
    ]);
  }

  // 4. External stylesheet <link> and inline <style> mark BEFORE appendChild.
  {
    const { agent } = makeAgent(true);
    const tok = nextToken;
    await agent._addStyleTag({ frameId: 'f1', url: 'https://example.com/s.css' });
    assert.deepEqual(events, [
      ['mark', 'LINK', 'stylesheet'],
      ['enter', tok],
      ['append', 'LINK', 'stylesheet', 'https://example.com/s.css'],
      ['leave', tok],
    ]);
  }

  // 5. With bypassCSPEnabled=false, neither mark nor scope is invoked.
  {
    const { agent } = makeAgent(false);
    await agent._addStyleTag({ frameId: 'f1', content: 'body { color: green; }' });
    assert.deepEqual(events, [
      ['append', 'STYLE', 'text/css', 'body { color: green; }'],
    ]);
  }
});

test('Runtime.ExecutionContext brackets synchronous evaluateScript/evaluateFunction with bypassCSP scope only', async () => {
  const runtimeScope = {
    Debugger: class {
      addDebuggee(g) { return g; }
    },
    Components: {
      classes: {
        '@mozilla.org/consoleservice;1': { getService: () => ({ registerListener() {}, unregisterListener() {} }) },
        '@mozilla.org/consoleAPI-storage;1': { getService: () => ({ addLogEventListener() {}, removeLogEventListener() {} }) },
        '@mozilla.org/systemprincipal;1': { createInstance: () => ({}) },
      },
      interfaces: { nsIConsoleService: {}, nsIConsoleAPIStorage: {}, nsIPrincipal: {} },
    },
    ChromeUtils: { generateQI: () => () => {} },
    Services: {
      prefs: { getBoolPref: () => false },
      console: { registerListener() {}, unregisterListener() {} },
    },
    Cu: { isRemoteProxy: () => false, isDeadWrapper: () => false },
    dump: () => {},
  };
  runtimeScope.Debugger.Object = class {};
  vm.createContext(runtimeScope);
  vm.runInContext(readJuggler('content/Runtime.js'), runtimeScope);

  const trace = [];
  let resolvePending;
  const fakePromiseObj = new runtimeScope.Debugger.Object();
  fakePromiseObj.isPromise = true;
  fakePromiseObj.unsafeDereference = () => ({});
  fakePromiseObj.isProxy = false;
  fakePromiseObj.class = 'Object';

  const fakeFnObj = {
    callable: true,
    apply() {
      trace.push('apply');
      return { return: 42 };
    },
  };

  let nextToken = 100;
  const domWindow = {
    docShell: { bypassCSPEnabled: true },
    windowUtils: {
      jugglerEnterBypassCSPScope() {
        const tok = nextToken++;
        trace.push(['enter', tok]);
        return tok;
      },
      jugglerLeaveBypassCSPScope(tok) { trace.push(['leave', tok]); },
    },
  };

  const runtime = new runtimeScope.Runtime(false);
  runtime._awaitPromise = async () => {
    trace.push('awaitPromise');
    await new Promise(r => { resolvePending = r; queueMicrotask(r); });
    return { success: true, obj: 99 };
  };

  const contextGlobal = {
    executeInGlobal(code) {
      trace.push(['exec', code]);
      if (code === 'asyncOp()')
        return { return: fakePromiseObj };
      if (code === 'boom()')
        throw new Error('sync boom');
      return { return: fakeFnObj };
    },
  };

  const ctx = runtime.createExecutionContext(domWindow, contextGlobal, { frameId: 'f1' });

  // Async Promise returned: scope MUST turn off BEFORE awaiting the promise!
  const r1 = await ctx.evaluateScript('asyncOp()');
  assert.deepEqual(plain(r1), { value: 99 });
  assert.deepEqual(trace, [
    ['enter', 100],
    ['exec', 'asyncOp()'],
    ['leave', 100],
    'awaitPromise',
  ]);

  // Synchronous throw still turns scope off in finally.
  trace.length = 0;
  await assert.rejects(() => ctx.evaluateScript('boom()'), /sync boom/);
  assert.deepEqual(trace, [
    ['enter', 101],
    ['exec', 'boom()'],
    ['leave', 101],
  ]);

  // evaluateFunction brackets fn.apply synchronously.
  trace.length = 0;
  const r2 = await ctx.evaluateFunction('() => 42', []);
  assert.deepEqual(plain(r2), { value: 42 });
  assert.deepEqual(trace, [
    ['exec', '(() => 42)'],
    ['enter', 102],
    'apply',
    ['leave', 102],
  ]);
});

test('StealthWindowsVersion.sys.mjs populates TelemetryEnvironment and UsageReporting without host leakage', () => {
  const src = fs.readFileSync(
    path.join(REPO, 'toolkit/components/telemetry/app/StealthWindowsVersion.sys.mjs'),
    'utf8',
  );
  const {
    parseStealthWindowsVersion,
    stealthTelemetryOSData,
    stealthApplyUsageReportingOS,
  } = loadModule(src, {}, [
    'parseStealthWindowsVersion',
    'stealthTelemetryOSData',
    'stealthApplyUsageReportingOS',
  ]);

  assert.deepEqual(plain(parseStealthWindowsVersion('10.0.22631.4169')), {
    name: 'Windows_NT',
    os: 'WINNT',
    version: '10.0',
    build: 22631,
    ubr: 4169,
  });
  assert.equal(parseStealthWindowsVersion(''), null);
  assert.equal(parseStealthWindowsVersion('11.0.22631.4169'), null);
  assert.equal(parseStealthWindowsVersion('10.0.0.1'), null);

  const prefs = makePrefsMock({ 'zoom.stealth.os.windows_version': '10.0.26100.1742' });
  const recorded = {};
  const metric = key => ({ set: v => { recorded[key] = v; } });
  const glean = {
    systemOs: {
      name: metric('systemOs.name'),
      version: metric('systemOs.version'),
      locale: metric('systemOs.locale'),
      windowsBuildNumber: metric('systemOs.windowsBuildNumber'),
      windowsUbr: metric('systemOs.windowsUbr'),
    },
    usage: {
      os: metric('usage.os'),
      osVersion: metric('usage.osVersion'),
      windowsBuildNumber: metric('usage.windowsBuildNumber'),
    },
  };
  const env = { _osData: null };
  assert.equal(stealthTelemetryOSData(env, glean, () => 'en-US', prefs), true);
  assert.deepEqual(plain(env._osData), { name: 'Windows_NT', version: '10.0', windowsBuildNumber: 26100 });
  assert.equal(recorded['systemOs.name'], 'Windows_NT');
  assert.equal(recorded['systemOs.version'], '10.0');
  assert.equal(recorded['systemOs.windowsBuildNumber'], 26100);
  assert.equal(recorded['systemOs.windowsUbr'], 1742);

  assert.equal(stealthApplyUsageReportingOS(glean, prefs), true);
  assert.equal(recorded['usage.os'], 'WINNT');
  assert.equal(recorded['usage.osVersion'], '10.0');
  assert.equal(recorded['usage.windowsBuildNumber'], 26100);

  const emptyPrefs = makePrefsMock({});
  assert.equal(stealthTelemetryOSData({ _osData: null }, glean, () => 'en-US', emptyPrefs), false);
  assert.equal(stealthApplyUsageReportingOS(glean, emptyPrefs), false);
});
