// Unit tests for PageNetwork.dispose() (aborting pending route() requests on
// page close) and streaming disk-backed ResponseStorage (exact size bounds,
// eviction, Windows-safe close-before-remove ordering, disk error resilience,
// and tab/shutdown cleanup).
//
// Run: node --test juggler/tests/response_storage_and_close_abort.test.mjs

import { test } from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';

const ROOT = path.join(path.dirname(fileURLToPath(import.meta.url)), '..');

function load(file, scope, names) {
  const source = fs.readFileSync(path.join(ROOT, file), 'utf8').replace(/^export /gm, '');
  vm.createContext(scope);
  vm.runInContext(source + `\n;globalThis.__names = { ${names.join(', ')} };`, scope);
  return scope.__names;
}

const Cr = {
  NS_BINDING_ABORTED: 0x804b0002,
  NS_ERROR_ABORT: 0x80004004,
  NS_ERROR_FAILURE: 0x80004005,
  NS_ERROR_NET_RESET: 0x804b0014,
};

class HttpChannel { QueryInterface() { return this; } }
class UploadChannel {}
class EncodedChannel {}
class InterceptedChannel { QueryInterface() { return this; } }

const Ci = {
  nsITransportSecurityInfo: { TLS_VERSION_1: 1, TLS_VERSION_1_1: 2, TLS_VERSION_1_2: 3, TLS_VERSION_1_3: 4 },
  nsIHttpChannel: HttpChannel,
  nsIUploadChannel: UploadChannel,
  nsIEncodedChannel: EncodedChannel,
  nsIInterceptedChannel: InterceptedChannel,
  nsIContentPolicy: { TYPE_OTHER: 1 },
  nsIChannelEventSink: { REDIRECT_INTERNAL: 4, REDIRECT_STS_UPGRADE: 8 },
};

class EventEmitter {
  constructor() { this._m = new Map(); }
  on(ev, fn) { if (!this._m.has(ev)) this._m.set(ev, new Set()); this._m.get(ev).add(fn); }
  off(ev, fn) { this._m.get(ev)?.delete(fn); }
  once(ev, fn) { const w = (...a) => { this.off(ev, w); fn(...a); }; this.on(ev, w); }
  emit(ev, ...args) { for (const fn of [...(this._m.get(ev) || [])]) fn(...args); }
}

const { Helper } = load('Helper.js', {
  Cc: { '@mozilla.org/uuid-generator;1': { getService: () => ({}) } },
  Ci, Cr,
  ChromeUtils: { importESModule: () => ({ EventEmitter }) },
}, ['Helper']);

const { NetworkObserver, PageNetwork, NetworkRequest, ResponseStorage } = load('NetworkObserver.js', {
  Components: {
    classes: {},
    interfaces: Ci,
    utils: {},
    results: Cr,
    manager: {},
    Constructor: () => function () {},
  },
  ChromeUtils: {
    generateQI: () => function () {},
    importESModule: url => /Trace\.js$/.test(url)
      ? { trace: () => {} }
      : { Helper, NetUtil: {}, ChannelEventSinkFactory: {}, newProxyInfoFor: () => null },
  },
  Services: {},
  btoa: s => Buffer.from(s, 'latin1').toString('base64'),
  atob: s => Buffer.from(s, 'base64').toString('latin1'),
  dump: () => {},
}, ['NetworkObserver', 'PageNetwork', 'NetworkRequest', 'ResponseStorage']);

function makeRealNodeDiskStore(rootDir, opts = {}) {
  fs.mkdirSync(rootDir, { recursive: true });
  let seq = 0;
  const openFds = new Set();
  const events = [];
  return {
    openFds,
    events,
    openWrite() {
      if (opts.failOpen)
        throw new Error('EACCES');
      const filePath = path.join(rootDir, `${++seq}.bin`);
      const fd = fs.openSync(filePath, 'w');
      openFds.add(filePath);
      events.push(['open', filePath]);
      let closed = false;
      return {
        handle: filePath,
        write(data) {
          if (opts.failWriteAfter !== undefined && fs.fstatSync(fd).size + data.length > opts.failWriteAfter)
            throw new Error('ENOSPC');
          fs.writeSync(fd, Buffer.from(data, 'latin1'));
        },
        close() {
          if (closed)
            return;
          closed = true;
          fs.closeSync(fd);
          openFds.delete(filePath);
          events.push(['close', filePath]);
        },
      };
    },
    readAll(filePath, size) {
      assert.equal(openFds.has(filePath), false, 'file must be closed before read');
      const buf = fs.readFileSync(filePath);
      assert.equal(buf.length, size);
      return buf.toString('latin1');
    },
    remove(filePath) {
      // Enforce Windows semantics: removing a file while its handle is still open must fail.
      assert.equal(openFds.has(filePath), false, `Windows lock violation: removed ${filePath} before close()`);
      events.push(['remove', filePath]);
      fs.rmSync(filePath, { force: true });
    },
    destroy() {
      assert.equal(openFds.size, 0, 'all handles must be closed before destroying directory');
      fs.rmSync(rootDir, { recursive: true, force: true });
    },
  };
}

function fakeReq(id, navigationId = undefined) {
  return { requestId: id, navigationId, httpChannel: new HttpChannel(), _fulfilled: false };
}

const plain = v => JSON.parse(JSON.stringify(v));

test('ResponseStorage streams exact binary bytes (including NUL) to disk, keeping 0 open FDs', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'juggler-rs-'));
  const store = makeRealNodeDiskStore(dir);
  const rs = new ResponseStorage(1024, 256, 100, store);
  try {
    const w = rs.beginResponseBody();
    const binary = '\x00\x01\x7f\x80\xffhello\x00world';
    w.write(binary.slice(0, 5));
    w.write(binary.slice(5));
    rs.commitResponseBody(fakeReq('r1'), w);

    assert.equal(store.openFds.size, 0);
    assert.equal(fs.readdirSync(dir).length, 1);

    const out = rs.getBase64EncodedResponse('r1');
    assert.equal(out.evicted, undefined);
    assert.equal(Buffer.from(out.base64body, 'base64').toString('latin1'), binary);
  } finally {
    rs.dispose();
    assert.equal(fs.existsSync(dir), false);
  }
});

test('ResponseStorage accepts exact maxResponseSize and immediately drops maxResponseSize + 1 without leaking files', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'juggler-rs-'));
  const store = makeRealNodeDiskStore(dir);
  const rs = new ResponseStorage(2048, 100, 100, store);
  try {
    // Exact boundary: 100 bytes accepted.
    const wOk = rs.beginResponseBody();
    wOk.write('a'.repeat(60));
    wOk.write('b'.repeat(40));
    rs.commitResponseBody(fakeReq('exact'), wOk);
    const okOut = rs.getBase64EncodedResponse('exact');
    assert.equal(Buffer.from(okOut.base64body, 'base64').toString('latin1'), 'a'.repeat(60) + 'b'.repeat(40));
    assert.equal(fs.readdirSync(dir).length, 1);

    // 101 bytes: dropped mid-stream and partial file unlinked immediately.
    const wBig = rs.beginResponseBody();
    wBig.write('x'.repeat(80));
    assert.equal(fs.readdirSync(dir).length, 2);
    wBig.write('y'.repeat(21)); // crosses 100 -> closes + removes partial file immediately
    assert.equal(store.openFds.size, 0);
    assert.equal(fs.readdirSync(dir).length, 1);
    wBig.write('z'.repeat(1000)); // ignored
    rs.commitResponseBody(fakeReq('too-big'), wBig);
    assert.deepEqual(plain(rs.getBase64EncodedResponse('too-big')), { base64body: '', evicted: true });
    assert.equal(fs.readdirSync(dir).length, 1);

    // 0-byte empty body creates zero disk files.
    rs.commitResponseBody(fakeReq('empty'), null);
    assert.deepEqual(plain(rs.getBase64EncodedResponse('empty')), { base64body: '' });
    assert.equal(fs.readdirSync(dir).length, 1);
  } finally {
    rs.dispose();
    assert.equal(fs.existsSync(dir), false);
  }
});

test('ResponseStorage enforces maxTotalSize FIFO eviction and evictBeforeNavigation unlinks old files', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'juggler-rs-'));
  const store = makeRealNodeDiskStore(dir);
  const rs = new ResponseStorage(200, 100, 100, store);
  try {
    rs.addResponseBody(fakeReq('r1', 'nav1'), '1'.repeat(80));
    rs.addResponseBody(fakeReq('r2', 'nav1'), '2'.repeat(80));
    assert.equal(fs.readdirSync(dir).length, 2);
    // 3rd pushes total to 240 > 200 -> r1 evicted & file removed!
    rs.addResponseBody(fakeReq('r3', 'nav1'), '3'.repeat(80));
    assert.deepEqual(plain(rs.getBase64EncodedResponse('r1')), { base64body: '', evicted: true });
    assert.equal(Buffer.from(rs.getBase64EncodedResponse('r2').base64body, 'base64').toString('latin1'), '2'.repeat(80));
    assert.equal(Buffer.from(rs.getBase64EncodedResponse('r3').base64body, 'base64').toString('latin1'), '3'.repeat(80));
    assert.equal(fs.readdirSync(dir).length, 2);

    // Navigation nav2 commits -> evicts r2 & r3 from disk while keeping nav2's own response!
    rs.noteNavigationStart('nav2');
    rs.addResponseBody(fakeReq('r4', 'nav2'), '4'.repeat(50));
    rs.evictBeforeNavigation('nav2');
    assert.deepEqual(plain(rs.getBase64EncodedResponse('r2')), { base64body: '', evicted: true });
    assert.deepEqual(plain(rs.getBase64EncodedResponse('r3')), { base64body: '', evicted: true });
    assert.equal(Buffer.from(rs.getBase64EncodedResponse('r4').base64body, 'base64').toString('latin1'), '4'.repeat(50));
    assert.equal(fs.readdirSync(dir).length, 1);
  } finally {
    rs.dispose();
    assert.equal(fs.existsSync(dir), false);
  }
});

test('ResponseStorage survives ENOSPC write failure and missing file on read without throwing', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'juggler-rs-'));
  const store = makeRealNodeDiskStore(dir, { failWriteAfter: 30 });
  const rs = new ResponseStorage(1024, 256, 100, store);
  try {
    const w = rs.beginResponseBody();
    w.write('a'.repeat(20));
    w.write('b'.repeat(20)); // triggers ENOSPC -> closes & cleans up partial file, never throws
    assert.equal(store.openFds.size, 0);
    assert.equal(fs.readdirSync(dir).length, 0);
    rs.commitResponseBody(fakeReq('enospc'), w);
    assert.deepEqual(plain(rs.getBase64EncodedResponse('enospc')), { base64body: '', evicted: true });

    // Small response succeeds, then file disappears externally -> read degrades gracefully to evicted.
    const w2 = rs.beginResponseBody();
    w2.write('ok');
    rs.commitResponseBody(fakeReq('vanished'), w2);
    for (const f of fs.readdirSync(dir))
      fs.rmSync(path.join(dir, f));
    assert.deepEqual(plain(rs.getBase64EncodedResponse('vanished')), { base64body: '', evicted: true });
  } finally {
    rs.dispose();
    assert.equal(fs.existsSync(dir), false);
  }
});

test('PageNetwork.dispose aborts every pending intercepted request, cleans active writers, and rejects late interceptions', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'juggler-rs-'));
  const store = makeRealNodeDiskStore(dir);
  const target = { browserContext: () => ({ requestInterceptionEnabled: false, extraHTTPHeaders: [] }) };
  const pn = PageNetwork.forPageTarget(target);
  pn._responseStorage.dispose();
  pn._responseStorage = new ResponseStorage(1024, 256, 100, store);
  pn.enableRequestInterception();

  const abortedCodes = [];
  const held1 = {
    requestId: 'h1',
    _interceptedChannel: {},
    abort(code) { abortedCodes.push(['h1', code]); this._interceptedChannel = undefined; },
  };
  const held2 = {
    requestId: 'h2',
    _interceptedChannel: {},
    abort(code) { abortedCodes.push(['h2', code]); throw new Error('already cancelled'); },
  };
  const held3 = {
    requestId: 'h3',
    _interceptedChannel: {},
    abort(code) { abortedCodes.push(['h3', code]); this._interceptedChannel = undefined; },
  };
  pn._interceptedRequests.set('h1', held1);
  pn._interceptedRequests.set('h2', held2);
  pn._interceptedRequests.set('h3', held3);

  // Also open an in-flight writer and a committed response on disk.
  const inflight = pn._responseStorage.beginResponseBody();
  inflight.write('streaming-chunk');
  pn._responseStorage.addResponseBody(fakeReq('done'), 'committed-body');
  assert.equal(store.openFds.size, 1);
  assert.equal(fs.readdirSync(dir).length, 2);

  // Dispose page network (simulating TargetDestroyed on page.close()).
  PageNetwork.disposeForPageTarget(target);

  assert.deepEqual(abortedCodes, [['h1', 'aborted'], ['h2', 'aborted'], ['h3', 'aborted']]);
  assert.equal(held2._interceptedChannel, undefined);
  assert.equal(pn._interceptedRequests.size, 0);
  assert.equal(pn._disposed, true);
  assert.equal(store.openFds.size, 0);
  assert.equal(fs.existsSync(dir), false);

  // Idempotent second dispose does nothing.
  pn.dispose();

  // Late channelIntercepted after PageNetwork.dispose() aborts immediately instead of leaking.
  let lateCancelled = null;
  const lateReq = Object.create(NetworkRequest.prototype);
  lateReq._pageNetwork = pn;
  lateReq._shouldYieldInterceptionToServiceWorker = false;
  lateReq.httpChannel = new HttpChannel();
  const fakeIntercepted = new InterceptedChannel();
  fakeIntercepted.cancelInterception = code => { lateCancelled = code; };
  lateReq.channelIntercepted(fakeIntercepted);
  assert.equal(lateCancelled, Cr.NS_ERROR_ABORT);
  assert.equal(pn._interceptedRequests.size, 0);
});
