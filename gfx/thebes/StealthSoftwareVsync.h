/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef GFX_STEALTH_SOFTWARE_VSYNC_H
#define GFX_STEALTH_SOFTWARE_VSYNC_H

#include "StealthDeclarationGate.h"
#include "mozilla/StaticPrefs_zoom.h"
#include "mozilla/TimeStamp.h"

namespace mozilla::gfx {

inline bool StealthVsyncGridLockEnabled() {
  return StealthEngineActive() && StaticPrefs::zoom_stealth_vsync_grid_lock();
}

// Compute the next tick strictly after aNow on the continuous grid
// { aEpoch + k * aRate : k in Z }, exact to the platform clock tick.
inline TimeStamp StealthNextVsyncGridTickUnconditional(
    const TimeStamp& aEpoch, const TimeStamp& aNow, const TimeDuration& aRate) {
  if (aEpoch.IsNull() || aNow.IsNull() || aRate <= TimeDuration()) {
    return aNow;
  }
  if (aNow >= aEpoch) {
    const TimeDuration remainder = (aNow - aEpoch) % aRate;
    return aNow + (aRate - remainder);
  }
  const TimeDuration remainder = (aEpoch - aNow) % aRate;
  return remainder == TimeDuration() ? aNow + aRate : aNow + remainder;
}

// Pref-gated grid tick: when the stealth engine is active and
// zoom.stealth.vsync.grid_lock is true, returns the next tick on the
// continuous grid { aEpoch + k * aRate } strictly after aNow; otherwise
// returns aNow (stock Firefox behavior).
inline TimeStamp StealthNextVsyncGridTick(const TimeStamp& aEpoch,
                                          const TimeStamp& aNow,
                                          const TimeDuration& aRate) {
  if (!StealthVsyncGridLockEnabled()) {
    return aNow;
  }
  return StealthNextVsyncGridTickUnconditional(aEpoch, aNow, aRate);
}

// EnableVsync() hook: when grid-lock is active, schedule the first tick on the
// continuous grid instead of firing immediately at TimeStamp::Now().
template <class Source>
inline bool StealthScheduleFirstVsyncOnGrid(Source* aSource,
                                            const TimeStamp& aEpoch) {
  if (!StealthVsyncGridLockEnabled()) {
    return false;
  }
  const TimeDuration rate = aSource->GetVsyncRate();
  const TimeStamp tick =
      StealthNextVsyncGridTickUnconditional(aEpoch, TimeStamp::Now(), rate);
  aSource->ScheduleNextVsync(tick - rate);
  return true;
}

// ScheduleNextVsync() overrun hook (delay < 0): when grid-lock is active, snap
// aNextVsync onto the continuous grid instead of TimeStamp::Now() and update
// aDelay to match.
inline void StealthSnapOverrunVsyncToGrid(const TimeStamp& aEpoch,
                                          const TimeDuration& aRate,
                                          TimeStamp& aNextVsync,
                                          TimeDuration& aDelay) {
  if (!StealthVsyncGridLockEnabled()) {
    return;
  }
  const TimeStamp now = TimeStamp::Now();
  aNextVsync = StealthNextVsyncGridTickUnconditional(aEpoch, now, aRate);
  aDelay = aNextVsync - now;
}

}  // namespace mozilla::gfx

#endif  // GFX_STEALTH_SOFTWARE_VSYNC_H
