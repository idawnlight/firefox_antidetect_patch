/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

const PREF_WINDOWS_VERSION = "zoom.stealth.os.windows_version";
const WINDOWS_VERSION_RE = /^10\.0\.([1-9]\d*)\.(\d+)$/;
const MAX_UINT32 = 0xffffffff;

export function parseStealthWindowsVersion(raw) {
  if (typeof raw !== "string" || !raw) {
    return null;
  }
  const match = WINDOWS_VERSION_RE.exec(raw);
  if (!match) {
    return null;
  }
  const build = Number(match[1]);
  const ubr = Number(match[2]);
  if (
    !Number.isSafeInteger(build) ||
    !Number.isSafeInteger(ubr) ||
    build <= 0 ||
    build > MAX_UINT32 ||
    ubr < 0 ||
    ubr > MAX_UINT32
  ) {
    return null;
  }
  return {
    name: "Windows_NT",
    os: "WINNT",
    version: "10.0",
    build,
    ubr,
  };
}

export function getDeclaredWindowsVersion(prefs = Services.prefs) {
  let raw = "";
  try {
    raw = prefs.getStringPref(PREF_WINDOWS_VERSION, "");
  } catch (_e) {
    return null;
  }
  return parseStealthWindowsVersion(raw);
}

export function stealthTelemetryOSData(env, glean, getSystemLocale, prefs = Services.prefs) {
  const declared = getDeclaredWindowsVersion(prefs);
  if (!declared) {
    return false;
  }
  env._osData = {
    name: declared.name,
    version: declared.version,
    windowsBuildNumber: declared.build,
  };
  glean.systemOs.name.set(declared.name);
  glean.systemOs.version.set(declared.version);
  let locale = null;
  try {
    const rawLocale = typeof getSystemLocale === "function" ? getSystemLocale() : null;
    locale = rawLocale ? String(rawLocale) : null;
  } catch (_e) {}
  glean.systemOs.locale.set(locale);
  glean.systemOs.windowsBuildNumber.set(declared.build);
  glean.systemOs.windowsUbr.set(declared.ubr);
  return true;
}

export function stealthApplyUsageReportingOS(glean, prefs = Services.prefs) {
  const declared = getDeclaredWindowsVersion(prefs);
  if (!declared) {
    return false;
  }
  glean.usage.os.set(declared.os);
  glean.usage.osVersion.set(declared.version);
  glean.usage.windowsBuildNumber.set(declared.build);
  return true;
}
