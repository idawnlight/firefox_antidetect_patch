/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef DOM_MEDIA_MEDIASINK_STEALTHAUDIOSINKFALLBACK_H_
#define DOM_MEDIA_MEDIASINK_STEALTHAUDIOSINKFALLBACK_H_

#include "mozilla/StaticPrefs_zoom.h"

namespace mozilla {

inline bool StealthAudioSinkFallbackToSystemClock() {
  return StaticPrefs::zoom_stealth_audio_headless_sink_fallback();
}

}  // namespace mozilla

#endif  // DOM_MEDIA_MEDIASINK_STEALTHAUDIOSINKFALLBACK_H_
