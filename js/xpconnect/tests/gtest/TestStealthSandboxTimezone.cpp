/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include <string>

#include "gtest/gtest.h"
#include "js/CharacterEncoding.h"
#include "js/CompilationAndEvaluation.h"
#include "js/CompileOptions.h"
#include "js/Conversions.h"
#include "js/RootingAPI.h"
#include "js/SourceText.h"
#include "js/String.h"
#include "js/Value.h"
#include "mozilla/dom/ScriptSettings.h"
#include "mozilla/dom/StealthSessionDeclaration.h"
#include "nsString.h"
#include "xpcpublic.h"

namespace {

bool EvalString(const char16_t* aSource, nsCString& aOut) {
  mozilla::dom::AutoJSAPI jsapi;
  if (!jsapi.Init(xpc::PrivilegedJunkScope())) {
    return false;
  }
  JSContext* cx = jsapi.cx();
  JS::CompileOptions options(cx);
  options.setFileAndLine("https://example.test/stealth_sandbox_tz.js", 1);
  JS::SourceText<char16_t> source;
  if (!source.init(cx, aSource, std::char_traits<char16_t>::length(aSource),
                   JS::SourceOwnership::Borrowed)) {
    return false;
  }
  JS::Rooted<JS::Value> rval(cx);
  if (!JS::Evaluate(cx, options, source, &rval) || !rval.isString()) {
    return false;
  }
  JS::Rooted<JSString*> str(cx, rval.toString());
  JS::UniqueChars chars = JS_EncodeStringToUTF8(cx, str);
  if (!chars) {
    return false;
  }
  aOut.Assign(chars.get());
  return true;
}

}  // namespace

TEST(StealthSandboxTimezone, LiveReloadUpdatesTimezoneAndLocaleAndPreservesState)
{
  nsCString result;
  const char16_t kScript[] = uR"JS(
    (() => {
      const Cu = Components.utils;
      const fresh = Cu.Sandbox("https://example.com");
      const defaultTz = Cu.evalInSandbox(
        "Intl.DateTimeFormat().resolvedOptions().timeZone", fresh);
      const defaultLocale = Cu.evalInSandbox(
        "Intl.DateTimeFormat().resolvedOptions().locale", fresh);

      const sb = Cu.Sandbox("https://example.com");
      Cu.evalInSandbox(
        "globalThis.__state = { count: 40 }; globalThis.__inc = () => ++globalThis.__state.count;",
        sb);

      Cu.setSandboxTimezoneOverride(sb, "America/New_York");
      const tz1 = Cu.evalInSandbox(
        "Intl.DateTimeFormat().resolvedOptions().timeZone", sb);
      const off1 = Cu.evalInSandbox(
        "new Date(Date.UTC(2026, 0, 1, 12, 0, 0)).getTimezoneOffset()", sb);

      Cu.setSandboxTimezoneOverride(sb, "Europe/Berlin");
      const tz2 = Cu.evalInSandbox(
        "Intl.DateTimeFormat().resolvedOptions().timeZone", sb);
      const off2 = Cu.evalInSandbox(
        "new Date(Date.UTC(2026, 0, 1, 12, 0, 0)).getTimezoneOffset()", sb);
      const c1 = Cu.evalInSandbox("globalThis.__inc()", sb);

      Cu.setSandboxTimezoneOverride(sb, "Asia/Kolkata");
      const tz3 = Cu.evalInSandbox(
        "Intl.DateTimeFormat().resolvedOptions().timeZone", sb);
      const off3 = Cu.evalInSandbox(
        "new Date(Date.UTC(2026, 0, 1, 12, 0, 0)).getTimezoneOffset()", sb);

      Cu.setSandboxTimezoneOverride(sb, null);
      const tzReset = Cu.evalInSandbox(
        "Intl.DateTimeFormat().resolvedOptions().timeZone", sb);
      const c2 = Cu.evalInSandbox("globalThis.__inc()", sb);

      Cu.setSandboxLocaleOverride(sb, "de-DE");
      const loc1 = Cu.evalInSandbox(
        "Intl.DateTimeFormat().resolvedOptions().locale", sb);
      Cu.setSandboxLocaleOverride(sb, "ja-JP");
      const loc2 = Cu.evalInSandbox(
        "Intl.DateTimeFormat().resolvedOptions().locale", sb);
      Cu.setSandboxLocaleOverride(sb, null);
      const locReset = Cu.evalInSandbox(
        "Intl.DateTimeFormat().resolvedOptions().locale", sb);

      return [
        tz1, off1, tz2, off2, c1, tz3, off3,
        tzReset === defaultTz ? "tz-reset-ok" : ("tz-reset-bad:" + tzReset + "!=" + defaultTz),
        c2,
        loc1, loc2,
        locReset === defaultLocale ? "loc-reset-ok" : ("loc-reset-bad:" + locReset + "!=" + defaultLocale),
      ].join("|");
    })()
  )JS";

  ASSERT_TRUE(EvalString(kScript, result));
  EXPECT_STREQ(
      result.get(),
      "America/New_York|300|Europe/Berlin|-60|41|Asia/Kolkata|-330|"
      "tz-reset-ok|42|de-DE|ja-JP|loc-reset-ok");
}

TEST(StealthSandboxTimezone, NotifyRealmOverrideChangedNullContextIsNoOp)
{
  mozilla::dom::StealthNotifyRealmOverrideChanged(nullptr);
  SUCCEED();
}
