/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef xpc_StealthJSMath_h
#define xpc_StealthJSMath_h

#if !defined(XP_WIN) && (defined(__x86_64__) || defined(__aarch64__))
#  include "StealthDeclarationGate.h"
#  include "StealthLibraries.h"
#  include "idwr/idwr_math.h"
#  include "js/StealthMath.h"
#  include "mozilla/Preferences.h"

namespace xpc {

inline void StealthSyncNativeTrigFunctions(const char* /* aPref */ = nullptr,
                                           void* /* aClosure */ = nullptr) {
  if (mozilla::StealthUsesInvisibleLibraries() &&
      mozilla::gfx::StealthEngineActive()) {
    JS::SetStealthNativeTrigFunctions(&idwr_sin, &idwr_cos, &idwr_tan);
  } else {
    JS::SetStealthNativeTrigFunctions(nullptr, nullptr, nullptr);
  }
}

inline void StealthInitNativeTrigFunctions() {
  static bool sRegistered = false;
  if (sRegistered) {
    return;
  }
  sRegistered = true;
  mozilla::Preferences::RegisterCallbackAndCall(
      StealthSyncNativeTrigFunctions, "zoom.stealth.libraries.enabled");
  mozilla::Preferences::RegisterCallback(StealthSyncNativeTrigFunctions,
                                         "zoom.stealth.fpp.hw_seed");
}

}  // namespace xpc
#else
namespace xpc {
inline void StealthInitNativeTrigFunctions() {}
}  // namespace xpc
#endif

#endif  // xpc_StealthJSMath_h
