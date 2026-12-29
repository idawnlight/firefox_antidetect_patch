// [B322] Juggler 'caller' and 'isolated'/'utility' sandboxes sync JS::Realm
// timezone and locale overrides when BrowsingContext.{timezoneOverride,languageOverride}
// or session prefs change, with zero steady-state overhead when unchanged,
// zero properties added to the sandbox global, and immediate observer sync for
// already-running callbacks.
//
// Run: node --test juggler/tests/sandbox_realm_override_sync.test.mjs

import { test } from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';

const JUGGLER = path.join(path.dirname(fileURLToPath(import.meta.url)), '..');
const readJuggler = rel => fs.readFileSync(path.join(JUGGLER, rel), 'utf8');

function makeHarness({ initialPrefs = {} } = {}) {
  const prefStore = new Map(Object.entries(initialPrefs));
  const observers = new Map();
  const cuCalls = [];

  const scope = {
    Debugger: class {
      addDebuggee(g) { return g; }
      removeDebuggee() {}
      removeAllDebuggees() {}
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
      prefs: {
        getBoolPref: () => false,
        getStringPref: (name, fallback = '') => prefStore.has(name) ? String(prefStore.get(name)) : fallback,
      },
      console: { registerListener() {}, unregisterListener() {} },
      obs: {
        addObserver(obs, topic) {
          if (!observers.has(topic))
            observers.set(topic, new Set());
          observers.get(topic).add(obs);
        },
        removeObserver(obs, topic) {
          observers.get(topic)?.delete(obs);
        },
      },
    },
    Cu: {
      isRemoteProxy: () => false,
      isDeadWrapper: () => false,
      setSandboxTimezoneOverride(sb, tz) {
        cuCalls.push(['tz', sb._label, tz]);
      },
      setSandboxLocaleOverride(sb, loc) {
        cuCalls.push(['loc', sb._label, loc]);
      },
    },
    setConsoleEventHandler: () => {},
    dump: () => {},
  };
  scope.Debugger.Object = class {};
  vm.createContext(scope);
  vm.runInContext(readJuggler('content/Runtime.js'), scope);

  function notify(topic, data) {
    for (const obs of [...(observers.get(topic) || [])])
      obs(null, topic, data);
  }

  return { scope, prefStore, observers, cuCalls, notify };
}

function makeGlobal(label, trace) {
  const fnObj = {
    callable: true,
    apply() {
      trace.push(['apply', label]);
      return { return: 'ok' };
    },
  };
  return {
    _label: label,
    executeInGlobal(code) {
      trace.push(['exec', label, code]);
      return { return: code.startsWith('(') ? fnObj : 'ok' };
    },
  };
}

test('caller and utility sandboxes sync timezone & locale on change, no-op in steady state, never pollute sandbox global', async () => {
  const { scope, prefStore, cuCalls } = makeHarness({
    initialPrefs: {
      'juggler.timezone.override': 'America/New_York',
      'juggler.locale.override': 'en-US, en',
    },
  });
  const trace = [];
  const runtime = new scope.Runtime(false);

  const top = {
    id: 101,
    timezoneOverride: 'America/New_York',
    languageOverride: 'en-US, en',
  };
  const domWindow = {
    _label: 'main',
    browsingContext: { top },
    executeInGlobal(code) {
      trace.push(['exec', 'main', code]);
      return { return: 'ok' };
    },
  };

  const callerGlobal = makeGlobal('caller', trace);
  const utilityGlobal = makeGlobal('utility', trace);
  const callerKeysBefore = Object.keys(callerGlobal).slice();

  const mainCtx = runtime.createExecutionContext(domWindow, domWindow, { frameId: 'f1', name: '' });
  const callerCtx = runtime.createExecutionContext(domWindow, callerGlobal, { frameId: 'f1', name: '__caller__' });
  const utilityCtx = runtime.createExecutionContext(domWindow, utilityGlobal, { frameId: 'f1', name: '__utility__' });

  // Creation matches initial declared overrides: zero Cu calls.
  assert.deepEqual(cuCalls, []);

  // Steady-state evaluations: zero Cu calls (single string compare fast path).
  await mainCtx.evaluateScript('1');
  await callerCtx.evaluateFunction('() => 1', []);
  await utilityCtx.evaluateScript('1');
  utilityCtx.evaluateScriptSafely('1');
  assert.deepEqual(cuCalls, []);

  // Live persona reload changes timezone and Accept-Language list.
  prefStore.set('juggler.timezone.override', 'Europe/Berlin');
  prefStore.set('juggler.locale.override', 'de-DE, de, en-US, en');
  top.timezoneOverride = 'Europe/Berlin';
  top.languageOverride = 'de-DE, de, en-US, en';

  // Main world never calls Cu.setSandbox*Override.
  await mainCtx.evaluateScript('2');
  assert.deepEqual(cuCalls, []);

  // Caller sandbox syncs BEFORE evaluateFunction compiles/applies the function.
  trace.length = 0;
  const origSetTz = scope.Cu.setSandboxTimezoneOverride;
  scope.Cu.setSandboxTimezoneOverride = (sb, tz) => {
    trace.push(['sync-tz', sb._label, tz]);
    origSetTz(sb, tz);
  };
  await callerCtx.evaluateFunction('() => 2', []);
  assert.deepEqual(cuCalls, [
    ['tz', 'caller', 'Europe/Berlin'],
    ['loc', 'caller', 'de-DE'],
  ]);
  assert.equal(trace[0][0], 'sync-tz');
  assert.equal(trace[1][0], 'exec');

  // Subsequent evaluation with unchanged values is a no-op.
  cuCalls.length = 0;
  await callerCtx.evaluateScript('3');
  assert.deepEqual(cuCalls, []);

  // Utility sandbox also syncs on its next evaluateScript / evaluateScriptSafely.
  utilityCtx.evaluateScriptSafely('4');
  assert.deepEqual(cuCalls, [
    ['tz', 'utility', 'Europe/Berlin'],
    ['loc', 'utility', 'de-DE'],
  ]);

  // Changing only secondary Accept-Language tags with same primary tag does not re-sync locale.
  cuCalls.length = 0;
  top.languageOverride = 'de-DE, en-US';
  await callerCtx.evaluateScript('5');
  assert.deepEqual(cuCalls, []);

  // Zero expando properties added to the sandbox global itself.
  assert.deepEqual(Object.keys(callerGlobal), callerKeysBefore);

  runtime.dispose();
});

test('clearing BrowsingContext override falls back to session pref, and empty pref passes null to reset', async () => {
  const { scope, prefStore, cuCalls } = makeHarness({
    initialPrefs: {
      'juggler.timezone.override': 'Asia/Tokyo',
      'juggler.locale.override': 'ja-JP, ja',
    },
  });
  const runtime = new scope.Runtime(false);
  const top = {
    id: 202,
    timezoneOverride: 'America/New_York',
    languageOverride: 'en-US, en',
  };
  const domWindow = { browsingContext: { top } };
  const callerGlobal = makeGlobal('caller', []);
  const callerCtx = runtime.createExecutionContext(domWindow, callerGlobal, { frameId: 'f1', name: '__caller__' });

  // Clearing BrowsingContext field falls back to session prefs.
  top.timezoneOverride = '';
  top.languageOverride = '';
  await callerCtx.evaluateScript('1');
  assert.deepEqual(cuCalls, [
    ['tz', 'caller', 'Asia/Tokyo'],
    ['loc', 'caller', 'ja-JP'],
  ]);

  // Clearing session prefs too passes null to reset JS::Realm overrides to system defaults.
  cuCalls.length = 0;
  prefStore.set('juggler.timezone.override', '');
  prefStore.set('juggler.locale.override', '');
  await callerCtx.evaluateScript('2');
  assert.deepEqual(cuCalls, [
    ['tz', 'caller', null],
    ['loc', 'caller', null],
  ]);

  // Steady state after reset is a no-op.
  cuCalls.length = 0;
  await callerCtx.evaluateScript('3');
  assert.deepEqual(cuCalls, []);

  runtime.dispose();
});

test('observer notification immediately syncs matching top BrowsingContext sandboxes and unregisters on dispose', () => {
  const { scope, observers, cuCalls, notify } = makeHarness();
  const runtime = new scope.Runtime(false);
  const topic = 'stealth-browsing-context-realm-override-changed';
  assert.equal(observers.get(topic)?.size, 1);

  const topA = { id: 301, timezoneOverride: 'America/New_York', languageOverride: 'en-US' };
  const topB = { id: 302, timezoneOverride: 'America/Chicago', languageOverride: 'en-US' };
  const winA = { browsingContext: { top: topA } };
  const winB = { browsingContext: { top: topB } };

  runtime.createExecutionContext(winA, makeGlobal('caller-A', []), { frameId: 'fa', name: '__caller__' });
  runtime.createExecutionContext(winB, makeGlobal('caller-B', []), { frameId: 'fb', name: '__caller__' });

  // Update topA and topB, notify only topA -> only caller-A syncs.
  topA.timezoneOverride = 'Europe/Berlin';
  topB.timezoneOverride = 'Europe/London';
  notify(topic, '301');
  assert.deepEqual(cuCalls, [
    ['tz', 'caller-A', 'Europe/Berlin'],
  ]);

  // Notify topB -> caller-B syncs.
  cuCalls.length = 0;
  notify(topic, '302');
  assert.deepEqual(cuCalls, [
    ['tz', 'caller-B', 'Europe/London'],
  ]);

  runtime.dispose();
  assert.equal(observers.get(topic)?.size, 0);
});

test('worker Runtime never touches Services.obs or Cu.setSandbox*Override', async () => {
  const { scope, observers, cuCalls } = makeHarness();
  const runtime = new scope.Runtime(true);
  assert.equal(observers.size, 0);
  const workerGlobal = makeGlobal('worker', []);
  const workerCtx = runtime.createExecutionContext(null, workerGlobal, { frameId: '', name: '' });
  await workerCtx.evaluateScript('1');
  assert.deepEqual(cuCalls, []);
  runtime.dispose();
});
