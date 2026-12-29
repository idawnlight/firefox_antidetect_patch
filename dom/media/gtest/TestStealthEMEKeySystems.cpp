/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "gtest/gtest.h"
#include "mozilla/KeySystemConfig.h"
#include "mozilla/Preferences.h"
#include "mozilla/SpinEventLoopUntil.h"
#include "mozilla/StealthEMEKeySystems.h"
#include "mozilla/dom/KeySystemNames.h"
#include "mozilla/dom/MediaKeySystemAccess.h"
#include "mozilla/dom/MediaKeySystemAccessBinding.h"
#include "mozilla/dom/MediaKeySystemAccessManager.h"

using namespace mozilla;

namespace {

constexpr char kDeclaredKeySystemsPref[] =
    "zoom.stealth.eme.declared_key_systems";

constexpr char kAllPlayReady[] =
    "com.microsoft.playready.recommendation,"
    "com.microsoft.playready.recommendation.3000,"
    "com.microsoft.playready.recommendation.3000.clearlead";

class ScopedCStringPref {
 public:
  ScopedCStringPref(const char* aName, const nsACString& aVal)
      : mName(aName) {
    Preferences::GetCString(aName, mOld);
    Preferences::SetCString(aName, aVal);
  }
  ~ScopedCStringPref() { Preferences::SetCString(mName, mOld); }

 private:
  const char* mName;
  nsCString mOld;
};

dom::MediaKeySystemConfiguration MakeCandidate(
    const nsTArray<nsString>& aInitDataTypes,
    const nsTArray<std::pair<nsString, nsString>>& aVideoCaps,
    const nsTArray<std::pair<nsString, nsString>>& aAudioCaps) {
  dom::MediaKeySystemConfiguration cfg;
  for (const auto& idt : aInitDataTypes) {
    (void)cfg.mInitDataTypes.AppendElement(idt, fallible);
  }
  for (const auto& [mime, rob] : aVideoCaps) {
    auto* cap = cfg.mVideoCapabilities.AppendElement(fallible);
    MOZ_RELEASE_ASSERT(cap);
    cap->mContentType = mime;
    cap->mRobustness = rob;
  }
  for (const auto& [mime, rob] : aAudioCaps) {
    auto* cap = cfg.mAudioCapabilities.AppendElement(fallible);
    MOZ_RELEASE_ASSERT(cap);
    cap->mContentType = mime;
    cap->mRobustness = rob;
  }
  return cfg;
}

bool RunGetSupportedConfig(const nsAString& aKeySystem,
                           const dom::MediaKeySystemConfiguration& aCandidate,
                           dom::MediaKeySystemConfiguration* aOutConfig = nullptr) {
  dom::Sequence<dom::MediaKeySystemConfiguration> configs;
  (void)configs.AppendElement(aCandidate, fallible);
  dom::MediaKeySystemAccessRequest request(aKeySystem, configs);

  bool done = false;
  bool ok = false;
  dom::MediaKeySystemAccess::GetSupportedConfig(&request, false, nullptr)
      ->Then(
          GetMainThreadSerialEventTarget(), __func__,
          [&](const KeySystemConfig::KeySystemConfigPromise::
                  ResolveOrRejectValue& aVal) {
            if (aVal.IsResolve()) {
              ok = true;
              if (aOutConfig) {
                *aOutConfig = aVal.ResolveValue();
              }
            }
            done = true;
          });
  SpinEventLoopUntil("Wait for EME GetSupportedConfig"_ns, [&] { return done; });
  return ok;
}

}  // namespace

TEST(StealthEMEKeySystems, PrefParsingAndCaseSensitivity)
{
  {
    ScopedCStringPref pref(kDeclaredKeySystemsPref, ""_ns);
    EXPECT_FALSE(StealthHasDeclaredKeySystems());
    EXPECT_FALSE(
        StealthIsDeclaredKeySystem(NS_ConvertUTF8toUTF16(kPlayReadyKeySystemName)));
  }

  ScopedCStringPref pref(
      kDeclaredKeySystemsPref,
      " com.microsoft.playready.recommendation , , "
      "com.microsoft.playready.recommendation.3000 "_ns);
  EXPECT_TRUE(StealthHasDeclaredKeySystems());
  EXPECT_TRUE(StealthIsDeclaredKeySystem(
      NS_ConvertUTF8toUTF16(kPlayReadyKeySystemName)));
  EXPECT_TRUE(StealthIsDeclaredKeySystem(
      NS_ConvertUTF8toUTF16(kPlayReadyKeySystemHardware)));
  EXPECT_FALSE(StealthIsDeclaredKeySystem(
      NS_ConvertUTF8toUTF16(kPlayReadyHardwareClearLeadKeySystemName)));
  // EME key system matching is case-sensitive.
  EXPECT_FALSE(
      StealthIsDeclaredKeySystem(u"COM.MICROSOFT.PLAYREADY.RECOMMENDATION"_ns));
  EXPECT_FALSE(StealthIsDeclaredKeySystem(u""_ns));
}

TEST(StealthEMEKeySystems, BuildConfigMatchesRetailWindowsPlayReady)
{
  ScopedCStringPref pref(kDeclaredKeySystemsPref, nsCString(kAllPlayReady));

  // Base PlayReady (.recommendation): robustness 150 and 2000.
  KeySystemConfig baseCfg;
  ASSERT_TRUE(StealthBuildDeclaredKeySystemConfig(
      NS_ConvertUTF8toUTF16(kPlayReadyKeySystemName), baseCfg));
  EXPECT_EQ(baseCfg.mKeySystem, NS_ConvertUTF8toUTF16(kPlayReadyKeySystemName));
  EXPECT_TRUE(baseCfg.mInitDataTypes.Contains(u"cenc"_ns));
  EXPECT_TRUE(baseCfg.mInitDataTypes.Contains(u"keyids"_ns));
  EXPECT_FALSE(baseCfg.mInitDataTypes.Contains(u"webm"_ns));
  EXPECT_EQ(baseCfg.mPersistentState, KeySystemConfig::Requirement::Optional);
  EXPECT_EQ(baseCfg.mDistinctiveIdentifier,
            KeySystemConfig::Requirement::Optional);
  EXPECT_TRUE(
      baseCfg.mSessionTypes.Contains(KeySystemConfig::SessionType::Temporary));
  EXPECT_TRUE(baseCfg.mSessionTypes.Contains(
      KeySystemConfig::SessionType::PersistentLicense));
  EXPECT_TRUE(baseCfg.mVideoRobustness.Contains(u"150"_ns));
  EXPECT_TRUE(baseCfg.mVideoRobustness.Contains(u"2000"_ns));
  EXPECT_FALSE(baseCfg.mVideoRobustness.Contains(u"3000"_ns));
  EXPECT_TRUE(baseCfg.mAudioRobustness.Contains(u"150"_ns));
  EXPECT_TRUE(baseCfg.mAudioRobustness.Contains(u"2000"_ns));
  EXPECT_TRUE(baseCfg.mMP4.DecryptsAndDecodes(KeySystemConfig::EME_CODEC_H264,
                                              Some(CryptoScheme::Cenc)));
  EXPECT_TRUE(baseCfg.mMP4.DecryptsAndDecodes(KeySystemConfig::EME_CODEC_HEVC,
                                              Some(CryptoScheme::Cbcs)));
  EXPECT_TRUE(baseCfg.mMP4.DecryptsAndDecodes(KeySystemConfig::EME_CODEC_VP9,
                                              Some(CryptoScheme::Cenc)));
  EXPECT_TRUE(baseCfg.mMP4.DecryptsAndDecodes(KeySystemConfig::EME_CODEC_AV1,
                                              Some(CryptoScheme::Cenc)));
  EXPECT_TRUE(baseCfg.mMP4.DecryptsAndDecodes(KeySystemConfig::EME_CODEC_AAC,
                                              Some(CryptoScheme::Cenc)));
  EXPECT_TRUE(baseCfg.mMP4.DecryptsAndDecodes(KeySystemConfig::EME_CODEC_OPUS,
                                              Some(CryptoScheme::Cenc)));
  EXPECT_TRUE(baseCfg.mMP4.DecryptsAndDecodes(KeySystemConfig::EME_CODEC_FLAC,
                                              Some(CryptoScheme::Cenc)));
  EXPECT_FALSE(baseCfg.mMP4.DecryptsAndDecodes(KeySystemConfig::EME_CODEC_VP8));
  EXPECT_FALSE(baseCfg.mWebM.IsSupported());

  // Hardware PlayReady (.3000 and .3000.clearlead): robustness 3000 only.
  for (const char* hwName :
       {kPlayReadyKeySystemHardware, kPlayReadyHardwareClearLeadKeySystemName}) {
    KeySystemConfig hwCfg;
    ASSERT_TRUE(StealthBuildDeclaredKeySystemConfig(
        NS_ConvertUTF8toUTF16(hwName), hwCfg));
    EXPECT_TRUE(hwCfg.mVideoRobustness.Contains(u"3000"_ns));
    EXPECT_FALSE(hwCfg.mVideoRobustness.Contains(u"2000"_ns));
    EXPECT_FALSE(hwCfg.mVideoRobustness.Contains(u"150"_ns));
    EXPECT_TRUE(hwCfg.mAudioRobustness.Contains(u"3000"_ns));
  }
}

TEST(StealthEMEKeySystems, SupportsAndStatus)
{
  const nsString pr = NS_ConvertUTF8toUTF16(kPlayReadyKeySystemName);
  dom::Sequence<dom::MediaKeySystemConfiguration> emptyConfigs;
  dom::MediaKeySystemAccessRequest req(pr, emptyConfigs);
  nsAutoCString msg;

  {
    ScopedCStringPref pref(kDeclaredKeySystemsPref, ""_ns);
    EXPECT_FALSE(KeySystemConfig::Supports(pr));
    EXPECT_EQ(dom::MediaKeySystemAccess::GetKeySystemStatus(req, msg),
              dom::MediaKeySystemStatus::Cdm_not_supported);
  }

  {
    ScopedCStringPref pref(kDeclaredKeySystemsPref, nsCString(kAllPlayReady));
    EXPECT_TRUE(KeySystemConfig::Supports(pr));
    EXPECT_EQ(dom::MediaKeySystemAccess::GetKeySystemStatus(req, msg),
              dom::MediaKeySystemStatus::Available);
  }
}

TEST(StealthEMEKeySystems, GetSupportedConfigAcceptsValidPlayReady)
{
  ScopedCStringPref pref(kDeclaredKeySystemsPref, nsCString(kAllPlayReady));

  // .recommendation with H.264, HEVC (hvc1 & hev1), VP9, AV1 + AAC, Opus, FLAC
  // and initDataTypes intersection (webm dropped, cenc & keyids kept).
  dom::MediaKeySystemConfiguration cand = MakeCandidate(
      {u"cenc"_ns, u"webm"_ns, u"keyids"_ns},
      {
          {u"video/mp4; codecs=\"avc1.42E01E\""_ns, u"2000"_ns},
          {u"video/mp4; codecs=\"hvc1.1.6.L93.B0\""_ns, u"150"_ns},
          {u"video/mp4; codecs=\"hev1.1.6.L93.B0\""_ns, u"2000"_ns},
          {u"video/mp4; codecs=\"vp09.00.10.08\""_ns, u"2000"_ns},
          {u"video/mp4; codecs=\"av01.0.04M.08\""_ns, u"2000"_ns},
      },
      {
          {u"audio/mp4; codecs=\"mp4a.40.2\""_ns, u"2000"_ns},
          {u"audio/mp4; codecs=\"opus\""_ns, u"150"_ns},
          {u"audio/mp4; codecs=\"flac\""_ns, u""_ns},
      });
  dom::MediaKeySystemConfiguration out;
  ASSERT_TRUE(RunGetSupportedConfig(
      NS_ConvertUTF8toUTF16(kPlayReadyKeySystemName), cand, &out));
  ASSERT_EQ(out.mInitDataTypes.Length(), 2u);
  EXPECT_EQ(out.mInitDataTypes[0], u"cenc"_ns);
  EXPECT_EQ(out.mInitDataTypes[1], u"keyids"_ns);
  EXPECT_EQ(out.mVideoCapabilities.Length(), 5u);
  EXPECT_EQ(out.mAudioCapabilities.Length(), 3u);

  // .3000 and .3000.clearlead with robustness "3000".
  dom::MediaKeySystemConfiguration sl3000 = MakeCandidate(
      {u"cenc"_ns},
      {{u"video/mp4; codecs=\"avc1.640028\""_ns, u"3000"_ns},
       {u"video/mp4; codecs=\"hvc1.1.6.L93.B0\""_ns, u"3000"_ns}},
      {{u"audio/mp4; codecs=\"mp4a.40.2\""_ns, u"3000"_ns}});
  EXPECT_TRUE(RunGetSupportedConfig(
      NS_ConvertUTF8toUTF16(kPlayReadyKeySystemHardware), sl3000));
  EXPECT_TRUE(RunGetSupportedConfig(
      NS_ConvertUTF8toUTF16(kPlayReadyHardwareClearLeadKeySystemName), sl3000));
}

TEST(StealthEMEKeySystems, GetSupportedConfigRejectsInvalidRobustnessAndCodecs)
{
  ScopedCStringPref pref(kDeclaredKeySystemsPref, nsCString(kAllPlayReady));
  const nsString pr = NS_ConvertUTF8toUTF16(kPlayReadyKeySystemName);
  const nsString pr3000 = NS_ConvertUTF8toUTF16(kPlayReadyKeySystemHardware);
  const nsString prClearLead =
      NS_ConvertUTF8toUTF16(kPlayReadyHardwareClearLeadKeySystemName);

  // Invalid robustness on .recommendation.
  EXPECT_FALSE(RunGetSupportedConfig(
      pr, MakeCandidate({u"cenc"_ns},
                        {{u"video/mp4; codecs=\"avc1.42E01E\""_ns, u"3000"_ns}},
                        {})));
  EXPECT_FALSE(RunGetSupportedConfig(
      pr, MakeCandidate(
              {u"cenc"_ns},
              {{u"video/mp4; codecs=\"avc1.42E01E\""_ns, u"SW_SECURE_CRYPTO"_ns}},
              {})));

  // Invalid robustness on .3000 / .3000.clearlead.
  EXPECT_FALSE(RunGetSupportedConfig(
      pr3000, MakeCandidate(
                  {u"cenc"_ns},
                  {{u"video/mp4; codecs=\"avc1.42E01E\""_ns, u"2000"_ns}}, {})));
  EXPECT_FALSE(RunGetSupportedConfig(
      prClearLead,
      MakeCandidate({u"cenc"_ns},
                    {{u"video/mp4; codecs=\"avc1.42E01E\""_ns, u"150"_ns}},
                    {})));

  // Unsupported container / codecs.
  EXPECT_FALSE(RunGetSupportedConfig(
      pr, MakeCandidate({u"cenc"_ns},
                        {{u"video/webm; codecs=\"vp9\""_ns, u"2000"_ns}}, {})));
  EXPECT_FALSE(RunGetSupportedConfig(
      pr, MakeCandidate({u"cenc"_ns},
                        {{u"video/mp4; codecs=\"vp8\""_ns, u"2000"_ns}}, {})));
  EXPECT_FALSE(RunGetSupportedConfig(
      pr, MakeCandidate({u"cenc"_ns}, {},
                        {{u"audio/mp4; codecs=\"vorbis\""_ns, u"2000"_ns}})));
  EXPECT_FALSE(RunGetSupportedConfig(
      pr, MakeCandidate({u"cenc"_ns},
                        {{u"video/mp4; codecs=\"avc1.6E4028\""_ns, u"2000"_ns}},
                        {})));
  EXPECT_FALSE(RunGetSupportedConfig(
      pr, MakeCandidate({u"cenc"_ns},
                        {{u"video/mp4; codecs=\"bogus\""_ns, u"2000"_ns}}, {})));

  // Unsupported initDataType.
  EXPECT_FALSE(RunGetSupportedConfig(
      pr, MakeCandidate({u"webm"_ns},
                        {{u"video/mp4; codecs=\"avc1.42E01E\""_ns, u"2000"_ns}},
                        {})));
}
