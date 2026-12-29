// Track 2 / Slice S7 unit tests:
// - MouseEvent.mozPressure === 0 (preserving PointerEvent.pressure via PointerEventHandler)
// - Host sensor suppression hooks
// - Page.bringToFront draws (layers active + MozLayerTreeReady + forceRepaint rAF)
// - NetworkObserver responseHead original headers + fulfilled repeated headers
// - PageHandler._awaitBounded / _awaitInputHandled resolves 'closed' immediately on dispose / TabClose
// - PageAgent insideViewports / _scrollIntoViewIfNeeded across clipping ancestors & shadow hosts
// - Page.getContentQuads optional box ('border' default / 'padding' override)
//
// Run: node --test juggler/tests/s7_wave_a_and_input_upgrades.test.mjs

import { test } from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';
import { settle } from './_turns.mjs';

const JUGGLER = path.join(path.dirname(fileURLToPath(import.meta.url)), '..');
const TREE = path.join(JUGGLER, '..');
const readJuggler = rel => fs.readFileSync(path.join(JUGGLER, rel), 'utf8');
const readTree = rel => fs.readFileSync(path.join(TREE, rel), 'utf8');
const strip = text => text.replace(/\/\*[\s\S]*?\*\//g, '').replace(/\/\/[^\n]*/g, '');

function methodText(source, header) {
  const at = source.indexOf(header);
  assert.ok(at >= 0, header + ' must exist');
  const open = source.indexOf('{', source.indexOf(')', at));
  let depth = 0;
  for (let i = open; i < source.length; i++) {
    if (source[i] === '{') depth++;
    else if (source[i] === '}' && --depth === 0)
      return source.slice(at, i + 1);
  }
  throw new Error('unbalanced ' + header);
}

function loadModule(rel, scope, names) {
  const source = readJuggler(rel).replace(/^export /gm, '');
  vm.createContext(scope);
  vm.runInContext(source + `\n;globalThis.__out = { ${names.join(', ')} };`, scope);
  return scope.__out;
}

const handlerSource = readJuggler('protocol/PageHandler.js');
const agentSource = readJuggler('content/PageAgent.js');
const protocolSource = readJuggler('protocol/Protocol.js');
const networkSource = readJuggler('NetworkObserver.js');

// ---- Item 2: MouseEvent.mozPressure === 0 ----------------------------------------------------------------------------

test('all mouse dispatch sites pass pressure 0.0 and StealthJugglerInput keeps mPressure.Construct(aPressure)', () => {
  const dispatchBody = strip(methodText(handlerSource, 'async _dispatchMouseEvent('));
  assert.doesNotMatch(dispatchBody, /buttons\s*\?\s*0\.5/, 'no mouse dispatch passes 0.5 pressure');
  const calls = [...dispatchBody.matchAll(/this\._sendMouseEvent\(([\s\S]*?)\);/g)];
  assert.equal(calls.length, 3, 'three mouse dispatch sites');
  for (const [, argsText] of calls) {
    const args = argsText.split(',').map(s => s.trim());
    // Signature: (win, type, x, y, button, clickCount, modifiers, ignoreRootScrollFrame, pressure, ...)
    assert.equal(args[8], '0.0', 'pressure argument must be 0.0');
  }
  assert.match(strip(readTree('dom/base/StealthJugglerInput.h')), /mouseEventData\.mPressure\.Construct\(aPressure\);/);
});

test('humanized Bezier mousemove uses per-step latency so intermediate and final timestamps advance monotonically', async () => {
  const { StrokeBirth } = loadModule('StrokeBirth.js', {}, ['StrokeBirth']);
  const dispatchSource = methodText(handlerSource, 'async _dispatchMouseEvent(');

  let now = 1000;
  const fakeSetTimeout = (fn, ms) => {
    now += ms;
    queueMicrotask(fn);
  };
  let humanizeEnabled = true;
  const fakeHumanize = {
    enabled: () => humanizeEnabled,
    trajectory: (fx, fy, tx, ty) => [
      [fx, fy],
      [25, 20],
      [50, 45],
      [75, 80],
      [tx, ty],
    ],
    maxTimeS: () => 1.5,
    stepMs: () => 20,
    _gauss: mu => mu,
  };

  const makeHandler = new Function('_stealthfoxHumanize', 'setTimeout',
      'return {\n' + dispatchSource + '\n};');
  const handler = makeHandler(fakeHumanize, fakeSetTimeout);

  const sent = [];
  let nextEventId = 1;
  handler._pageTarget = {
    _window: { windowUtils: { DEFAULT_MOUSE_POINTER_ID: 0 } },
    activateAndRun: async fn => { await fn(); },
  };
  handler._pagePixels = async () => ({
    contains: () => true,
    inWindow: (x, y) => ({ x, y }),
  });
  handler._adoptDragSessionIfStarted = async () => {};
  handler._isDragging = false;
  handler._dragStarted = () => false;
  handler._sendMouseEvent = (_win, type, x, y, _btn, _cc, _mod, _ign, _press, _src, _domS, _widS, _btns, _pid, lat) => {
    sent.push({ type, x, y, now, latency: lat, birth: now - lat });
    return nextEventId++;
  };
  handler._awaitInputHandled = async () => null;

  const gate = new StrokeBirth({ now: () => now, sleep: () => Promise.resolve() });
  // Simulate a 40ms dispatch stall between enter() and activateAndRun().
  const ticket = gate.enter({ latency: 12 });
  now += 40;

  await handler._dispatchMouseEvent(
      { type: 'mousemove', x: 100, y: 100, button: 0, clickCount: 0, modifiers: 0, buttons: 0, latency: 12 },
      null,
      ticket);

  assert.equal(sent.length, 4, '3 intermediate waypoints + 1 final endpoint');
  for (const ev of sent) {
    assert.equal(ev.latency, 12, 'each humanized step declares per-step latency, not growing frozen ticket.latency()');
  }
  for (let i = 1; i < sent.length; i++) {
    assert.ok(sent[i].birth - sent[i - 1].birth >= 16,
        `step ${i} birth must advance monotonically by >= 16 ms (got ${sent[i].birth - sent[i - 1].birth})`);
  }

  // Control: when humanization is disabled, mousemove still uses ticket.latency().
  sent.length = 0;
  humanizeEnabled = false;
  const plainTicket = gate.enter({ latency: 12 });
  now += 35;
  await handler._dispatchMouseEvent(
      { type: 'mousemove', x: 200, y: 200, button: 0, clickCount: 0, modifiers: 0, buttons: 0, latency: 12 },
      null,
      plainTicket);
  assert.equal(sent.length, 1);
  assert.equal(sent[0].latency, 47, 'non-humanized mousemove preserves ticket.latency() stall compensation');
});

// ---- Item 5: Host sensor suppression ---------------------------------------------------------------------------------

test('host sensor suppression is pref-gated in StealthPrefList.yaml and hooked in nsDeviceSensors.cpp', () => {
  const yaml = readTree('modules/libpref/init/StealthPrefList.yaml');
  assert.match(yaml, /- name: zoom\.stealth\.sensors\.suppress_host\n  type: RelaxedAtomicBool\n  value: false\n  mirror: always/);
  const hdr = strip(readTree('dom/system/StealthDeviceSensors.h'));
  assert.match(hdr, /StaticPrefs::zoom_stealth_sensors_suppress_host\(\)/);
  const cpp = readTree('dom/system/nsDeviceSensors.cpp');
  assert.match(cpp, /#include "StealthDeviceSensors\.h"\s+\/\/ STEALTH-HOOK\(fingerprint\/sensors\)/);
  assert.match(cpp, /!StealthSuppressHostSensors\(\).*STEALTH-HOOK\(fingerprint\/sensors\)/);
  assert.match(cpp, /if \(StealthSuppressHostSensors\(\)\).*STEALTH-HOOK\(fingerprint\/sensors\)/);
});

// ---- Item 6: Page.bringToFront draws ---------------------------------------------------------------------------------

test('Page.bringToFront activates layers, awaits MozLayerTreeReady when needed, and runs forceRepaint', async () => {
  const timers = new Set();
  const fakeSetTimeout = (fn, ms) => { const t = {fn, ms}; timers.add(t); return t; };
  const fakeClearTimeout = t => timers.delete(t);
  const bringSource = methodText(handlerSource, "async ['Page.bringToFront'](");
  const boundedSource = methodText(handlerSource, 'async _awaitBounded(');
  const helper = { on: () => ({}), removeListeners() {} };
  const PageTarget = { Events: { DialogOpened: 'DialogOpened' } };
  const make = new Function('setTimeout', 'clearTimeout', 'helper', 'PageTarget',
      'return {\n' + bringSource + ',\n' + boundedSource + '\n};');
  const h = make(fakeSetTimeout, fakeClearTimeout, helper, PageTarget);

  const listeners = new Map();
  const actions = [];
  const browser = {
    hasLayers: false,
    docShellIsActive: false,
    renderLayers: false,
    preserveLayers(v) { actions.push(['preserveLayers', v]); },
    addEventListener(type, fn) { (listeners.get(type) || listeners.set(type, new Set()).get(type)).add(fn); },
    removeEventListener(type, fn) { listeners.get(type)?.delete(fn); },
  };
  let resolveRepaint;
  const sent = [];
  h._disposed = false;
  h._disposedPromise = new Promise(() => {});
  h._pageTarget = {
    _disposed: false,
    dialogs: () => [],
    linkedBrowser: () => browser,
    activateAndRun: async fn => { actions.push(['activate']); await fn(); },
  };
  h._contentPage = {
    send: (method, params) => {
      sent.push([method, params]);
      return new Promise(r => { resolveRepaint = r; });
    },
  };

  let done = false;
  const p = h['Page.bringToFront']({}).then(() => { done = true; });
  await settle();
  assert.deepEqual(actions, [['activate'], ['preserveLayers', false]]);
  assert.equal(browser.docShellIsActive, true);
  assert.equal(browser.renderLayers, true);
  assert.equal(listeners.get('MozLayerTreeReady')?.size, 1, 'waits for MozLayerTreeReady');
  assert.equal(sent.length, 0, 'forceRepaint waits until layers are ready');
  assert.equal(done, false);

  // Fire MozLayerTreeReady -> triggers forceRepaint.
  browser.hasLayers = true;
  for (const fn of [...listeners.get('MozLayerTreeReady')]) fn();
  await settle();
  assert.equal(listeners.get('MozLayerTreeReady')?.size, 0, 'listener cleaned up');
  assert.deepEqual(sent, [['forceRepaint', {}]]);
  assert.equal(done, false, 'waits for forceRepaint');

  resolveRepaint();
  await p;
  assert.equal(done, true);
  assert.equal(timers.size, 0, 'all timers cleared');
});

test('PageAgent._forceRepaint waits for a requestAnimationFrame paint round-trip', async () => {
  const rafs = [];
  const win = { closed: false, requestAnimationFrame: cb => { rafs.push(cb); } };
  const forceSource = methodText(agentSource, 'async _forceRepaint(');
  const obj = new Function('return {\n' + forceSource + '\n};')();
  obj._frameTree = { mainFrame: () => ({ domWindow: () => win }) };

  let done = false;
  const p = obj._forceRepaint().then(() => { done = true; });
  await settle();
  assert.equal(rafs.length, 1);
  assert.equal(done, false);
  rafs.shift()();
  await settle();
  assert.equal(rafs.length, 1, 'second rAF ensures tick 1 paint was flushed');
  assert.equal(done, false);
  rafs.shift()();
  await p;
  assert.equal(done, true);
});

// ---- Item 7A: NetworkObserver responseHead & fulfilled repeated headers ----------------------------------------------

test('responseHead preserves repeated non-cookie headers via visitOriginalResponseHeaders and falls back cleanly', () => {
  const fnText = methodText(networkSource, 'function responseHead(');
  const responseHead = new Function('return ' + fnText)();

  // 1. Original response headers available: repeated Link/Vary/X-Custom kept line-by-line.
  const chOriginal = {
    responseStatus: 200,
    responseStatusText: 'OK',
    visitOriginalResponseHeaders(visitor) {
      visitor.visitHeader('Link', '<a>; rel=preload');
      visitor.visitHeader('Link', '<b>; rel=preload');
      visitor.visitHeader('Vary', 'Accept-Encoding');
      visitor.visitHeader('Vary', 'Origin');
      visitor.visitHeader('X-Custom', 'one');
      visitor.visitHeader('X-Custom', 'two');
    },
    visitResponseHeaders() { throw new Error('should not fall back'); },
  };
  assert.deepEqual(responseHead(chOriginal).headers, [
    { name: 'Link', value: '<a>; rel=preload' },
    { name: 'Link', value: '<b>; rel=preload' },
    { name: 'Vary', value: 'Accept-Encoding' },
    { name: 'Vary', value: 'Origin' },
    { name: 'X-Custom', value: 'one' },
    { name: 'X-Custom', value: 'two' },
  ]);

  // 2. visitOriginalResponseHeaders throws NS_ERROR_NOT_AVAILABLE -> falls back to visitResponseHeaders.
  const chThrow = {
    responseStatus: 200,
    responseStatusText: 'OK',
    visitOriginalResponseHeaders(visitor) {
      visitor.visitHeader('Partial', 'discard-me');
      throw new Error('NS_ERROR_NOT_AVAILABLE');
    },
    visitResponseHeaders(visitor) {
      visitor.visitHeader('Content-Type', 'text/plain');
    },
  };
  assert.deepEqual(responseHead(chThrow).headers, [{ name: 'Content-Type', value: 'text/plain' }]);

  // 3. visitOriginalResponseHeaders visits 0 headers -> falls back to visitResponseHeaders.
  const chEmpty = {
    responseStatus: 200,
    responseStatusText: 'OK',
    visitOriginalResponseHeaders() {},
    visitResponseHeaders(visitor) {
      visitor.visitHeader('X-Fallback', 'yes');
    },
  };
  assert.deepEqual(responseHead(chEmpty).headers, [{ name: 'X-Fallback', value: 'yes' }]);

  // 4. Fulfilled headers override channel headers line-by-line.
  const fulfilled = [
    { name: 'X-Custom', value: 'alpha' },
    { name: 'X-Custom', value: 'beta' },
    { name: 'Link', value: '<c>; rel=next' },
  ];
  assert.deepEqual(responseHead(chEmpty, 0, '', fulfilled).headers, fulfilled);
});

test('NetworkRequest.fulfill records _fulfilledHeaders and passes them to responseHead', () => {
  const fulfillBody = strip(methodText(networkSource, '  fulfill(status, statusText, headers, base64body) {'));
  assert.match(fulfillBody, /this\._fulfilledHeaders = headers\.map\(/);
  assert.match(strip(networkSource), /responseHead\(this\.httpChannel, opt_statusCode, opt_statusText, this\._fulfilledHeaders\)/);
});

// ---- Item 7B: _awaitBounded / _awaitInputHandled resolves 'closed' on dispose / TabClose -----------------------------

test('_awaitBounded resolves "closed" immediately on dispose and _awaitInputHandled treats it like "dialog"', async () => {
  const timers = new Set();
  const fakeSetTimeout = (fn, ms) => { const t = {fn, ms}; timers.add(t); return t; };
  const fakeClearTimeout = t => timers.delete(t);
  const listeners = [];
  const helper = {
    on: (target, event, fn) => { const l = {event, fn}; listeners.push(l); return l; },
    removeListeners: offs => { for (const l of offs) listeners.splice(listeners.indexOf(l), 1); },
  };
  const PageTarget = { Events: { DialogOpened: 'DialogOpened' } };
  const boundedText = methodText(handlerSource, 'async _awaitBounded(');
  const handledText = methodText(handlerSource, 'async _awaitInputHandled(');
  const make = new Function('helper', 'PageTarget', 'setTimeout', 'clearTimeout',
      'return {\n' + boundedText + ',\n' + handledText + '\n};');
  const h = make(helper, PageTarget, fakeSetTimeout, fakeClearTimeout);

  let resolveDisposed;
  let tookArmed = null;
  h._disposed = false;
  h._disposedPromise = new Promise(r => { resolveDisposed = r; });
  h._pageTarget = { _disposed: false, dialogs: () => [] };
  h._handledByTheBrowserWindow = () => false;
  h._whenInputHit = () => new Promise(() => {}); // would hang forever if not closed!
  h._landingVerdict = () => { throw new Error('must not read verdict on closed page'); };
  h._contentChannel = {
    armedEntry: () => ({ rootId: 1, rootToken: 1 }),
    takeArmed: token => { tookArmed = token; },
  };

  const waiting = h._awaitInputHandled(42, 'mouseup', 99);
  await settle();
  assert.equal(timers.size, 1, '5s timer armed while waiting');
  // Simulate window.close() -> TabClose / dispose()
  resolveDisposed('closed');
  assert.equal(await waiting, null, 'closed page resolves null like dialog without 5s hang');
  assert.equal(timers.size, 0, '5s timer cleared');
  assert.equal(listeners.length, 0, 'dialog listener removed');
  assert.equal(tookArmed, 99, 'armed landing cleaned up');

  // Already disposed resolves immediately with no timer armed.
  h._disposed = true;
  assert.equal(await h._awaitBounded(new Promise(() => {}), 'click'), 'closed');
  assert.equal(timers.size, 0);
});

// ---- Item 7C: insideViewports / _scrollIntoViewIfNeeded across clipping ancestors & shadow hosts ---------------------

test('insideViewports detects clipping scrollable ancestors including across shadow hosts and slots', () => {
  const start = agentSource.indexOf('function nodeBox(');
  assert.ok(start >= 0);
  const helpersSource = agentSource.slice(start);
  const scope = {};
  vm.createContext(scope);
  vm.runInContext(helpersSource + '\n;globalThis.__h = { insideViewports, insideClipAncestors, parentAcrossShadow };', scope);
  const { insideViewports } = scope.__h;

  const doc = {};
  const html = { ownerDocument: doc, parentElement: null, getRootNode: () => doc };
  const body = { ownerDocument: doc, parentElement: html, getRootNode: () => doc };
  doc.documentElement = html;
  doc.scrollingElement = html;

  const styles = new Map();
  const win = {
    innerWidth: 1000,
    innerHeight: 800,
    document: doc,
    getComputedStyle: el => styles.get(el) || { overflowX: 'visible', overflowY: 'visible', display: 'block' },
  };
  win.top = win;

  // 1. Clipped vertically by an overflow:auto container inside the viewport.
  const scroller = {
    ownerDocument: doc,
    parentElement: body,
    getRootNode: () => doc,
    clientLeft: 0,
    clientTop: 0,
    clientWidth: 200,
    clientHeight: 100,
    getBoundingClientRect: () => ({ left: 50, top: 50, right: 250, bottom: 150, width: 200, height: 100 }),
  };
  styles.set(scroller, { overflowX: 'visible', overflowY: 'auto', display: 'block' });
  const item = { ownerDocument: doc, parentElement: scroller, getRootNode: () => doc };

  // Inside both viewport (0..800) AND scroller (50..150) -> true
  assert.equal(insideViewports({ left: 60, top: 60, right: 120, bottom: 100 }, win, item), true);
  // Inside viewport (0..800) but below scroller bottom (150) -> false!
  assert.equal(insideViewports({ left: 60, top: 180, right: 120, bottom: 220 }, win, item), false);

  // 2. Shadow DOM: element inside shadowRoot whose host is inside an overflow:hidden ancestor.
  const host = { ownerDocument: doc, parentElement: scroller, getRootNode: () => doc };
  const shadowRoot = { host };
  const shadowChild = { ownerDocument: doc, parentElement: null, getRootNode: () => shadowRoot };
  styles.set(scroller, { overflowX: 'hidden', overflowY: 'hidden', display: 'block' });
  assert.equal(insideViewports({ left: 60, top: 180, right: 120, bottom: 220 }, win, shadowChild), false);
  assert.equal(insideViewports({ left: 60, top: 60, right: 120, bottom: 100 }, win, shadowChild), true);

  // 3. Slotted element clipped by a shadow-DOM overflow:clip container wrapping <slot>.
  const shadowClip = {
    ownerDocument: doc,
    parentElement: null,
    getRootNode: () => shadowRoot,
    clientLeft: 0,
    clientTop: 0,
    clientWidth: 80,
    clientHeight: 80,
    getBoundingClientRect: () => ({ left: 50, top: 50, right: 130, bottom: 130, width: 80, height: 80 }),
  };
  styles.set(shadowClip, { overflowX: 'clip', overflowY: 'clip', display: 'block' });
  const slot = { ownerDocument: doc, parentElement: shadowClip, getRootNode: () => shadowRoot };
  const slotted = { ownerDocument: doc, parentElement: host, assignedSlot: slot, getRootNode: () => doc };
  assert.equal(insideViewports({ left: 140, top: 60, right: 180, bottom: 90 }, win, slotted), false);
  assert.equal(insideViewports({ left: 60, top: 60, right: 120, bottom: 100 }, win, slotted), true);

  // 4. <body style="overflow-x: hidden; overflow-y: visible"> does not clip vertically.
  styles.set(body, { overflowX: 'hidden', overflowY: 'visible', display: 'block' });
  body.clientLeft = 0; body.clientTop = 0; body.clientWidth = 1000; body.clientHeight = 50;
  body.getBoundingClientRect = () => ({ left: 0, top: 0, right: 1000, bottom: 50, width: 1000, height: 50 });
  const direct = { ownerDocument: doc, parentElement: body, getRootNode: () => doc };
  assert.equal(insideViewports({ left: 10, top: 200, right: 100, bottom: 250 }, win, direct), true);
});

test('_scrollIntoViewIfNeeded scrolls when clipped by an overflow ancestor and skips when fully visible', async () => {
  const start = agentSource.indexOf('function nodeBox(');
  const helpersSource = agentSource.slice(start);
  const scrollSource = methodText(agentSource, 'async _scrollIntoViewIfNeeded(');
  const scope = {};
  vm.createContext(scope);
  vm.runInContext(helpersSource + '\n;globalThis.__agent = {\n' + scrollSource + '\n};', scope);
  const agent = scope.__agent;

  const doc = {};
  const html = { ownerDocument: doc, parentElement: null, getRootNode: () => doc };
  doc.documentElement = html;
  doc.scrollingElement = html;
  const styles = new Map();
  const win = {
    innerWidth: 1000,
    innerHeight: 800,
    document: doc,
    getComputedStyle: el => styles.get(el) || { overflowX: 'visible', overflowY: 'visible', display: 'block' },
    scrollBy() {},
  };
  win.top = win;
  doc.defaultView = win;

  const scroller = {
    ownerDocument: doc,
    parentElement: html,
    getRootNode: () => doc,
    clientLeft: 0,
    clientTop: 0,
    clientWidth: 200,
    clientHeight: 100,
    getBoundingClientRect: () => ({ left: 50, top: 50, right: 250, bottom: 150, width: 200, height: 100 }),
  };
  styles.set(scroller, { overflowX: 'visible', overflowY: 'auto', display: 'block' });

  const scrolled = [];
  let box = { left: 60, top: 200, right: 120, bottom: 240 };
  const el = {
    nodeType: 1,
    isConnected: true,
    ownerDocument: doc,
    parentElement: scroller,
    getRootNode: () => doc,
    getClientRects: () => [box],
    getBoundingClientRect: () => box,
    scrollIntoView: opts => scrolled.push(opts),
  };
  agent._frameTree = { frame: () => ({ unsafeObject: () => el }) };

  // Clipped by scroller (200..240 outside 50..150) -> scrolls into view.
  await agent._scrollIntoViewIfNeeded({ objectId: 'o', frameId: 'f' });
  assert.equal(scrolled.length, 1);
  assert.deepEqual(JSON.parse(JSON.stringify(scrolled[0])), { block: 'center', inline: 'center', behavior: 'instant' });

  // Now visible inside scroller (60..100 inside 50..150) -> does NOT scroll.
  box = { left: 60, top: 60, right: 120, bottom: 100 };
  await agent._scrollIntoViewIfNeeded({ objectId: 'o', frameId: 'f' });
  assert.equal(scrolled.length, 1);
});

// ---- Item 7D: Page.getContentQuads optional box ----------------------------------------------------------------------

test('Page.getContentQuads declares optional box, forwards it, and defaults to border', async () => {
  const at = protocolSource.indexOf("'getContentQuads': {");
  assert.ok(at >= 0);
  assert.match(protocolSource.slice(at, at + 300), /box: t\.Optional\(t\.String\)/);

  const quad = { p1: { x: 1, y: 2 }, p2: { x: 3, y: 2 }, p3: { x: 3, y: 4 }, p4: { x: 1, y: 4 } };
  const receivedOpts = [];
  const doc = {};
  const node = { getBoxQuads: opts => { receivedOpts.push(opts); return [quad]; } };
  const frameQuadsSource = methodText(agentSource, '_getFrameQuads(');
  const agent = new Function('return {\n' + frameQuadsSource + '\n};')();
  agent._frameTree = {
    frame: () => ({ unsafeObject: () => node }),
    mainFrame: () => ({ id: () => 'mainframe-1', domWindow: () => ({ document: doc, innerWidth: 800, innerHeight: 600 }) }),
  };

  agent._getFrameQuads({ objectId: 'o', frameId: 'f' });
  agent._getFrameQuads({ objectId: 'o', frameId: 'f', box: 'padding' });
  assert.deepEqual(receivedOpts, [
    { box: 'border', relativeTo: doc },
    { box: 'padding', relativeTo: doc },
  ]);

  const sent = [];
  const getQuadsSource = methodText(handlerSource, "async ['Page.getContentQuads'](");
  const ph = new Function('return {\n' + getQuadsSource + '\n};')();
  ph._contentChannel = { mainRootId: () => 1 };
  ph._rootIdOf = () => 1;
  ph._contentPage = {
    send: async (method, params) => {
      sent.push([method, params]);
      return { quads: [quad], rootFrameId: 'mainframe-1', viewport: { width: 800, height: 600 } };
    },
  };
  await ph['Page.getContentQuads']({ frameId: 'f', objectId: 'o' });
  await ph['Page.getContentQuads']({ frameId: 'f', objectId: 'o', box: 'padding' });
  assert.deepEqual(sent, [
    ['getFrameQuads', { frameId: 'f', objectId: 'o' }],
    ['getFrameQuads', { frameId: 'f', objectId: 'o', box: 'padding' }],
  ]);
});
