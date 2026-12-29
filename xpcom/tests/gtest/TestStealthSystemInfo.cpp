/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "gtest/gtest.h"
#include "mozilla/Preferences.h"
#include "mozilla/StealthSystemInfo.h"
#include "nsHashPropertyBag.h"
#include "nsString.h"

namespace mozilla {

namespace {

struct ScopedWindowsVersionPref {
  explicit ScopedWindowsVersionPref(const char* aVal) {
    Preferences::SetCString("zoom.stealth.os.windows_version", aVal);
  }
  ~ScopedWindowsVersionPref() {
    Preferences::ClearUser("zoom.stealth.os.windows_version");
  }
};

}  // namespace

TEST(StealthSystemInfo, ParsesValidWindows10And11VersionStrings)
{
  StealthWindowsVersion ver;
  ASSERT_TRUE(StealthParseWindowsVersion("10.0.19045.4894"_ns, ver));
  EXPECT_EQ(ver.mMajor, 10u);
  EXPECT_EQ(ver.mMinor, 0u);
  EXPECT_EQ(ver.mBuild, 19045u);
  EXPECT_EQ(ver.mUBR, 4894u);

  ASSERT_TRUE(StealthParseWindowsVersion("10.0.22631.4169"_ns, ver));
  EXPECT_EQ(ver.mBuild, 22631u);
  EXPECT_EQ(ver.mUBR, 4169u);

  ASSERT_TRUE(StealthParseWindowsVersion("10.0.26100.0"_ns, ver));
  EXPECT_EQ(ver.mBuild, 26100u);
  EXPECT_EQ(ver.mUBR, 0u);
}

TEST(StealthSystemInfo, RejectsMalformedOrUnsupportedVersionStrings)
{
  StealthWindowsVersion ver;
  const char* invalid[] = {
      "",
      "10.0.22631",
      "10.0.22631.4169.1",
      "11.0.22631.4169",
      "10.1.22631.4169",
      "10.0.0.4169",
      "10.0.-1.4169",
      "10.0.22631.-1",
      "10.0.abc.4169",
      " 10.0.22631.4169",
      "10.0.22631.4169 ",
      "10.0.4294967296.1",
      "10.0.22631.4294967296",
  };
  for (const char* s : invalid) {
    EXPECT_FALSE(StealthParseWindowsVersion(nsDependentCString(s), ver)) << s;
  }
}

TEST(StealthSystemInfo, AppliesDeclaredVersionToPropertyBagAndStripsLinuxDistro)
{
  RefPtr<nsHashPropertyBag> bag = new nsHashPropertyBag();
  ASSERT_EQ(bag->SetPropertyAsACString(u"name"_ns, "Linux"_ns), NS_OK);
  ASSERT_EQ(bag->SetPropertyAsACString(u"version"_ns, "6.8.0-host"_ns), NS_OK);
  ASSERT_EQ(bag->SetPropertyAsACString(u"distro"_ns, "Ubuntu"_ns), NS_OK);
  ASSERT_EQ(bag->SetPropertyAsACString(u"distroVersion"_ns, "24.04"_ns), NS_OK);

  // Empty pref -> stock host values untouched.
  {
    ScopedWindowsVersionPref empty("");
    EXPECT_FALSE(StealthApplyDeclaredWindowsVersion(bag));
    nsAutoCString name;
    ASSERT_EQ(bag->GetPropertyAsACString(u"name"_ns, name), NS_OK);
    EXPECT_TRUE(name.EqualsLiteral("Linux"));
  }

  // Valid pref -> retail Windows properties populated and Linux distro removed.
  {
    ScopedWindowsVersionPref declared("10.0.22631.4169");
    EXPECT_TRUE(StealthApplyDeclaredWindowsVersion(bag));

    nsAutoCString name, version, build, distro;
    uint32_t buildNum = 0, ubr = 0;
    ASSERT_EQ(bag->GetPropertyAsACString(u"name"_ns, name), NS_OK);
    ASSERT_EQ(bag->GetPropertyAsACString(u"version"_ns, version), NS_OK);
    ASSERT_EQ(bag->GetPropertyAsACString(u"build"_ns, build), NS_OK);
    ASSERT_EQ(bag->GetPropertyAsUint32(u"windowsBuildNumber"_ns, &buildNum),
              NS_OK);
    ASSERT_EQ(bag->GetPropertyAsUint32(u"windowsUBR"_ns, &ubr), NS_OK);

    EXPECT_TRUE(name.EqualsLiteral("Windows_NT"));
    EXPECT_TRUE(version.EqualsLiteral("10.0"));
    EXPECT_TRUE(build.EqualsLiteral("22631"));
    EXPECT_EQ(buildNum, 22631u);
    EXPECT_EQ(ubr, 4169u);
    EXPECT_NE(bag->GetPropertyAsACString(u"distro"_ns, distro), NS_OK);
    EXPECT_NE(bag->GetPropertyAsACString(u"distroVersion"_ns, distro), NS_OK);
  }
}

}  // namespace mozilla
