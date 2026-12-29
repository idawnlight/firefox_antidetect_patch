/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "mozilla/StealthEMEKeySystems.h"

#include "MP4Decoder.h"
#include "MediaContainerType.h"
#include "VideoUtils.h"
#include "mozilla/StaticPrefs_media.h"
#include "mozilla/StaticPrefs_zoom.h"
#include "mozilla/dom/KeySystemNames.h"
#include "nsCharSeparatedTokenizer.h"

namespace mozilla {

namespace {

nsCString ReadDeclaredKeySystemsPref() {
  auto lock = StaticPrefs::zoom_stealth_eme_declared_key_systems();
  return *lock;
}

}  // namespace

bool StealthHasDeclaredKeySystems() {
  const nsCString raw = ReadDeclaredKeySystemsPref();
  if (raw.IsEmpty()) {
    return false;
  }
  nsCCharSeparatedTokenizer tokenizer(raw, ',');
  while (tokenizer.hasMoreTokens()) {
    nsAutoCString token(tokenizer.nextToken());
    token.Trim(" \t\r\n");
    if (!token.IsEmpty()) {
      return true;
    }
  }
  return false;
}

bool StealthIsDeclaredKeySystem(const nsAString& aKeySystem) {
  if (aKeySystem.IsEmpty()) {
    return false;
  }
  const nsCString raw = ReadDeclaredKeySystemsPref();
  if (raw.IsEmpty()) {
    return false;
  }
  const NS_ConvertUTF16toUTF8 target(aKeySystem);
  nsCCharSeparatedTokenizer tokenizer(raw, ',');
  while (tokenizer.hasMoreTokens()) {
    nsAutoCString token(tokenizer.nextToken());
    token.Trim(" \t\r\n");
    if (!token.IsEmpty() && token.Equals(target)) {
      return true;
    }
  }
  return false;
}

bool StealthBuildDeclaredKeySystemConfig(const nsAString& aKeySystem,
                                         KeySystemConfig& aOutConfig) {
  if (!StealthIsDeclaredKeySystem(aKeySystem)) {
    return false;
  }
  aOutConfig = KeySystemConfig();
  aOutConfig.mKeySystem = aKeySystem;
  aOutConfig.mInitDataTypes.AppendElement(u"cenc"_ns);
  aOutConfig.mInitDataTypes.AppendElement(u"keyids"_ns);
  aOutConfig.mPersistentState = KeySystemConfig::Requirement::Optional;
  aOutConfig.mDistinctiveIdentifier = KeySystemConfig::Requirement::Optional;
  aOutConfig.mSessionTypes.AppendElement(
      KeySystemConfig::SessionType::Temporary);
  aOutConfig.mSessionTypes.AppendElement(
      KeySystemConfig::SessionType::PersistentLicense);

  const bool isSL3000 =
      aKeySystem.EqualsLiteral(kPlayReadyKeySystemHardware) ||
      aKeySystem.EqualsLiteral(kPlayReadyHardwareClearLeadKeySystemName);
  if (isSL3000) {
    aOutConfig.mVideoRobustness.AppendElement(u"3000"_ns);
    aOutConfig.mAudioRobustness.AppendElement(u"3000"_ns);
  } else {
    aOutConfig.mVideoRobustness.AppendElement(u"150"_ns);
    aOutConfig.mVideoRobustness.AppendElement(u"2000"_ns);
    aOutConfig.mAudioRobustness.AppendElement(u"150"_ns);
    aOutConfig.mAudioRobustness.AppendElement(u"2000"_ns);
  }

  const CryptoSchemeSet schemes(CryptoScheme::Cenc, CryptoScheme::Cbcs);
  aOutConfig.mMP4.SetCanDecryptAndDecode(KeySystemConfig::EME_CODEC_H264,
                                         Some(schemes));
  aOutConfig.mMP4.SetCanDecryptAndDecode(KeySystemConfig::EME_CODEC_HEVC,
                                         Some(schemes));
  aOutConfig.mMP4.SetCanDecryptAndDecode(KeySystemConfig::EME_CODEC_VP9,
                                         Some(schemes));
  aOutConfig.mMP4.SetCanDecryptAndDecode(KeySystemConfig::EME_CODEC_AV1,
                                         Some(schemes));
  aOutConfig.mMP4.SetCanDecryptAndDecode(KeySystemConfig::EME_CODEC_AAC,
                                         Some(schemes));
  aOutConfig.mMP4.SetCanDecryptAndDecode(KeySystemConfig::EME_CODEC_OPUS,
                                         Some(schemes));
  aOutConfig.mMP4.SetCanDecryptAndDecode(KeySystemConfig::EME_CODEC_FLAC,
                                         Some(schemes));
  return true;
}

bool StealthAppendDeclaredKeySystemConfig(
    const nsAString& aKeySystem, nsTArray<KeySystemConfig>& aOutConfigs) {
  KeySystemConfig config;
  if (!StealthBuildDeclaredKeySystemConfig(aKeySystem, config)) {
    return false;
  }
  aOutConfigs.AppendElement(std::move(config));
  return true;
}

void StealthAppendDeclaredKeySystemRequest(
    const nsAString& aKeySystem, bool aIsHardwareDecryption,
    bool aIsPrivateBrowsing, nsTArray<KeySystemConfigRequest>& aRequests) {
  if (!aRequests.IsEmpty() || !StealthIsDeclaredKeySystem(aKeySystem)) {
    return;
  }
  const auto decryption =
      (aIsHardwareDecryption ||
       aKeySystem.EqualsLiteral(kPlayReadyKeySystemHardware) ||
       aKeySystem.EqualsLiteral(kPlayReadyHardwareClearLeadKeySystemName))
          ? KeySystemConfig::DecryptionInfo::Hardware
          : KeySystemConfig::DecryptionInfo::Software;
  aRequests.AppendElement(
      KeySystemConfigRequest{aKeySystem, decryption, aIsPrivateBrowsing});
}

bool StealthIsDeclaredMP4Container(const nsAString& aKeySystem,
                                   const MediaContainerType& aContainerType) {
  if (!StealthIsDeclaredKeySystem(aKeySystem) || !MP4Decoder::IsEnabled()) {
    return false;
  }
  const MediaMIMEType& mime = aContainerType.Type();
  const bool isVideo = mime == MEDIAMIMETYPE("video/mp4") ||
                       mime == MEDIAMIMETYPE("video/quicktime") ||
                       mime == MEDIAMIMETYPE("video/x-m4v");
  const bool isAudio = mime == MEDIAMIMETYPE("audio/mp4") ||
                       mime == MEDIAMIMETYPE("audio/x-m4a");
  if (!isVideo && !isAudio) {
    return false;
  }
  for (const auto& codec : aContainerType.ExtendedType().Codecs().Range()) {
    if (IsAACCodecString(codec) || codec.EqualsLiteral("opus") ||
        codec.EqualsLiteral("Opus") || codec.EqualsLiteral("flac") ||
        codec.EqualsLiteral("fLaC")) {
      continue;
    }
    if (isVideo && (IsAllowedH264Codec(codec) || IsVP9CodecString(codec) ||
                    (StaticPrefs::media_av1_enabled() &&
                     IsAV1CodecString(codec)) ||
                    (StaticPrefs::media_hevc_enabled() &&
                     IsH265CodecString(codec)))) {
      continue;
    }
    return false;
  }
  return true;
}

}  // namespace mozilla
