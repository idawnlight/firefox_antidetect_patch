/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef DOM_MEDIA_EME_STEALTHEMEKEYSYSTEMS_H_
#define DOM_MEDIA_EME_STEALTHEMEKEYSYSTEMS_H_

#include "mozilla/KeySystemConfig.h"
#include "nsString.h"
#include "nsTArray.h"

namespace mozilla {

class MediaContainerType;

bool StealthHasDeclaredKeySystems();
bool StealthIsDeclaredKeySystem(const nsAString& aKeySystem);
bool StealthBuildDeclaredKeySystemConfig(const nsAString& aKeySystem,
                                         KeySystemConfig& aOutConfig);
bool StealthAppendDeclaredKeySystemConfig(
    const nsAString& aKeySystem, nsTArray<KeySystemConfig>& aOutConfigs);
void StealthAppendDeclaredKeySystemRequest(
    const nsAString& aKeySystem, bool aIsHardwareDecryption,
    bool aIsPrivateBrowsing, nsTArray<KeySystemConfigRequest>& aRequests);
bool StealthIsDeclaredMP4Container(const nsAString& aKeySystem,
                                   const MediaContainerType& aContainerType);

}  // namespace mozilla

#endif  // DOM_MEDIA_EME_STEALTHEMEKEYSYSTEMS_H_
