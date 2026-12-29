/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef builtin_StealthMath_h
#define builtin_StealthMath_h

#include <cmath>

#include "builtin/Math.h"
#include "fdlibm.h"
#include "js/Prefs.h"
#include "js/StealthMath.h"
#include "mozilla/Atomics.h"

// Included only by js/src/builtin/Math.cpp so the exported registration entry
// points are defined once inside SpiderMonkey without requiring a new file in
// js/src/moz.build (zero coupling to libxul / idwr for standalone js shell).
namespace js {
namespace stealth {

inline mozilla::Atomic<JS::StealthUnaryMathFn, mozilla::Relaxed> gStealthSin{
    nullptr};
inline mozilla::Atomic<JS::StealthUnaryMathFn, mozilla::Relaxed> gStealthCos{
    nullptr};
inline mozilla::Atomic<JS::StealthUnaryMathFn, mozilla::Relaxed> gStealthTan{
    nullptr};
inline mozilla::Atomic<bool, mozilla::Relaxed> gStealthTrigEverRegistered{
    false};

}  // namespace stealth

inline bool StealthHasNativeTrigFunctions() {
  return static_cast<JS::StealthUnaryMathFn>(stealth::gStealthSin) != nullptr ||
         static_cast<JS::StealthUnaryMathFn>(stealth::gStealthCos) != nullptr ||
         static_cast<JS::StealthUnaryMathFn>(stealth::gStealthTan) != nullptr;
}

inline bool StealthTrigWasEverRegistered() {
  return stealth::gStealthTrigEverRegistered;
}

inline double StealthNativeSin(double aX) {
  if (const JS::StealthUnaryMathFn fn = stealth::gStealthSin) {
    return fn(aX);
  }
  if (JS::Prefs::use_fdlibm_for_sin_cos_tan()) {
    return fdlibm_sin(aX);
  }
  return std::sin(aX);
}

inline double StealthNativeCos(double aX) {
  if (const JS::StealthUnaryMathFn fn = stealth::gStealthCos) {
    return fn(aX);
  }
  if (JS::Prefs::use_fdlibm_for_sin_cos_tan()) {
    return fdlibm_cos(aX);
  }
  return std::cos(aX);
}

inline double StealthNativeTan(double aX) {
  if (const JS::StealthUnaryMathFn fn = stealth::gStealthTan) {
    return fn(aX);
  }
  if (JS::Prefs::use_fdlibm_for_sin_cos_tan()) {
    return fdlibm_tan(aX);
  }
  return std::tan(aX);
}

}  // namespace js

JS_PUBLIC_API void JS::SetStealthNativeTrigFunctions(
    JS::StealthUnaryMathFn aSin, JS::StealthUnaryMathFn aCos,
    JS::StealthUnaryMathFn aTan) {
  if (aSin || aCos || aTan) {
    js::stealth::gStealthTrigEverRegistered = true;
  }
  js::stealth::gStealthSin = aSin;
  js::stealth::gStealthCos = aCos;
  js::stealth::gStealthTan = aTan;
}

JS_PUBLIC_API bool JS::StealthHasNativeTrigFunctionsForTest() {
  return js::StealthHasNativeTrigFunctions();
}

JS_PUBLIC_API double JS::StealthMathSinNativeForTest(double aX) {
  return js::math_sin_native_impl(aX);
}

JS_PUBLIC_API double JS::StealthMathCosNativeForTest(double aX) {
  return js::math_cos_native_impl(aX);
}

JS_PUBLIC_API double JS::StealthMathTanNativeForTest(double aX) {
  return js::math_tan_native_impl(aX);
}

#endif  // builtin_StealthMath_h
