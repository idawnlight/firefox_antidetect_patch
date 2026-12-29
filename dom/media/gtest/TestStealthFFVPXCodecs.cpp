/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#if defined(XP_LINUX) && defined(__x86_64__) && !defined(MOZ_WIDGET_ANDROID)

#  include "FFVPXRuntimeLinker.h"
#  include "H264.h"
#  include "ImageContainer.h"
#  include "MP4Demuxer.h"
#  include "MediaInfo.h"
#  include "MockMediaResource.h"
#  include "PDMFactory.h"
#  include "PlatformDecoderModule.h"
#  include "gfxPlatform.h"
#  include "gtest/gtest.h"
#  include "mozilla/ScopeExit.h"
#  include "mozilla/SharedThreadPool.h"
#  include "mozilla/TaskQueue.h"
#  include "mozilla/gtest/ScopedPrefSetter.h"
#  include "mozilla/gtest/WaitFor.h"

using namespace mozilla;

TEST(StealthFFVPXCodecs, SupportsBundledH264AndAACSoftwareDecode)
{
  gfxPlatform::GetPlatform();
  ASSERT_TRUE(FFVPXRuntimeLinker::Init());

  RefPtr<PlatformDecoderModule> pdm = FFVPXRuntimeLinker::CreateDecoder();
  ASSERT_NE(pdm, nullptr);
  EXPECT_STREQ(pdm->Name(), "FFmpeg(FFVPX)");

  const media::DecodeSupportSet h264Support =
      pdm->SupportsMimeType("video/avc"_ns, nullptr);
  EXPECT_TRUE(h264Support.contains(media::DecodeSupport::SoftwareDecode));

  const media::DecodeSupportSet aacSupport =
      pdm->SupportsMimeType("audio/mp4a-latm"_ns, nullptr);
  EXPECT_TRUE(aacSupport.contains(media::DecodeSupport::SoftwareDecode));
}

TEST(StealthFFVPXCodecs, InitializesBundledH264SoftwareDecoder)
{
  gfxPlatform::GetPlatform();
  ASSERT_TRUE(FFVPXRuntimeLinker::Init());
  // Disable system FFmpeg and OpenH264 so only bundled FFVPX can serve H.264.
  ScopedPrefSetter prefs({
      {"media.ffmpeg.enabled", false},
      {"media.gmp-gmpopenh264.enabled", false},
  });
  RefPtr<PDMFactory> factory = MakeRefPtr<PDMFactory>();

  const gfx::IntSize size(320, 240);
  VideoInfo videoInfo(size);
  videoInfo.mMimeType = "video/avc"_ns;
  videoInfo.mExtraData = H264::CreateExtraData(
      H264_PROFILE::H264_PROFILE_BASE, 0, H264_LEVEL::H264_LEVEL_3_1, size);

  CreateDecoderParams params(videoInfo);
  params.mOptions += CreateDecoderParams::Option::HardwareDecoderNotAllowed;

  auto created = WaitFor(factory->CreateDecoder(params));
  ASSERT_TRUE(created.isOk());
  RefPtr<MediaDataDecoder> decoder = created.unwrap();
  ASSERT_NE(decoder, nullptr);

  auto initResult = WaitFor(decoder->Init());
  ASSERT_TRUE(initResult.isOk());
  EXPECT_EQ(initResult.unwrap(), TrackInfo::kVideoTrack);

  WaitForResolve(decoder->Shutdown());
}

TEST(StealthFFVPXCodecs, InitializesBundledAACSoftwareDecoder)
{
  gfxPlatform::GetPlatform();
  ASSERT_TRUE(FFVPXRuntimeLinker::Init());
  // Disable system FFmpeg so only bundled FFVPX can serve AAC.
  ScopedPrefSetter prefs({
      {"media.ffmpeg.enabled", false},
  });
  RefPtr<PDMFactory> factory = MakeRefPtr<PDMFactory>();

  AudioInfo audioInfo;
  audioInfo.mMimeType = "audio/mp4a-latm"_ns;
  audioInfo.mRate = 48000;
  audioInfo.mChannels = 2;
  audioInfo.mBitDepth = 16;
  // MPEG-4 AudioSpecificConfig for AAC-LC, 48000 Hz, 2 channels (0x11, 0x90).
  RefPtr<MediaByteBuffer> asc = new MediaByteBuffer();
  asc->AppendElement(0x11);
  asc->AppendElement(0x90);
  AacCodecSpecificData aacData;
  aacData.mEsDescriptorBinaryBlob = asc;
  aacData.mDecoderConfigDescriptorBinaryBlob = asc;
  audioInfo.mCodecSpecificConfig = AudioCodecSpecificVariant{aacData};

  auto created = WaitFor(factory->CreateDecoder(CreateDecoderParams(audioInfo)));
  ASSERT_TRUE(created.isOk());
  RefPtr<MediaDataDecoder> decoder = created.unwrap();
  ASSERT_NE(decoder, nullptr);

  auto initResult = WaitFor(decoder->Init());
  ASSERT_TRUE(initResult.isOk());
  EXPECT_EQ(initResult.unwrap(), TrackInfo::kAudioTrack);

  WaitForResolve(decoder->Shutdown());
}

TEST(StealthFFVPXCodecs, DecodesRealH264AndAACFromMP4)
{
  gfxPlatform::GetPlatform();
  ASSERT_TRUE(FFVPXRuntimeLinker::Init());

  RefPtr<MockMediaResource> resource = new MockMediaResource("gizmo.mp4");
  ASSERT_EQ(resource->Open(), NS_OK);

  RefPtr<MP4Demuxer> demuxer = new MP4Demuxer(resource);
  RefPtr<TaskQueue> taskQueue = TaskQueue::Create(
      GetMediaThreadPool(MediaThreadType::SUPERVISOR), "TestStealthFFVPX");
  auto shutdownQueue = MakeScopeExit([&] {
    taskQueue->BeginShutdown();
    taskQueue->AwaitShutdownAndIdle();
  });

  WaitForResolve(
      InvokeAsync(taskQueue, __func__, [demuxer] { return demuxer->Init(); }));

  // Force bundled FFVPX software decoding only (no system FFmpeg, no OpenH264).
  ScopedPrefSetter prefs({
      {"media.ffmpeg.enabled", false},
      {"media.gmp-gmpopenh264.enabled", false},
      {"media.gpu-process-decoder", false},
      {"media.rdd-process.enabled", false},
      {"media.utility-process.enabled", false},
      {"media.prefer-non-ffvpx", false},
  });
  RefPtr<PDMFactory> factory = MakeRefPtr<PDMFactory>();

  // 1. Decode H.264 video track from gizmo.mp4.
  {
    RefPtr<MediaTrackDemuxer> vTrack =
        demuxer->GetTrackDemuxer(TrackInfo::kVideoTrack, 0);
    ASSERT_NE(vTrack, nullptr);
    UniquePtr<TrackInfo> vInfo = vTrack->GetInfo();
    ASSERT_NE(vInfo, nullptr);
    ASSERT_NE(vInfo->GetAsVideoInfo(), nullptr);
    EXPECT_EQ(vInfo->mMimeType, "video/avc"_ns);

    auto samples = WaitFor(InvokeAsync(
        taskQueue, __func__, [vTrack] { return vTrack->GetSamples(5); }));
    ASSERT_TRUE(samples.isOk());
    ASSERT_FALSE(samples.inspect()->GetSamples().IsEmpty());

    RefPtr<layers::ImageContainer> imageContainer =
        MakeRefPtr<layers::ImageContainer>(
            layers::ImageUsageType::VideoFrameContainer,
            layers::ImageContainer::ASYNCHRONOUS);
    CreateDecoderParams params(
        *vInfo->GetAsVideoInfo(), imageContainer.get(),
        CreateDecoderParams::WrapperSet({/* No wrapper */}));
    params.mOptions += CreateDecoderParams::Option::HardwareDecoderNotAllowed;

    auto created = WaitFor(factory->CreateDecoder(params));
    ASSERT_TRUE(created.isOk());
    RefPtr<MediaDataDecoder> decoder = created.unwrap();
    EXPECT_EQ(decoder->GetDescriptionName(), "ffvpx video decoder"_ns);
    auto shutdownDec =
        MakeScopeExit([&] { WaitForResolve(decoder->Shutdown()); });

    ASSERT_TRUE(WaitFor(decoder->Init()).isOk());

    size_t decodedFrames = 0;
    for (const auto& sample : samples.inspect()->GetSamples()) {
      auto res = WaitFor(decoder->Decode(sample.get()));
      ASSERT_TRUE(res.isOk());
      decodedFrames += res.inspect().Length();
    }
    auto drained = WaitFor(decoder->Drain());
    ASSERT_TRUE(drained.isOk());
    decodedFrames += drained.inspect().Length();
    EXPECT_GT(decodedFrames, 0u);
  }

  // 2. Decode AAC audio track from gizmo.mp4.
  {
    RefPtr<MediaTrackDemuxer> aTrack =
        demuxer->GetTrackDemuxer(TrackInfo::kAudioTrack, 0);
    ASSERT_NE(aTrack, nullptr);
    UniquePtr<TrackInfo> aInfo = aTrack->GetInfo();
    ASSERT_NE(aInfo, nullptr);
    ASSERT_NE(aInfo->GetAsAudioInfo(), nullptr);
    EXPECT_EQ(aInfo->mMimeType, "audio/mp4a-latm"_ns);

    auto samples = WaitFor(InvokeAsync(
        taskQueue, __func__, [aTrack] { return aTrack->GetSamples(5); }));
    ASSERT_TRUE(samples.isOk());
    ASSERT_FALSE(samples.inspect()->GetSamples().IsEmpty());

    auto created = WaitFor(factory->CreateDecoder(CreateDecoderParams(
        *aInfo->GetAsAudioInfo(),
        CreateDecoderParams::WrapperSet({/* No wrapper */}))));
    ASSERT_TRUE(created.isOk());
    RefPtr<MediaDataDecoder> decoder = created.unwrap();
    EXPECT_EQ(decoder->GetDescriptionName(), "ffvpx audio decoder"_ns);
    auto shutdownDec =
        MakeScopeExit([&] { WaitForResolve(decoder->Shutdown()); });

    ASSERT_TRUE(WaitFor(decoder->Init()).isOk());

    size_t decodedSamples = 0;
    for (const auto& sample : samples.inspect()->GetSamples()) {
      auto res = WaitFor(decoder->Decode(sample.get()));
      ASSERT_TRUE(res.isOk());
      for (const auto& data : res.inspect()) {
        decodedSamples += data->As<AudioData>()->Frames();
      }
    }
    auto drained = WaitFor(decoder->Drain());
    ASSERT_TRUE(drained.isOk());
    for (const auto& data : drained.inspect()) {
      decodedSamples += data->As<AudioData>()->Frames();
    }
    EXPECT_GT(decodedSamples, 0u);
  }
}

#endif  // defined(XP_LINUX) && defined(__x86_64__) && !defined(MOZ_WIDGET_ANDROID)
