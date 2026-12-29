/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "StealthSoftwareVsync.h"
#include "gtest/gtest.h"
#include "mozilla/Preferences.h"
#include "mozilla/ScopeExit.h"
#include "mozilla/TimeStamp.h"

namespace {

struct FakeVsyncSource {
  explicit FakeVsyncSource(const mozilla::TimeDuration& aRate) : mRate(aRate) {}
  mozilla::TimeDuration GetVsyncRate() const { return mRate; }
  void ScheduleNextVsync(mozilla::TimeStamp aPrevTick) {
    mScheduled = true;
    mNextTick = aPrevTick + mRate;
  }
  mozilla::TimeDuration mRate;
  bool mScheduled = false;
  mozilla::TimeStamp mNextTick;
};

void ExpectOnGrid(const mozilla::TimeStamp& aEpoch,
                  const mozilla::TimeStamp& aTick,
                  const mozilla::TimeStamp& aNow,
                  const mozilla::TimeDuration& aRate) {
  EXPECT_GT(aTick, aNow);
  EXPECT_LE(aTick, aNow + aRate);
  const mozilla::TimeDuration delta =
      aTick >= aEpoch ? (aTick - aEpoch) : (aEpoch - aTick);
  EXPECT_EQ(delta % aRate, mozilla::TimeDuration());
}

}  // namespace

TEST(TestStealthSoftwareVsync, GridAlignmentAfterIdlePauses)
{
  const mozilla::TimeStamp epoch = mozilla::TimeStamp::Now();
  const double ratesMs[] = {1000.0 / 60.0, 1000.0 / 120.0, 1000.0 / 144.0};
  const double idleMs[] = {0.0,   0.1,   5.3,    16.6667, 50.0,
                           250.7, 1500.0, 60000.0, 3600000.0};

  for (double rateMs : ratesMs) {
    const mozilla::TimeDuration rate =
        mozilla::TimeDuration::FromMilliseconds(rateMs);
    for (double pauseMs : idleMs) {
      const mozilla::TimeStamp now =
          epoch + mozilla::TimeDuration::FromMilliseconds(pauseMs);
      const mozilla::TimeStamp tick =
          mozilla::gfx::StealthNextVsyncGridTickUnconditional(epoch, now, rate);
      ExpectOnGrid(epoch, tick, now, rate);
    }
    // Exact grid hits advance strictly to the next grid tick.
    for (int64_t k : {int64_t(0), int64_t(1), int64_t(7), int64_t(1000)}) {
      const mozilla::TimeStamp exact = epoch + rate * k;
      const mozilla::TimeStamp tick =
          mozilla::gfx::StealthNextVsyncGridTickUnconditional(epoch, exact,
                                                              rate);
      EXPECT_EQ(tick, epoch + rate * (k + 1));
    }
    // Timestamps before epoch still land on the continuous grid strictly after now.
    const mozilla::TimeStamp before =
        epoch - mozilla::TimeDuration::FromMilliseconds(rateMs * 2.4);
    const mozilla::TimeStamp beforeTick =
        mozilla::gfx::StealthNextVsyncGridTickUnconditional(epoch, before, rate);
    ExpectOnGrid(epoch, beforeTick, before, rate);
  }
}

TEST(TestStealthSoftwareVsync, DegenerateInputsReturnNow)
{
  const mozilla::TimeStamp now = mozilla::TimeStamp::Now();
  const mozilla::TimeDuration rate =
      mozilla::TimeDuration::FromMilliseconds(16.6667);
  EXPECT_EQ(mozilla::gfx::StealthNextVsyncGridTickUnconditional(
                mozilla::TimeStamp(), now, rate),
            now);
  EXPECT_EQ(mozilla::gfx::StealthNextVsyncGridTickUnconditional(
                now, now, mozilla::TimeDuration()),
            now);
  EXPECT_EQ(mozilla::gfx::StealthNextVsyncGridTickUnconditional(
                now, now, mozilla::TimeDuration::FromMilliseconds(-5.0)),
            now);
}

TEST(TestStealthSoftwareVsync, PrefGatingAndHooksPreserveGridOnEnableAndOverrun)
{
  const int32_t origSeed =
      mozilla::Preferences::GetInt("zoom.stealth.fpp.hw_seed", -1);
  const bool origGridLock =
      mozilla::Preferences::GetBool("zoom.stealth.vsync.grid_lock", true);
  auto restore = mozilla::MakeScopeExit([&] {
    mozilla::Preferences::SetInt("zoom.stealth.fpp.hw_seed", origSeed);
    mozilla::Preferences::SetBool("zoom.stealth.vsync.grid_lock", origGridLock);
  });

  const mozilla::TimeDuration rate =
      mozilla::TimeDuration::FromMilliseconds(1000.0 / 60.0);
  const mozilla::TimeStamp epoch =
      mozilla::TimeStamp::Now() - mozilla::TimeDuration::FromMilliseconds(500.0);
  const mozilla::TimeStamp now =
      epoch + mozilla::TimeDuration::FromMilliseconds(503.2);

  // Engine off -> returns now verbatim, hooks are no-ops.
  mozilla::Preferences::SetInt("zoom.stealth.fpp.hw_seed", -1);
  mozilla::Preferences::SetBool("zoom.stealth.vsync.grid_lock", true);
  EXPECT_EQ(mozilla::gfx::StealthNextVsyncGridTick(epoch, now, rate), now);
  {
    FakeVsyncSource source(rate);
    EXPECT_FALSE(mozilla::gfx::StealthScheduleFirstVsyncOnGrid(&source, epoch));
    EXPECT_FALSE(source.mScheduled);
  }

  // Engine on, pref false -> returns now verbatim, hooks are no-ops.
  mozilla::Preferences::SetInt("zoom.stealth.fpp.hw_seed", 42);
  mozilla::Preferences::SetBool("zoom.stealth.vsync.grid_lock", false);
  EXPECT_EQ(mozilla::gfx::StealthNextVsyncGridTick(epoch, now, rate), now);
  {
    mozilla::TimeStamp nextVsync = now;
    mozilla::TimeDuration delay = mozilla::TimeDuration::FromMilliseconds(0);
    mozilla::gfx::StealthSnapOverrunVsyncToGrid(epoch, rate, nextVsync, delay);
    EXPECT_EQ(nextVsync, now);
    EXPECT_EQ(delay, mozilla::TimeDuration());
  }

  // Engine on, pref true -> EnableVsync and overrun snap onto the exact grid.
  mozilla::Preferences::SetBool("zoom.stealth.vsync.grid_lock", true);
  const mozilla::TimeStamp gated =
      mozilla::gfx::StealthNextVsyncGridTick(epoch, now, rate);
  ExpectOnGrid(epoch, gated, now, rate);

  {
    FakeVsyncSource source(rate);
    const mozilla::TimeStamp before = mozilla::TimeStamp::Now();
    EXPECT_TRUE(mozilla::gfx::StealthScheduleFirstVsyncOnGrid(&source, epoch));
    EXPECT_TRUE(source.mScheduled);
    EXPECT_GT(source.mNextTick, before);
    EXPECT_EQ((source.mNextTick - epoch) % rate, mozilla::TimeDuration());
  }

  {
    const mozilla::TimeStamp before = mozilla::TimeStamp::Now();
    mozilla::TimeStamp nextVsync = before;
    mozilla::TimeDuration delay = mozilla::TimeDuration();
    mozilla::gfx::StealthSnapOverrunVsyncToGrid(epoch, rate, nextVsync, delay);
    EXPECT_GT(nextVsync, before);
    EXPECT_GT(delay, mozilla::TimeDuration());
    EXPECT_LE(delay, rate);
    EXPECT_EQ((nextVsync - epoch) % rate, mozilla::TimeDuration());
  }
}
