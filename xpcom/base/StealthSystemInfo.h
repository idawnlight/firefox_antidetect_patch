/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_StealthSystemInfo_h
#define mozilla_StealthSystemInfo_h

#include <cstdint>
#include <limits>

#include "mozilla/StaticPrefs_zoom.h"
#include "nsCOMPtr.h"
#include "nsIWritablePropertyBag.h"
#include "nsIWritablePropertyBag2.h"
#include "nsString.h"

namespace mozilla {

struct StealthWindowsVersion {
  uint32_t mMajor = 0;
  uint32_t mMinor = 0;
  uint32_t mBuild = 0;
  uint32_t mUBR = 0;
};

inline bool StealthParseUint32Component(const char* aData, size_t aLen,
                                        uint32_t& aOut) {
  if (aLen == 0) {
    return false;
  }
  uint64_t val = 0;
  for (size_t i = 0; i < aLen; ++i) {
    const char c = aData[i];
    if (c < '0' || c > '9') {
      return false;
    }
    val = val * 10 + static_cast<uint64_t>(c - '0');
    if (val > std::numeric_limits<uint32_t>::max()) {
      return false;
    }
  }
  aOut = static_cast<uint32_t>(val);
  return true;
}

// Strictly parses "10.0.<build>.<ubr>" (four non-negative base-10 uint32
// components, major == 10, minor == 0, build > 0).
inline bool StealthParseWindowsVersion(const nsACString& aRaw,
                                       StealthWindowsVersion& aOut) {
  const char* data = aRaw.BeginReading();
  const size_t len = aRaw.Length();
  if (len == 0) {
    return false;
  }

  uint32_t parts[4] = {0, 0, 0, 0};
  size_t partIdx = 0;
  size_t start = 0;
  for (size_t i = 0; i <= len; ++i) {
    if (i == len || data[i] == '.') {
      if (partIdx >= 4) {
        return false;
      }
      if (!StealthParseUint32Component(data + start, i - start,
                                       parts[partIdx])) {
        return false;
      }
      ++partIdx;
      start = i + 1;
    }
  }
  if (partIdx != 4 || parts[0] != 10 || parts[1] != 0 || parts[2] == 0) {
    return false;
  }
  aOut.mMajor = parts[0];
  aOut.mMinor = parts[1];
  aOut.mBuild = parts[2];
  aOut.mUBR = parts[3];
  return true;
}

inline bool StealthGetDeclaredWindowsVersion(StealthWindowsVersion& aOut) {
  nsAutoCString raw;
  {
    auto lock = StaticPrefs::zoom_stealth_os_windows_version();
    raw = *lock;
  }
  return StealthParseWindowsVersion(raw, aOut);
}

// Applies the declared Windows NT version to an nsSystemInfo property bag.
// Returns true when zoom.stealth.os.windows_version was valid and applied.
inline bool StealthApplyDeclaredWindowsVersion(nsIWritablePropertyBag2* aBag) {
  if (!aBag) {
    return false;
  }
  StealthWindowsVersion ver;
  if (!StealthGetDeclaredWindowsVersion(ver)) {
    return false;
  }
  nsAutoCString buildStr;
  buildStr.AppendInt(ver.mBuild);
  (void)aBag->SetPropertyAsACString(u"name"_ns, "Windows_NT"_ns);
  (void)aBag->SetPropertyAsACString(u"version"_ns, "10.0"_ns);
  (void)aBag->SetPropertyAsACString(u"build"_ns, buildStr);
  (void)aBag->SetPropertyAsUint32(u"windowsBuildNumber"_ns, ver.mBuild);
  (void)aBag->SetPropertyAsUint32(u"windowsUBR"_ns, ver.mUBR);
  if (nsCOMPtr<nsIWritablePropertyBag> writable = do_QueryInterface(aBag)) {
    (void)writable->DeleteProperty(u"distro"_ns);
    (void)writable->DeleteProperty(u"distroDesc"_ns);
    (void)writable->DeleteProperty(u"distroVersion"_ns);
  }
  return true;
}

}  // namespace mozilla

#endif  // mozilla_StealthSystemInfo_h
