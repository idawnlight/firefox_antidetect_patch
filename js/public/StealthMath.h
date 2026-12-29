/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef js_StealthMath_h
#define js_StealthMath_h

#include "jstypes.h"

namespace JS {

using StealthUnaryMathFn = double (*)(double);

// Register platform-parity native implementations for Math.sin, Math.cos, and
// Math.tan (used on non-Windows hosts to match Windows ucrtbase.dll IEEE-754
// results across Interpreter, Baseline IC, Ion/Warp JIT, and constant folding).
// Passing nullptr restores std::sin / std::cos / std::tan.
extern JS_PUBLIC_API void SetStealthNativeTrigFunctions(
    StealthUnaryMathFn aSin, StealthUnaryMathFn aCos,
    StealthUnaryMathFn aTan);

// Test hooks for C++ GTests to inspect registration state and invoke
// js::math_{sin,cos,tan}_native_impl directly.
extern JS_PUBLIC_API bool StealthHasNativeTrigFunctionsForTest();
extern JS_PUBLIC_API double StealthMathSinNativeForTest(double aX);
extern JS_PUBLIC_API double StealthMathCosNativeForTest(double aX);
extern JS_PUBLIC_API double StealthMathTanNativeForTest(double aX);

}  // namespace JS

#endif  // js_StealthMath_h
