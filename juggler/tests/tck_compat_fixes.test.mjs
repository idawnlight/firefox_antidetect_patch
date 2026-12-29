// Firefox 162.0.2 surgical TCK compatibility fixes:
// 1. Headless GTK nsDragService provides StealthHeadlessDragSession without GTK/GDK.
// 2. NetworkObserver emits URI.specIgnoringRef so #hash is stripped from request/response URLs.
// 3. TargetRegistry dirPath follows RFC 6265 §5.1.4 (no trailing slash on non-root paths).
// 4. TargetRegistry toggles network.proxy.allow_hijacking_localhost while any proxy is active.
// 5. Runtime.js filters HTML_PARSER__DOCTYPE and sandbox/no-exception promise rejections from console spam
//    while preserving real console errors (e.g. CORS), pageerror exceptions, and user_gesture_in_evaluate=false.
//
// Run: node --test juggler/tests/tck_compat_fixes.test.mjs

import { test } from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';

const JUGGLER = path.join(path.dirname(fileURLToPath(import.meta.url)), '..');
const TREE = path.join(JUGGLER, '..');
const readJuggler = rel => fs.readFileSync(path.join(JUGGLER, rel), 'utf8');
const readTree = rel => fs.readFileSync(path.join(TREE, rel), 'utf8');

function loadModule(rel, scope, names) {
  const source = readJuggler(rel).replace(/^export /gm, '');
  vm.createContext(scope);
  vm.runInContext(source + `\n;globalThis.__out = { ${names.join(', ')} };`, scope);
  return scope.__out;
}

test('1. GTK nsDragService allows headless GetInstance and returns StealthHeadlessDragSession', () => {
  const src = readTree('widget/gtk/nsDragService.cpp');
  assert.match(src, /class StealthHeadlessDragSession final : public nsBaseDragSession/);
  const getInst = src.slice(src.indexOf('nsDragService::GetInstance()'), src.indexOf('nsDragService::nsDragService()'));
  assert.doesNotMatch(getInst, /return nullptr;/);
  const createSess = src.slice(src.indexOf('nsDragService::CreateDragSession()'), src.indexOf('nsDragService::StartDragSession('));
  assert.match(createSess, /if \(gfxPlatform::IsHeadless\(\)\) \{\s*return MakeAndAddRef<StealthHeadlessDragSession>\(\);/);
});

test('2. NetworkObserver strips #hash using URI.specIgnoringRef', () => {
  const emitted = [];
  const Ci = {
    nsIContentPolicy: { TYPE_OTHER: 1 },
    nsIUploadChannel: class {},
    nsIUploadChannel2: class {},
    nsITransportSecurityInfo: { TLS_VERSION_1: 1, TLS_VERSION_1_1: 2, TLS_VERSION_1_2: 3, TLS_VERSION_1_3: 4 },
  };
  class Helper {}
  const { NetworkRequest, PageNetwork } = loadModule('NetworkObserver.js', {
    Components: { classes: {}, interfaces: Ci, utils: {}, results: {}, manager: {}, Constructor: () => function () {} },
    ChromeUtils: { importESModule: () => ({ Helper, NetUtil: {}, ChannelEventSinkFactory: {}, newProxyInfoFor: () => null }) },
    Services: {},
    dump: () => {},
  }, ['NetworkRequest', 'PageNetwork']);

  const req = Object.create(NetworkRequest.prototype);
  req.requestId = 'r1';
  req._frameId = 'f1';
  req.httpChannel = {
    URI: {
      spec: 'http://localhost:8080/empty.html#hash',
      specIgnoringRef: 'http://localhost:8080/empty.html',
    },
    loadInfo: { externalContentPolicyType: 1, internalContentPolicyType: 1 },
    requestMethod: 'GET',
    visitRequestHeaders() {},
  };
  req._pageNetwork = { emit: (ev, payload) => emitted.push([ev, payload]) };
  req._sendOnRequest(false);
  assert.equal(emitted.length, 1);
  assert.equal(emitted[0][0], PageNetwork.Events.Request);
  assert.equal(emitted[0][1].url, 'http://localhost:8080/empty.html');
});

test('3. TargetRegistry dirPath matches RFC 6265 §5.1.4 default-path rules', () => {
  const stored = [];
  const nsICookie = { SAMESITE_UNSET: 256, SAMESITE_NONE: 0, SAMESITE_LAX: 1, SAMESITE_STRICT: 2, SCHEME_UNSET: 0 };
  const nsICookieValidation = { eOK: 0 };
  class Helper {}
  const NetUtil = {
    newURI(url) {
      const u = new URL(url);
      return { host: u.hostname, filePath: u.pathname, scheme: u.protocol.slice(0, -1) };
    },
  };
  const { BrowserContext, dirPath } = loadModule('TargetRegistry.js', {
    Ci: { nsICookie, nsICookieValidation },
    Cc: {},
    Components: { results: {} },
    ChromeUtils: { importESModule: () => ({ Helper, NetUtil }) },
    Services: {
      cookies: {
        add(host, cookiePath, name) {
          stored.push({ host, path: cookiePath, name });
          return { result: 0 };
        },
      },
    },
    dump: () => {},
  }, ['BrowserContext', 'dirPath']);

  assert.equal(dirPath('/foo/bar'), '/foo');
  assert.equal(dirPath('/foo/bar/baz.html'), '/foo/bar');
  assert.equal(dirPath('/foo/'), '/foo');
  assert.equal(dirPath('/empty.html'), '/');
  assert.equal(dirPath('/'), '/');
  assert.equal(dirPath(''), '/');

  const ctx = Object.create(BrowserContext.prototype);
  ctx.userContextId = 0;
  ctx.setCookies([
    { url: 'http://localhost:8000/empty.html', name: 'root', value: '1' },
    { url: 'http://localhost:8000/foo/bar', name: 'nested', value: '2' },
  ]);
  assert.deepEqual(stored, [
    { host: 'localhost', path: '/', name: 'root' },
    { host: 'localhost', path: '/foo', name: 'nested' },
  ]);
});

test('4. TargetRegistry toggles network.proxy.allow_hijacking_localhost with proxy presence and restores cleanly', () => {
  const user = new Map();
  const prefs = {
    prefHasUserValue: name => user.has(name),
    getBoolPref: name => user.get(name),
    getStringPref: (name, fb) => (user.has(name) ? user.get(name) : fb),
    setBoolPref: (name, v) => user.set(name, v),
    setStringPref: (name, v) => user.set(name, v),
    clearUserPref: name => user.delete(name),
  };
  class Helper {}
  const { syncTrrPrefs } = loadModule('TrrPrefs.js', { Services: { prefs }, URL }, ['syncTrrPrefs']);
  const { GoneContexts } = loadModule('GoneContexts.js', {}, ['GoneContexts']);
  let nextUc = 10;
  const modules = {
    Helper,
    syncTrrPrefs,
    GoneContexts,
    ContextualIdentityService: { create: () => ({ userContextId: nextUc++ }), remove() {} },
    newProxyInfoFor: p => {
      if (!p || p.type === 'refused') throw new Error('NS_ERROR_NOT_IMPLEMENTED');
      return {};
    },
    proxyForHost: (r, h) => (!r || r.bypass.some(b => h.endsWith(b)) ? null : r),
  };
  const { TargetRegistry, BrowserContext } = loadModule('TargetRegistry.js', {
    Ci: {}, Cc: {}, Components: { results: {} },
    ChromeUtils: { importESModule: () => modules },
    Services: { prefs, obs: { notifyObservers() {} } },
    NetUtil: {},
    dump: () => {},
  }, ['TargetRegistry', 'BrowserContext']);

  prefs.setStringPref('network.trr.uri', 'https://doh.example/dns-query');
  const reg = Object.create(TargetRegistry.prototype);
  reg._browserProxy = null;
  reg._browserProxyDecided = false;
  reg._browserProxyListeners = [];
  reg._proxiesWithClashingAuthCacheKeys = new Set();
  reg._browserContextIdToBrowserContext = new Map();
  reg._userContextIdToBrowserContext = new Map();

  // No proxy -> pref untouched
  reg.setNoBrowserProxy();
  assert.equal(user.has('network.proxy.allow_hijacking_localhost'), false);

  // Browser proxy -> set true before decision callback fires
  let seenAtDecision = null;
  reg.onBrowserProxyDecided(() => { seenAtDecision = user.get('network.proxy.allow_hijacking_localhost'); });
  reg.setBrowserProxy({ type: 'http', host: 'localhost', port: 8080, bypass: [] });
  assert.equal(seenAtDecision, true);
  assert.equal(user.get('network.proxy.allow_hijacking_localhost'), true);

  // Remove browser proxy with no context proxy -> restored (cleared)
  reg.setNoBrowserProxy();
  assert.equal(user.has('network.proxy.allow_hijacking_localhost'), false);

  // Context proxy -> set true
  const ctx = new BrowserContext(reg, 'ctx-1', false);
  ctx.setProxy({ type: 'http', host: '127.0.0.1', port: 8081, bypass: [] });
  assert.equal(user.get('network.proxy.allow_hijacking_localhost'), true);

  // Pre-existing user true is preserved even when proxy is removed
  const reg2 = Object.create(TargetRegistry.prototype);
  reg2._browserProxy = null;
  reg2._browserProxyDecided = false;
  reg2._browserProxyListeners = [];
  reg2._proxiesWithClashingAuthCacheKeys = new Set();
  reg2._browserContextIdToBrowserContext = new Map();
  reg2._userContextIdToBrowserContext = new Map();
  user.set('network.proxy.allow_hijacking_localhost', true);
  reg2.setBrowserProxy({ type: 'http', host: 'localhost', port: 8080, bypass: [] });
  reg2.setNoBrowserProxy();
  assert.equal(user.get('network.proxy.allow_hijacking_localhost'), true);
});

test('5. Runtime.js suppresses Quirks Mode and sandbox unhandled-rejection console spam while keeping CORS, pageerror, and stealth gesture pref', () => {
  class ScriptError {
    constructor(fields) { Object.assign(this, fields); }
  }
  let registeredListener = null;
  const win = { id: 'win-1' };
  const Ci = {
    nsIScriptError: ScriptError,
    nsIConsoleListener: {},
    nsIConsoleMessage: { debug: 0, info: 1, warn: 2, error: 3 },
    nsIConsoleAPIStorage: {},
    nsIPrincipal: {},
  };
  const scope = {
    Debugger: class { constructor() {} },
    Components: {
      interfaces: Ci,
      classes: {
        '@mozilla.org/consoleAPI-storage;1': { getService: () => ({ addLogEventListener() {}, removeLogEventListener() {} }) },
        '@mozilla.org/systemprincipal;1': { createInstance: () => ({}) },
      },
      utils: {},
    },
    ChromeUtils: { generateQI: () => () => {} },
    Services: {
      wm: { getOuterWindowWithId: id => (id === 42 ? win : null) },
      console: {
        registerListener: l => { registeredListener = l; },
        unregisterListener() {},
      },
      obs: { addObserver() {}, removeObserver() {} },
    },
    createEvent: () => {
      const listeners = [];
      const fn = cb => { listeners.push(cb); return () => {}; };
      fn._listeners = listeners;
      return fn;
    },
    emitEvent: (ev, ...args) => { for (const l of ev._listeners) l(...args); },
  };
  vm.createContext(scope);
  vm.runInContext(readJuggler('content/Runtime.js') + '\n;globalThis.__Runtime = Runtime;', scope);

  const rt = new scope.__Runtime(false);
  rt._windowToExecutionContext.set(win, { id: () => 'ctx-1' });
  const consoles = [];
  const errors = [];
  rt.events.onConsoleMessage(m => consoles.push(m));
  rt.events.onRuntimeError(e => errors.push(e));

  // Quirks Mode warning -> suppressed
  registeredListener.observe(new ScriptError({
    outerWindowID: 42,
    category: 'HTML_PARSER__DOCTYPE',
    logLevel: 2,
    hasException: false,
    isPromiseRejection: false,
    message: '[JavaScript Warning: "This page is in Quirks Mode..."]',
    lineNumber: 0, columnNumber: 0, sourceName: 'http://localhost/empty.html',
  }));
  assert.equal(consoles.length, 0);
  assert.equal(errors.length, 0);

  // Sandbox unhandled promise rejection (isPromiseRejection=true, hasException=false) -> suppressed from console
  registeredListener.observe(new ScriptError({
    outerWindowID: 42,
    category: 'content javascript',
    logLevel: 3,
    hasException: false,
    isPromiseRejection: true,
    message: '[JavaScript Error: "Error: error"]',
    lineNumber: 1, columnNumber: 1, sourceName: 'eval',
  }));
  assert.equal(consoles.length, 0);
  assert.equal(errors.length, 0);

  // Real CORS nsIScriptError -> still emitted as console error
  registeredListener.observe(new ScriptError({
    outerWindowID: 42,
    category: 'CORS',
    logLevel: 3,
    hasException: false,
    isPromiseRejection: false,
    message: 'Cross-Origin Request Blocked: CORS',
    lineNumber: 1, columnNumber: 1, sourceName: 'http://localhost/',
  }));
  assert.equal(consoles.length, 1);
  assert.equal(consoles[0].type, 'error');
  assert.match(consoles[0].args[0].value, /CORS/);

  // Real pageerror (hasException=true, including main-world Promise rejection) -> still emitted as onRuntimeError
  registeredListener.observe(new ScriptError({
    outerWindowID: 42,
    category: 'content javascript',
    logLevel: 3,
    hasException: true,
    isPromiseRejection: true,
    errorMessage: 'Error: sad :(',
    stack: 'at page.js:1:1',
    lineNumber: 1, columnNumber: 1, sourceName: 'http://localhost/page.js',
  }));
  assert.equal(consoles.length, 1);
  assert.equal(errors.length, 1);
  assert.equal(errors[0].message, 'Error: sad :(');

  // Stealth invariant: zoom.stealth.juggler.user_gesture_in_evaluate still defaults to false
  const runtimeSrc = readJuggler('content/Runtime.js');
  const gestureMatches = [...runtimeSrc.matchAll(/getBoolPref\("zoom\.stealth\.juggler\.user_gesture_in_evaluate",\s*(true|false)\)/g)];
  assert.equal(gestureMatches.length, 2);
  assert.ok(gestureMatches.every(m => m[1] === 'false'));
});
