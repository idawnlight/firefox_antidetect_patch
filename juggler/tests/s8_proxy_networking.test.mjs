// Track 2 / Slice S8: Firefox 162 networking upgrades (connectByName,
// port80Connect, /etc/hosts explicit opt-in preservation, zero-DNS-leak
// invariants).
//
// Run: node --test juggler/tests/s8_proxy_networking.test.mjs

import { test } from 'node:test';
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';

const JUGGLER = path.join(path.dirname(fileURLToPath(import.meta.url)), '..');
const TREE = path.join(JUGGLER, '..');
const read = rel => fs.readFileSync(path.join(TREE, rel), 'utf8');

const TRANSPARENT_PROXY_RESOLVES_HOST = 1 << 0;
const ALWAYS_TUNNEL_VIA_PROXY = 1 << 1;
const CARRIES_COHERENT_UDP = 1 << 2;
const STEALTH_CONNECT_BY_NAME = 1 << 3;

function loadSessionRoute(calls) {
  const code = fs.readFileSync(path.join(JUGGLER, 'SessionRoute.js'), 'utf8')
      .replace(/^export function /gm, 'function ') +
      '\nthis.newProxyInfoFor = newProxyInfoFor;';
  const context = {
    Math, TextEncoder, btoa, String, Array,
    Cc: {
      '@mozilla.org/network/protocol-proxy-service;1': { getService: () => ({
        newProxyInfoWithAuth: (...args) => { calls.push(args); return { args }; },
      }) },
      '@mozilla.org/security/hash;1': { createInstance: () => {
        const h = crypto.createHash('sha256');
        return {
          init() {},
          update(b, n) { h.update(Buffer.from(b.slice(0, n))); },
          finish() { return h.digest('latin1'); },
        };
      } },
    },
    Ci: {
      nsIProxyInfo: {
        TRANSPARENT_PROXY_RESOLVES_HOST,
        ALWAYS_TUNNEL_VIA_PROXY,
        CARRIES_COHERENT_UDP,
        STEALTH_CONNECT_BY_NAME,
      },
      nsICryptoHash: { SHA256: 3 },
    },
  };
  vm.createContext(context);
  vm.runInContext(code, context);
  return context.newProxyInfoFor;
}

function loadTrrPrefs(prefs) {
  const code = fs.readFileSync(path.join(JUGGLER, 'TrrPrefs.js'), 'utf8')
      .replace(/^export /gm, '') +
      '\n;globalThis.__exports = { syncTrrPrefs };';
  const scope = { Services: { prefs }, URL };
  vm.createContext(scope);
  vm.runInContext(code, scope);
  return scope.__exports;
}

function fakePrefs() {
  const user = new Map();
  const log = [];
  const need = name => {
    if (!user.has(name))
      throw new Error('NS_ERROR_UNEXPECTED ' + name);
    return user.get(name);
  };
  return {
    user, log,
    prefHasUserValue: name => user.has(name),
    getIntPref: need,
    getBoolPref: need,
    getStringPref: (name, fallback) => user.has(name) || fallback === undefined ? need(name) : fallback,
    setIntPref: (name, v) => { log.push(['set', name, v]); user.set(name, v); },
    setStringPref: (name, v) => { log.push(['set', name, v]); user.set(name, v); },
    setBoolPref: (name, v) => { log.push(['set', name, v]); user.set(name, v); },
    clearUserPref: name => { log.push(['clear', name]); user.delete(name); },
  };
}

test('nsIProxyInfo.idl defines STEALTH_CONNECT_BY_NAME = 1 << 3 with no bit collision and no RESOLVES_HOST token', () => {
  const idl = read('netwerk/base/nsIProxyInfo.idl').replace(/\/\*[\s\S]*?\*\//g, '');
  const constants = {};
  for (const m of idl.matchAll(/const\s+unsigned\s+(?:short|long)\s+(\w+)\s*=\s*([^;]+);/g)) {
    const expr = m[2].trim();
    const shift = expr.match(/^1\s*<<\s*(\d+)$/);
    constants[m[1]] = shift ? 1 << Number(shift[1]) : Number(expr);
  }
  assert.equal(constants.STEALTH_CONNECT_BY_NAME, STEALTH_CONNECT_BY_NAME);
  assert.equal(constants.ALWAYS_TUNNEL_VIA_PROXY, ALWAYS_TUNNEL_VIA_PROXY);
  assert.equal(constants.CARRIES_COHERENT_UDP, CARRIES_COHERENT_UDP);
  assert.equal(constants.TRANSPARENT_PROXY_RESOLVES_HOST, TRANSPARENT_PROXY_RESOLVES_HOST);
  const sharing = Object.entries(constants).filter(([name, value]) =>
    name !== 'STEALTH_CONNECT_BY_NAME' && !/^SOCKS_V\d$/.test(name) && (value & STEALTH_CONNECT_BY_NAME) !== 0);
  assert.deepEqual(sharing, []);
});

test('SessionRoute.js maps connectByName -> STEALTH_CONNECT_BY_NAME and combines cleanly with udp', () => {
  const calls = [];
  const newProxyInfoFor = loadSessionRoute(calls);
  newProxyInfoFor({ type: 'socks', host: 'gw', port: 1080, connectByName: true });
  newProxyInfoFor({ type: 'socks', host: 'gw', port: 1080, connectByName: true, udp: 'coherent' });
  newProxyInfoFor({ type: 'socks', host: 'gw', port: 1080, connectByName: false });
  assert.deepEqual(calls.map(args => args[7]), [
    STEALTH_CONNECT_BY_NAME,
    STEALTH_CONNECT_BY_NAME | CARRIES_COHERENT_UDP,
    0,
  ]);
});

test('SessionRoute.js maps port80Connect -> ALWAYS_TUNNEL_VIA_PROXY only for http/https proxies', () => {
  const calls = [];
  const newProxyInfoFor = loadSessionRoute(calls);
  newProxyInfoFor({ type: 'http', host: 'gw', port: 3128, port80Connect: true });
  newProxyInfoFor({ type: 'https', host: 'gw', port: 3128, port80Connect: true });
  newProxyInfoFor({ type: 'socks', host: 'gw', port: 1080, port80Connect: true });
  newProxyInfoFor({ type: 'socks4', host: 'gw', port: 1080, port80Connect: true });
  newProxyInfoFor({ type: 'http', host: 'gw', port: 3128, port80Connect: false });
  assert.deepEqual(calls.map(args => args[7]), [
    ALWAYS_TUNNEL_VIA_PROXY,
    ALWAYS_TUNNEL_VIA_PROXY,
    0,
    0,
    0,
  ]);
});

test('Protocol.js and BrowserHandler.js expose and forward connectByName and port80Connect on both proxy commands', () => {
  const protocol = read('juggler/protocol/Protocol.js');
  assert.equal((protocol.match(/connectByName: t\.Optional\(t\.Boolean\)/g) || []).length, 2);
  assert.equal((protocol.match(/port80Connect: t\.Optional\(t\.Boolean\)/g) || []).length, 2);

  const handler = read('juggler/protocol/BrowserHandler.js');
  assert.match(handler, /\['Browser\.setBrowserProxy'\]\(\{[^}]*\bconnectByName\b[^}]*\bport80Connect\b[^}]*\}\)[\s\S]*?setBrowserProxy\(\{[^}]*\bconnectByName\b[^}]*\bport80Connect\b/);
  assert.match(handler, /\['Browser\.setContextProxy'\]\(\{[^}]*\bconnectByName\b[^}]*\bport80Connect\b[^}]*\}\)[\s\S]*?setProxy\(\{[^}]*\bconnectByName\b[^}]*\bport80Connect\b/);
});

test('TrrPrefs.js preserves explicit caller true opt-in for network.trr.exclude-etc-hosts on unproxied transition', () => {
  const prefs = fakePrefs();
  prefs.user.set('network.trr.uri', 'https://mozilla.cloudflare-dns.com/dns-query');
  prefs.user.set('network.trr.exclude-etc-hosts', true);
  const { syncTrrPrefs } = loadTrrPrefs(prefs);

  syncTrrPrefs(null, []);
  assert.equal(prefs.user.get('network.trr.exclude-etc-hosts'), true);
  assert.deepEqual(prefs.log, []);

  // A false value written by TrrPrefs (or stale from prior proxied session) IS still cleared.
  prefs.user.set('network.trr.exclude-etc-hosts', false);
  prefs.user.set('network.trr.stealth.contexts', '*');
  prefs.user.set('network.trr.excluded-domains', 'old.example');
  prefs.log.length = 0;
  syncTrrPrefs(null, []);
  assert.equal(prefs.user.has('network.trr.exclude-etc-hosts'), false);
  assert.deepEqual(prefs.log.map(e => e[0]), ['clear', 'clear', 'clear']);
});

test('zero-host-DNS-leak invariants: StealthProxyNet has no TRR_DISABLED/DISABLE_TRR tokens and TRRService gates /etc/hosts with !trrOnly', () => {
  for (const rel of [
    'netwerk/protocol/http/StealthProxyNet.h',
    'netwerk/protocol/http/StealthProxyNet.cpp',
  ]) {
    assert.doesNotMatch(read(rel), /TRR_DISABLED|DISABLE_TRR|MODE_TRROFF|TRR_OFF_MODE/, rel);
  }
  assert.match(read('netwerk/dns/TRRService.cpp'), /if \(!trrOnly && mEtcHostsDomains\.Contains\(subdomain\)\)/);
});
