/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include <stdint.h>
#include <string.h>

#include "AudioSinkWrapper.h"
#include "CubebUtils.h"
#include "MediaData.h"
#include "MediaSinkTestUtils.h"
#include "MockCubeb.h"
#include "StealthAudioContextValues.h"
#include "TimeUnits.h"
#include "gtest/gtest.h"
#include "mozilla/Preferences.h"
#include "mozilla/SpinEventLoopUntil.h"
#include "mozilla/gtest/ScopedPrefSetter.h"
#include "nsThreadUtils.h"
#include "prinrval.h"
#include "prthread.h"

using namespace mozilla;

namespace {

constexpr char kLatencyFramesPref[] = "zoom.stealth.audio.output_latency_frames";
constexpr char kLatencyMsPref[] = "zoom.stealth.audio.output_latency_ms";
constexpr char kMaxChannelsPref[] = "zoom.stealth.audio.max_channel_count";
constexpr char kHeadlessFallbackPref[] =
    "zoom.stealth.audio.headless_sink_fallback";

uint64_t DoubleBits(double aVal) {
  uint64_t bits = 0;
  memcpy(&bits, &aVal, sizeof(bits));
  return bits;
}

class ScopedIntPref {
 public:
  ScopedIntPref(const char* aName, int32_t aVal)
      : mName(aName), mOld(Preferences::GetInt(aName, 0)) {
    Preferences::SetInt(aName, aVal);
  }
  ~ScopedIntPref() { Preferences::SetInt(mName, mOld); }

 private:
  const char* mName;
  int32_t mOld;
};

}  // namespace

TEST(StealthAudioContextValues, OutputLatencyFramesExact)
{
  ScopedIntPref msPref(kLatencyMsPref, -1);
  struct Case {
    int32_t mFrames;
    uint32_t mSampleRate;
  };
  const Case cases[] = {
      {480, 48000},
      {512, 48000},
      {512, 44100},
      {1024, 48000},
      {441, 44100},
      {960, 96000},
  };
  for (const Case& c : cases) {
    ScopedIntPref framesPref(kLatencyFramesPref, c.mFrames);
    double out = -1.0;
    EXPECT_TRUE(StealthAudioOutputLatency(c.mSampleRate, &out));
    const double expected = double(c.mFrames) / double(c.mSampleRate);
    EXPECT_EQ(DoubleBits(out), DoubleBits(expected))
        << "frames=" << c.mFrames << " sampleRate=" << c.mSampleRate;
  }
}

TEST(StealthAudioContextValues, OutputLatencyFramesOverridesMs)
{
  ScopedIntPref framesPref(kLatencyFramesPref, 512);
  ScopedIntPref msPref(kLatencyMsPref, 40);
  double out = -1.0;
  EXPECT_TRUE(StealthAudioOutputLatency(48000, &out));
  EXPECT_EQ(DoubleBits(out), DoubleBits(512.0 / 48000.0));
}

TEST(StealthAudioContextValues, OutputLatencyFallsBackToMs)
{
  ScopedIntPref msPref(kLatencyMsPref, 25);
  {
    ScopedIntPref framesPref(kLatencyFramesPref, 0);
    double out = -1.0;
    EXPECT_TRUE(StealthAudioOutputLatency(48000, &out));
    EXPECT_EQ(DoubleBits(out), DoubleBits(0.025));
  }
  {
    ScopedIntPref framesPref(kLatencyFramesPref, -1);
    double out = -1.0;
    EXPECT_TRUE(StealthAudioOutputLatency(44100, &out));
    EXPECT_EQ(DoubleBits(out), DoubleBits(0.025));
  }
  {
    // Zero sample rate cannot divide; fall back to output_latency_ms.
    ScopedIntPref framesPref(kLatencyFramesPref, 512);
    double out = -1.0;
    EXPECT_TRUE(StealthAudioOutputLatency(0, &out));
    EXPECT_EQ(DoubleBits(out), DoubleBits(0.025));
  }
}

TEST(StealthAudioContextValues, OutputLatencyUnsetReturnsFalse)
{
  ScopedIntPref framesPref(kLatencyFramesPref, 0);
  ScopedIntPref msPref(kLatencyMsPref, -1);
  double out = 123.0;
  EXPECT_FALSE(StealthAudioOutputLatency(48000, &out));
  EXPECT_EQ(out, 123.0);
}

TEST(StealthAudioContextValues, MaxChannelCountPref)
{
  {
    ScopedIntPref chPref(kMaxChannelsPref, 6);
    uint32_t ch = 0;
    EXPECT_TRUE(StealthAudioMaxChannelCount(&ch));
    EXPECT_EQ(ch, 6u);
  }
  {
    ScopedIntPref chPref(kMaxChannelsPref, -1);
    uint32_t ch = 99;
    EXPECT_FALSE(StealthAudioMaxChannelCount(&ch));
    EXPECT_EQ(ch, 99u);
  }
}

TEST(StealthHeadlessAudio, SyncInitFailureFallsBackToSystemClock)
{
  ScopedPrefSetter fallbackPref(kHeadlessFallbackPref, true);

  MockCubeb* cubeb = new MockCubeb();
  CubebUtils::ForceSetCubebContext(cubeb->AsCubebContext());
  cubeb->ForceStreamInitError();

  MediaQueue<AudioData> audioQueue;
  MediaInfo info;
  info.EnableAudio();

  // 50ms of audio so the silent SystemClock drain finishes promptly.
  const uint32_t rate = info.mAudio.mRate;
  const uint32_t channels = info.mAudio.mChannels;
  const uint32_t frames = rate / 20;
  AlignedAudioBuffer samples(frames * channels);
  audioQueue.Push(new AudioData(0, media::TimeUnit::Zero(), std::move(samples),
                                channels, rate));
  audioQueue.Finish();

  RefPtr wrapper = MakeAudioSinkWrapper(audioQueue, info, /*volume*/ 1.0);
  nsresult rv = wrapper->Start(media::TimeUnit::Zero(), info);
  ASSERT_EQ(rv, NS_OK);

  bool settled = false;
  bool resolved = false;
  wrapper->OnEnded(TrackInfo::kAudioTrack)
      ->Then(
          AbstractThread::GetCurrent(), __func__,
          [&](bool) {
            settled = true;
            resolved = true;
          },
          [&](nsresult) {
            settled = true;
            resolved = false;
          });

  // Poll GetPosition() until the SystemClock advances past the 50ms packet
  // and resolves mEndedPromiseHolder cleanly.
  media::TimeUnit lastPos = media::TimeUnit::Zero();
  for (int i = 0; i < 40 && !settled; ++i) {
    PR_Sleep(PR_MillisecondsToInterval(15));
    lastPos = wrapper->GetPosition();
    NS_ProcessPendingEvents(NS_GetCurrentThread());
  }

  EXPECT_GT(lastPos.ToSeconds(), 0.0);
  EXPECT_TRUE(settled);
  EXPECT_TRUE(resolved);

  wrapper->Stop();
  wrapper->Shutdown();
}

TEST(StealthHeadlessAudio, SyncInitFailureRejectsWhenPrefDisabled)
{
  ScopedPrefSetter fallbackPref(kHeadlessFallbackPref, false);

  MockCubeb* cubeb = new MockCubeb();
  CubebUtils::ForceSetCubebContext(cubeb->AsCubebContext());
  cubeb->ForceStreamInitError();

  MediaQueue<AudioData> audioQueue;
  MediaInfo info;
  info.EnableAudio();

  RefPtr wrapper = MakeAudioSinkWrapper(audioQueue, info, /*volume*/ 1.0);
  nsresult rv = wrapper->Start(media::TimeUnit::Zero(), info);
  EXPECT_TRUE(NS_FAILED(rv));

  bool settled = false;
  bool rejected = false;
  wrapper->OnEnded(TrackInfo::kAudioTrack)
      ->Then(
          AbstractThread::GetCurrent(), __func__,
          [&](bool) {
            settled = true;
            rejected = false;
          },
          [&](nsresult) {
            settled = true;
            rejected = true;
          });
  SpinEventLoopUntil("headless audio disabled rejection"_ns,
                     [&] { return settled; });
  EXPECT_TRUE(rejected);

  wrapper->Stop();
  wrapper->Shutdown();
}

TEST(StealthHeadlessAudio, AsyncInitFailureFallsBackToSystemClock)
{
  ScopedPrefSetter fallbackPref(kHeadlessFallbackPref, true);

  MockCubeb* cubeb = new MockCubeb();
  CubebUtils::ForceSetCubebContext(cubeb->AsCubebContext());
  cubeb->ForceStreamInitError();

  MediaQueue<AudioData> audioQueue;
  MediaInfo info;
  info.EnableAudio();

  const uint32_t rate = info.mAudio.mRate;
  const uint32_t channels = info.mAudio.mChannels;
  const uint32_t frames = rate / 20;
  AlignedAudioBuffer samples(frames * channels);
  audioQueue.Push(new AudioData(0, media::TimeUnit::Zero(), std::move(samples),
                                channels, rate));
  audioQueue.Finish();

  // Start muted so unmuting triggers MaybeAsyncCreateAudioSink.
  RefPtr wrapper = MakeAudioSinkWrapper(audioQueue, info, /*volume*/ 0.0);
  ASSERT_EQ(wrapper->Start(media::TimeUnit::Zero(), info), NS_OK);

  bool settled = false;
  bool resolved = false;
  wrapper->OnEnded(TrackInfo::kAudioTrack)
      ->Then(
          AbstractThread::GetCurrent(), __func__,
          [&](bool) {
            settled = true;
            resolved = true;
          },
          [&](nsresult) {
            settled = true;
            resolved = false;
          });

  wrapper->SetVolume(1.0);
  for (int i = 0; i < 40 && !settled; ++i) {
    PR_Sleep(PR_MillisecondsToInterval(15));
    (void)wrapper->GetPosition();
    NS_ProcessPendingEvents(NS_GetCurrentThread());
  }

  EXPECT_TRUE(settled);
  EXPECT_TRUE(resolved);

  wrapper->Stop();
  wrapper->Shutdown();
}
