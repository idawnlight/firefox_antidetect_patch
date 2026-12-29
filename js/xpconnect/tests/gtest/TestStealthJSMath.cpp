/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>

#include "gtest/gtest.h"
#include "js/CompilationAndEvaluation.h"
#include "js/CompileOptions.h"
#include "js/RootingAPI.h"
#include "js/SourceText.h"
#include "js/StealthMath.h"
#include "js/Value.h"
#include "mozilla/Preferences.h"
#include "mozilla/ScopeExit.h"
#include "mozilla/dom/ScriptSettings.h"
#include "xpcpublic.h"

#if !defined(XP_WIN) && (defined(__x86_64__) || defined(__aarch64__))
#  include "idwr/idwr_math.h"
#endif

namespace {

constexpr char kSeedPref[] = "zoom.stealth.fpp.hw_seed";
constexpr char kLibsPref[] = "zoom.stealth.libraries.enabled";

uint64_t DoubleBits(double aVal) {
  uint64_t bits = 0;
  memcpy(&bits, &aVal, sizeof(bits));
  return bits;
}

bool EvalDouble(const char16_t* aSource, double* aOut) {
  mozilla::dom::AutoJSAPI jsapi;
  if (!jsapi.Init(xpc::PrivilegedJunkScope())) {
    return false;
  }
  JSContext* cx = jsapi.cx();
  JS::CompileOptions options(cx);
  options.setFileAndLine("https://example.test/stealth_math.js", 1);
  JS::SourceText<char16_t> source;
  if (!source.init(cx, aSource, std::char_traits<char16_t>::length(aSource),
                   JS::SourceOwnership::Borrowed)) {
    return false;
  }
  JS::Rooted<JS::Value> rval(cx);
  if (!JS::Evaluate(cx, options, source, &rval) || !rval.isNumber()) {
    return false;
  }
  *aOut = rval.toNumber();
  return true;
}

}  // namespace

#if !defined(XP_WIN) && (defined(__x86_64__) || defined(__aarch64__))

TEST(StealthJSMath, IdwrAndNativeImplMatchWindowsUcrtbaseBitExact)
{
  auto restore = mozilla::MakeScopeExit([] {
    mozilla::Preferences::ClearUser(kSeedPref);
    mozilla::Preferences::ClearUser(kLibsPref);
  });
  mozilla::Preferences::SetBool(kLibsPref, true);
  mozilla::Preferences::SetInt(kSeedPref, 42);
  ASSERT_TRUE(JS::StealthHasNativeTrigFunctionsForTest());

  // Exact Windows 11 ucrtbase.dll (10.0.26100.9711 x64 FMA3) IEEE-754 bits on
  // canonical probes (including pi/4 and 0.98765431209876531 where glibc libm
  // differs by 1 ULP from ucrtbase.dll).
  struct Probe {
    const char* name;
    double input;
    uint64_t expectedSinBits;
    uint64_t expectedCosBits;
    uint64_t expectedTanBits;
  };
  const Probe kProbes[] = {
      {"-1e300", -1e300, 0x3fea2c16b010e385ULL, 0xbfe2699022adc4c1ULL,
       0xbff6be411f37ac77ULL},
      {"1e10", 1e10, 0xbfdf334c7896a4e3ULL, 0x3febf098901c931aULL,
       0xbfe1de000f443f50ULL},
      {"pi", 3.141592653589793, 0x3ca1a62633145c07ULL, 0xbff0000000000000ULL,
       0xbca1a62633145c07ULL},
      {"0.5", 0.5, 0x3fdeaee8744b05f0ULL, 0x3fec1528065b7d50ULL,
       0x3fe17b4f5bf3474aULL},
      {"-0.0", -0.0, 0x8000000000000000ULL, 0x3ff0000000000000ULL,
       0x8000000000000000ULL},
      {"pi/4", 0.78539816339744828, 0x3fe6a09e667f3bcdULL,
       0x3fe6a09e667f3bcdULL, 0x3fefffffffffffffULL},
      {"tan_diff", 0.98765431209876531, 0x3feab62994ee00c7ULL,
       0x3fe19eeb80695588ULL, 0x3ff8412e0d574c2fULL},
  };

  for (const Probe& p : kProbes) {
    EXPECT_EQ(DoubleBits(idwr_sin(p.input)), p.expectedSinBits) << p.name;
    EXPECT_EQ(DoubleBits(idwr_cos(p.input)), p.expectedCosBits) << p.name;
    EXPECT_EQ(DoubleBits(idwr_tan(p.input)), p.expectedTanBits) << p.name;

    EXPECT_EQ(DoubleBits(JS::StealthMathSinNativeForTest(p.input)),
              p.expectedSinBits)
        << p.name;
    EXPECT_EQ(DoubleBits(JS::StealthMathCosNativeForTest(p.input)),
              p.expectedCosBits)
        << p.name;
    EXPECT_EQ(DoubleBits(JS::StealthMathTanNativeForTest(p.input)),
              p.expectedTanBits)
        << p.name;
  }

  // Special values: NaN, +Inf, -Inf must all produce NaN.
  const double kSpecials[] = {
      std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::infinity(),
      -std::numeric_limits<double>::infinity(),
  };
  for (const double s : kSpecials) {
    EXPECT_TRUE(std::isnan(idwr_sin(s)));
    EXPECT_TRUE(std::isnan(idwr_cos(s)));
    EXPECT_TRUE(std::isnan(idwr_tan(s)));
    EXPECT_TRUE(std::isnan(JS::StealthMathSinNativeForTest(s)));
    EXPECT_TRUE(std::isnan(JS::StealthMathCosNativeForTest(s)));
    EXPECT_TRUE(std::isnan(JS::StealthMathTanNativeForTest(s)));
  }
}

TEST(StealthJSMath, PrefCallbacksToggleRegistrationCleanly)
{
  auto restore = mozilla::MakeScopeExit([] {
    mozilla::Preferences::ClearUser(kSeedPref);
    mozilla::Preferences::ClearUser(kLibsPref);
  });

  mozilla::Preferences::SetBool(kLibsPref, true);
  mozilla::Preferences::SetInt(kSeedPref, 123);
  EXPECT_TRUE(JS::StealthHasNativeTrigFunctionsForTest());

  // Turning libraries off clears registration.
  mozilla::Preferences::SetBool(kLibsPref, false);
  EXPECT_FALSE(JS::StealthHasNativeTrigFunctionsForTest());

  // Turning libraries back on re-registers.
  mozilla::Preferences::SetBool(kLibsPref, true);
  EXPECT_TRUE(JS::StealthHasNativeTrigFunctionsForTest());

  // Clearing hw_seed (stock Firefox) clears registration.
  mozilla::Preferences::SetInt(kSeedPref, 0);
  EXPECT_FALSE(JS::StealthHasNativeTrigFunctionsForTest());

  // Runtime toggle back to hw_seed = 0: native_impl must stay bit-identical to
  // interpreter Math.{sin,cos,tan} (delegating to fdlibm when enabled).
  double jsSin = 0.0;
  double jsCos = 0.0;
  double jsTan = 0.0;
  ASSERT_TRUE(EvalDouble(u"Math.sin(0.78539816339744828)", &jsSin));
  ASSERT_TRUE(EvalDouble(u"Math.cos(0.78539816339744828)", &jsCos));
  ASSERT_TRUE(EvalDouble(u"Math.tan(0.98765431209876531)", &jsTan));
  EXPECT_EQ(DoubleBits(JS::StealthMathSinNativeForTest(0.78539816339744828)),
            DoubleBits(jsSin));
  EXPECT_EQ(DoubleBits(JS::StealthMathCosNativeForTest(0.78539816339744828)),
            DoubleBits(jsCos));
  EXPECT_EQ(DoubleBits(JS::StealthMathTanNativeForTest(0.98765431209876531)),
            DoubleBits(jsTan));
}

TEST(StealthJSMath, InterpreterJitAndConstantFoldingMatchWindowsUcrtbase)
{
  auto restore = mozilla::MakeScopeExit([] {
    mozilla::Preferences::ClearUser(kSeedPref);
    mozilla::Preferences::ClearUser(kLibsPref);
  });
  mozilla::Preferences::SetBool(kLibsPref, true);
  mozilla::Preferences::SetInt(kSeedPref, 99);
  ASSERT_TRUE(JS::StealthHasNativeTrigFunctionsForTest());

  // 1) One-shot interpreter evaluation.
  double val = 0.0;
  ASSERT_TRUE(EvalDouble(u"Math.sin(-1e300)", &val));
  EXPECT_EQ(DoubleBits(val), DoubleBits(idwr_sin(-1e300)));
  ASSERT_TRUE(EvalDouble(u"Math.cos(-1e300)", &val));
  EXPECT_EQ(DoubleBits(val), DoubleBits(idwr_cos(-1e300)));
  ASSERT_TRUE(EvalDouble(u"Math.tan(-1e300)", &val));
  EXPECT_EQ(DoubleBits(val), DoubleBits(idwr_tan(-1e300)));
  ASSERT_TRUE(EvalDouble(u"Math.sin(0.78539816339744828)", &val));
  EXPECT_EQ(DoubleBits(val), 0x3fe6a09e667f3bcdULL);
  ASSERT_TRUE(EvalDouble(u"Math.tan(0.98765431209876531)", &val));
  EXPECT_EQ(DoubleBits(val), 0x3ff8412e0d574c2fULL);

  // 2) Hot loop exercising Baseline IC, Ion/Warp JIT, and MMathFunction::foldsTo
  // constant folding on literal constants.
  ASSERT_TRUE(EvalDouble(
      u"(function() {\n"
      u"  let s = 0;\n"
      u"  for (let i = 0; i < 20000; i++) { s = Math.sin(0.78539816339744828); }\n"
      u"  return s;\n"
      u"})()",
      &val));
  EXPECT_EQ(DoubleBits(val), 0x3fe6a09e667f3bcdULL);

  ASSERT_TRUE(EvalDouble(
      u"(function() {\n"
      u"  let t = 0;\n"
      u"  for (let i = 0; i < 20000; i++) { t = Math.tan(0.98765431209876531); }\n"
      u"  return t;\n"
      u"})()",
      &val));
  EXPECT_EQ(DoubleBits(val), 0x3ff8412e0d574c2fULL);

  ASSERT_TRUE(EvalDouble(
      u"(function() {\n"
      u"  let s = 0;\n"
      u"  for (let i = 0; i < 20000; i++) { s = Math.sin(-1e300); }\n"
      u"  return s;\n"
      u"})()",
      &val));
  EXPECT_EQ(DoubleBits(val), DoubleBits(idwr_sin(-1e300)));

  // 3) Dynamic (non-constant) argument in hot JIT loop.
  ASSERT_TRUE(EvalDouble(
      u"(function(x) {\n"
      u"  let s = 0;\n"
      u"  for (let i = 0; i < 20000; i++) { s = Math.sin(x); }\n"
      u"  return s;\n"
      u"})(0.78539816339744828)",
      &val));
  EXPECT_EQ(DoubleBits(val), 0x3fe6a09e667f3bcdULL);

  // 4) Special values in JS: -0.0, NaN, +Inf, -Inf.
  ASSERT_TRUE(EvalDouble(u"Math.sin(-0.0)", &val));
  EXPECT_EQ(DoubleBits(val), 0x8000000000000000ULL);
  ASSERT_TRUE(EvalDouble(u"Math.cos(-0.0)", &val));
  EXPECT_EQ(DoubleBits(val), 0x3ff0000000000000ULL);
  ASSERT_TRUE(EvalDouble(u"Math.tan(-0.0)", &val));
  EXPECT_EQ(DoubleBits(val), 0x8000000000000000ULL);
  ASSERT_TRUE(EvalDouble(u"Math.sin(NaN)", &val));
  EXPECT_TRUE(std::isnan(val));
  ASSERT_TRUE(EvalDouble(u"Math.cos(Infinity)", &val));
  EXPECT_TRUE(std::isnan(val));
  ASSERT_TRUE(EvalDouble(u"Math.tan(-Infinity)", &val));
  EXPECT_TRUE(std::isnan(val));
}

#endif
