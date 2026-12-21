// First Browser.newPage ordering against _startCompletePromise, FirstStartup,
// SessionStore.promiseAllWindowsRestored, and Nimbus ExperimentAPI.ready().
//
// Run: node --test juggler/tests/first_page_startup_ordering.test.mjs

import { test } from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';

const ROOT = path.join(path.dirname(fileURLToPath(import.meta.url)), '..');
const read = rel => fs.readFileSync(path.join(ROOT, rel), 'utf8');

function loadModule(rel, scope, names) {
  const source = read(rel).replace(/^export /gm, '');
  vm.createContext(scope);
  vm.runInContext(source + `\n;globalThis.__names = { ${names.join(', ')} };`, scope);
  return scope.__names;
}

function deferred() {
  let resolve, reject;
  const promise = new Promise((res, rej) => { resolve = res; reject = rej; });
  return { promise, resolve, reject };
}

test('BrowserHandler Browser.newPage awaits _startCompletePromise when defined', async () => {
  const order = [];
  const start = deferred();
  const { BrowserHandler } = loadModule('protocol/BrowserHandler.js', {
    ChromeUtils: {
      importESModule: () => ({
        AddonManager: {},
        XPIProvider: {},
        TargetRegistry: { Events: {} },
        Helper: class {},
        PageHandler: class {},
        AppConstants: {},
      }),
    },
    Services: {},
    Ci: {},
    Components: { classes: {}, interfaces: {} },
  }, ['BrowserHandler']);

  const registry = {
    async newPage({ browserContextId }) {
      order.push('newPage:' + browserContextId);
      return 'target-1';
    },
  };
  const handler = new BrowserHandler({}, {}, registry, start.promise, () => {});
  const pending = handler['Browser.newPage']({ browserContextId: 'ctx-1' });
  await Promise.resolve();
  assert.deepEqual(order, [], 'newPage must wait for _startCompletePromise');

  order.push('startComplete');
  start.resolve();
  const res = await pending;
  assert.equal(res.targetId, 'target-1');
  assert.deepEqual(order, ['startComplete', 'newPage:ctx-1']);

  // When _startCompletePromise is undefined, Browser.newPage still succeeds.
  const noStartHandler = new BrowserHandler({}, {}, registry, undefined, () => {});
  assert.equal((await noStartHandler['Browser.newPage']({ browserContextId: 'ctx-2' })).targetId, 'target-1');
});

function buildTargetRegistryEnv({
  firstStartupLoaded = false,
  firstStartup = null,
  sessionStore = null,
  experimentAPI = null,
  timeoutMsOverride = null,
  order = [],
  userContextId = 0,
  openWindow = null,
}) {
  const imported = [];
  class EventEmitter {
    on() {}
    off() {}
    once() {}
    emit() {}
  }
  const Cr = { NS_BINDING_ABORTED: 0x804b0002 };
  const Ci = {
    nsIMutableArray: {},
    nsISupportsString: {},
    nsISupportsPRUint32: {},
    nsIWebBrowserChrome: { CHROME_MINIMAL_POPUP: 1 },
  };
  const { Helper } = loadModule('Helper.js', {
    Cc: { '@mozilla.org/uuid-generator;1': { getService: () => ({}) } },
    Services: { obs: { addObserver() {}, removeObserver() {} } },
    Ci, Cr,
    ChromeUtils: { importESModule: () => ({ EventEmitter }) },
  }, ['Helper']);

  const fakeBrowser = {
    focus() { order.push('browser.focus'); },
  };
  const fakeTarget = { id: () => 'page-target-1' };
  let registryInstance = null;

  const scope = {
    Ci,
    Components: {
      results: Cr,
      utils: {
        isESModuleLoaded(uri) {
          if (uri === 'resource://gre/modules/FirstStartup.sys.mjs')
            return firstStartupLoaded;
          return false;
        },
      },
    },
    Cc: {
      '@mozilla.org/array;1': { createInstance: () => ({ appendElement() {} }) },
      '@mozilla.org/supports-string;1': { createInstance: () => ({ data: '' }) },
      '@mozilla.org/supports-PRUint32;1': { createInstance: () => ({ data: 0 }) },
    },
    ChromeUtils: {
      importESModule(url) {
        imported.push(url);
        if (url === 'resource://gre/modules/Timer.sys.mjs') {
          return {
            setTimeout: (fn, ms) => setTimeout(fn, timeoutMsOverride !== null && ms >= 1000 ? timeoutMsOverride : ms),
            clearTimeout,
          };
        }
        if (url === 'resource://gre/modules/FirstStartup.sys.mjs')
          return { FirstStartup: firstStartup };
        if (url === 'moz-src:///browser/components/sessionstore/SessionStore.sys.mjs')
          return { SessionStore: sessionStore };
        if (url === 'resource://nimbus/ExperimentAPI.sys.mjs')
          return { ExperimentAPI: experimentAPI };
        return {
          Helper,
          StealthCursor: class {},
          ContentMux: class {},
          GoneContexts: { recordFor: () => null, entries: () => [] },
          newProxyInfoFor: () => null,
          proxyForHost: () => null,
          syncTrrPrefs: () => {},
          Preferences: {},
          ContextualIdentityService: { getPublicIdentities: () => [] },
          NetUtil: {},
          AppConstants: { BROWSER_CHROME_URL: 'chrome://browser/content/browser.xhtml' },
        };
      },
    },
    Services: {
      scriptSecurityManager: { getSystemPrincipal: () => ({}) },
      ww: {
        openWindow() {
          order.push('openWindow');
          if (openWindow)
            return openWindow(registryInstance);
          registryInstance._browserToTarget.set(fakeBrowser, fakeTarget);
          return {
            document: { readyState: 'complete' },
            delayedStartupPromise: Promise.resolve().then(() => order.push('windowReady')),
            gBrowser: { browsers: [fakeBrowser] },
          };
        },
      },
    },
    dump: () => {},
    Date,
    Promise,
    Math,
  };

  const { TargetRegistry } = loadModule('TargetRegistry.js', scope, ['TargetRegistry']);
  registryInstance = Object.create(TargetRegistry.prototype);
  registryInstance._browserToTarget = new Map();
  registryInstance.browserContextForId = () => ({ userContextId, invalidTimezoneId: undefined });
  return { registry: registryInstance, imported };
}

test('first newPage waits for FirstStartup, windowReady, SessionStore, then ExperimentAPI; second page skips them', async () => {
  const order = [];
  const firstStartup = {
    NOT_STARTED: 0,
    IN_PROGRESS: 1,
    TIMED_OUT: 2,
    SUCCESS: 3,
    state: 1,
  };
  const sessionRestored = deferred();
  const experimentReady = deferred();
  let experimentReadyCalls = 0;

  const { registry, imported } = buildTargetRegistryEnv({
    firstStartupLoaded: true,
    firstStartup,
    sessionStore: { promiseAllWindowsRestored: sessionRestored.promise },
    experimentAPI: {
      ready() {
        experimentReadyCalls++;
        order.push('experimentAPI.ready.called');
        return experimentReady.promise;
      },
    },
    order,
  });

  const page1Promise = registry.newPage({ browserContextId: 'default' });

  // Still blocked on FirstStartup.IN_PROGRESS before openWindow.
  await new Promise(r => setTimeout(r, 30));
  assert.deepEqual(order, [], 'openWindow must wait while FirstStartup is IN_PROGRESS');

  order.push('firstStartup.done');
  firstStartup.state = firstStartup.SUCCESS;

  // Wait until windowReady has run; ExperimentAPI.ready must NOT be called before SessionStore restores.
  await new Promise(r => setTimeout(r, 50));
  assert.deepEqual(order, ['firstStartup.done', 'openWindow', 'windowReady']);
  assert.equal(experimentReadyCalls, 0);

  order.push('sessionStore.restored');
  sessionRestored.resolve();
  await new Promise(r => setTimeout(r, 20));
  assert.deepEqual(order, ['firstStartup.done', 'openWindow', 'windowReady', 'sessionStore.restored', 'experimentAPI.ready.called']);

  order.push('experimentAPI.ready.resolved');
  experimentReady.resolve();
  const targetId1 = await page1Promise;
  assert.equal(targetId1, 'page-target-1');
  assert.deepEqual(order, [
    'firstStartup.done',
    'openWindow',
    'windowReady',
    'sessionStore.restored',
    'experimentAPI.ready.called',
    'experimentAPI.ready.resolved',
    'browser.focus',
  ]);

  // Second page must NOT re-await FirstStartup, SessionStore, or ExperimentAPI.
  const importsBeforeSecond = imported.length;
  order.length = 0;
  const targetId2 = await registry.newPage({ browserContextId: 'default' });
  assert.equal(targetId2, 'page-target-1');
  assert.deepEqual(order, ['openWindow', 'windowReady', 'browser.focus']);
  assert.equal(experimentReadyCalls, 1);
  assert.equal(imported.length, importsBeforeSecond);
});

test('first newPage never hangs when SessionStore or ExperimentAPI reject or hang, and skips unloaded FirstStartup', async () => {
  const order = [];
  const never = new Promise(() => {});
  const { registry, imported } = buildTargetRegistryEnv({
    firstStartupLoaded: false,
    firstStartup: { IN_PROGRESS: 1, state: 1 },
    sessionStore: { promiseAllWindowsRestored: Promise.reject(new Error('teardown')) },
    experimentAPI: { ready: () => never },
    timeoutMsOverride: 20,
    order,
  });

  const targetId = await registry.newPage({ browserContextId: 'default' });
  assert.equal(targetId, 'page-target-1');
  assert.ok(!imported.includes('resource://gre/modules/FirstStartup.sys.mjs'),
      'unloaded FirstStartup must not be imported');
  assert.deepEqual(order, ['openWindow', 'windowReady', 'browser.focus']);
});

test('first newPage closes chrome-injected startup tabs while preserving the initial tab', async () => {
  const order = [];
  const removed = [];
  let windowClosed = false;

  const makeTab = (url, userContextId = 0) => {
    const browser = {
      currentURI: url === null ? null : { spec: url },
      focus() { order.push('focus:' + url); },
    };
    return { userContextId, linkedBrowser: browser };
  };

  const initialTab = makeTab('about:blank', 2);
  const restoredTab = makeTab('https://restored.example/session', 0);
  const captiveTab = makeTab('https://captive.example/login', 0);
  const tabs = [initialTab];

  const gBrowser = {
    tabs,
    selectedTab: initialTab,
    get browsers() {
      return tabs.map(t => t.linkedBrowser);
    },
    removeTab(tab, opts) {
      removed.push({ url: tab.linkedBrowser.currentURI?.spec, opts: { ...opts } });
      const idx = tabs.indexOf(tab);
      if (idx !== -1)
        tabs.splice(idx, 1);
    },
  };

  const sessionRestored = deferred();
  const { registry } = buildTargetRegistryEnv({
    userContextId: 2,
    sessionStore: {
      promiseAllWindowsRestored: sessionRestored.promise,
    },
    experimentAPI: {
      ready: () => Promise.resolve().then(() => {
        tabs.push(captiveTab);
        gBrowser.selectedTab = captiveTab;
      }),
    },
    order,
    openWindow(registryInstance) {
      registryInstance._browserToTarget.set(initialTab.linkedBrowser, { id: () => 'initial-target' });
      registryInstance._browserToTarget.set(restoredTab.linkedBrowser, { id: () => 'restored-target' });
      registryInstance._browserToTarget.set(captiveTab.linkedBrowser, { id: () => 'captive-target' });
      return {
        document: { readyState: 'complete' },
        delayedStartupPromise: Promise.resolve().then(() => order.push('windowReady')),
        gBrowser,
        close() { windowClosed = true; },
      };
    },
  });

  const pending = registry.newPage({ browserContextId: 'ctx-2' });
  await new Promise(r => setTimeout(r, 20));

  tabs.unshift(restoredTab);
  gBrowser.selectedTab = restoredTab;
  sessionRestored.resolve();

  const targetId = await pending;
  assert.equal(targetId, 'initial-target');
  assert.equal(windowClosed, false, 'window must stay open after cleaning up extra tabs');
  assert.equal(tabs.length, 1);
  assert.strictEqual(tabs[0], initialTab);
  assert.strictEqual(gBrowser.selectedTab, initialTab);
  assert.deepEqual(removed, [
    { url: 'https://restored.example/session', opts: { animate: false, skipPermitUnload: true } },
    { url: 'https://captive.example/login', opts: { animate: false, skipPermitUnload: true } },
  ]);
  assert.deepEqual(order, ['openWindow', 'windowReady', 'focus:about:blank']);
});

test('first newPage picks matching userContextId about:blank tab even if extra tabs existed before windowReady', async () => {
  let windowClosed = false;
  const strayBlank = { userContextId: 0, linkedBrowser: { currentURI: { spec: 'about:blank' }, focus() {} } };
  const upgradeTab = { userContextId: 0, linkedBrowser: { currentURI: { spec: 'https://www.mozilla.org/whatsnew' }, focus() {} } };
  const initialTab = { userContextId: 3, linkedBrowser: { currentURI: { spec: 'about:blank' }, focus() {} } };
  const tabs = [strayBlank, upgradeTab, initialTab];
  const gBrowser = {
    tabs,
    selectedTab: upgradeTab,
    get browsers() { return tabs.map(t => t.linkedBrowser); },
    removeTab(tab) {
      const idx = tabs.indexOf(tab);
      if (idx !== -1)
        tabs.splice(idx, 1);
    },
  };
  const { registry } = buildTargetRegistryEnv({
    userContextId: 3,
    openWindow(registryInstance) {
      registryInstance._browserToTarget.set(initialTab.linkedBrowser, { id: () => 'ctx3-target' });
      return {
        document: { readyState: 'complete' },
        delayedStartupPromise: Promise.resolve(),
        gBrowser,
        close() { windowClosed = true; },
      };
    },
  });

  const targetId = await registry.newPage({ browserContextId: 'ctx-3' });
  assert.equal(targetId, 'ctx3-target');
  assert.equal(windowClosed, false);
  assert.deepEqual(tabs, [initialTab]);
  assert.strictEqual(gBrowser.selectedTab, initialTab);
});

test('newPage logs tab URLs and closes the leaked window when tab count mismatch is unrecoverable', async () => {
  let windowClosed = false;
  const tab1 = { userContextId: 0, linkedBrowser: { currentURI: { spec: 'about:blank' }, focus() {} } };
  const tab2 = { userContextId: 0, linkedBrowser: { currentURI: { spec: 'https://stuck.example/1' }, focus() {} } };
  const tab3 = { userContextId: 0, linkedBrowser: { currentURI: null, focus() {} } };
  const tabs = [tab1, tab2, tab3];
  const gBrowser = {
    tabs,
    selectedTab: tab1,
    get browsers() { return tabs.map(t => t.linkedBrowser); },
    removeTab() { throw new Error('cannot close locked tab'); },
  };
  const { registry } = buildTargetRegistryEnv({
    openWindow() {
      return {
        document: { readyState: 'complete' },
        delayedStartupPromise: Promise.resolve(),
        gBrowser,
        close() { windowClosed = true; },
      };
    },
  });

  await assert.rejects(
    () => registry.newPage({ browserContextId: 'default' }),
    err => {
      assert.equal(
        err.message,
        'Unexpected number of tabs in the new window: 3 [about:blank, https://stuck.example/1, <none>]'
      );
      return true;
    }
  );
  assert.equal(windowClosed, true, 'leaked window must be closed before throwing');
});
