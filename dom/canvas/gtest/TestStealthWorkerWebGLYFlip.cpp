/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include <cstdint>

#include "OffscreenCanvasDisplayHelper.h"
#include "gtest/gtest.h"
#include "mozilla/RefPtr.h"
#include "mozilla/dom/CanvasRenderingContextHelper.h"
#include "mozilla/gfx/2D.h"

namespace mozilla::dom {

namespace {

already_AddRefed<gfx::DataSourceSurface> MakeRowTaggedSurface(
    int32_t aWidth, int32_t aHeight, uint8_t aAlpha) {
  RefPtr<gfx::DataSourceSurface> surf = gfx::Factory::CreateDataSourceSurface(
      gfx::IntSize(aWidth, aHeight), gfx::SurfaceFormat::B8G8R8A8, false);
  if (!surf) {
    return nullptr;
  }
  gfx::DataSourceSurface::ScopedMap map(surf, gfx::DataSourceSurface::WRITE);
  if (!map.IsMapped()) {
    return nullptr;
  }
  for (int32_t y = 0; y < aHeight; ++y) {
    uint8_t* row = map.GetData() + y * map.GetStride();
    for (int32_t x = 0; x < aWidth; ++x) {
      row[x * 4 + 0] = static_cast<uint8_t>(y * 40 + 10);  // B
      row[x * 4 + 1] = static_cast<uint8_t>(x * 30 + 20);  // G
      row[x * 4 + 2] = static_cast<uint8_t>(200 - y * 40); // R
      row[x * 4 + 3] = aAlpha;                             // A
    }
  }
  return surf.forget();
}

}  // namespace

TEST(StealthWorkerWebGLYFlip, OriginPosForContextTypeIdentifiesWebGL)
{
  EXPECT_EQ(OffscreenCanvasDisplayHelper::StealthOriginPosForContextType(
                CanvasContextType::WebGL1),
            Some(gl::OriginPos::BottomLeft));
  EXPECT_EQ(OffscreenCanvasDisplayHelper::StealthOriginPosForContextType(
                CanvasContextType::WebGL2),
            Some(gl::OriginPos::BottomLeft));
  EXPECT_EQ(OffscreenCanvasDisplayHelper::StealthOriginPosForContextType(
                CanvasContextType::Canvas2D),
            Nothing());
  EXPECT_EQ(OffscreenCanvasDisplayHelper::StealthOriginPosForContextType(
                CanvasContextType::OffscreenCanvas2D),
            Nothing());
  EXPECT_EQ(OffscreenCanvasDisplayHelper::StealthOriginPosForContextType(
                CanvasContextType::WebGPU),
            Nothing());
  EXPECT_EQ(OffscreenCanvasDisplayHelper::StealthOriginPosForContextType(
                CanvasContextType::ImageBitmap),
            Nothing());
  EXPECT_EQ(OffscreenCanvasDisplayHelper::StealthOriginPosForContextType(
                CanvasContextType::NoContext),
            Nothing());
}

TEST(StealthWorkerWebGLYFlip, SyncDisplayDataUpdatesOriginBeforeCommit)
{
  RefPtr<OffscreenCanvasDisplayHelper> helper =
      MakeRefPtr<OffscreenCanvasDisplayHelper>(nullptr, 64, 64);
  EXPECT_EQ(helper->StealthGetDisplayData().mOriginPos, gl::OriginPos::TopLeft);

  OffscreenCanvasDisplayData webglData;
  webglData.mSize = {64, 64};
  webglData.mOriginPos = gl::OriginPos::BottomLeft;
  webglData.mIsOpaque = false;
  webglData.mIsAlphaPremult = false;
  helper->StealthSyncDisplayData(webglData);

  const OffscreenCanvasDisplayData synced = helper->StealthGetDisplayData();
  EXPECT_EQ(synced.mOriginPos, gl::OriginPos::BottomLeft);
  EXPECT_FALSE(synced.mIsOpaque);
  EXPECT_FALSE(synced.mIsAlphaPremult);
}

TEST(StealthWorkerWebGLYFlip, PrepareCompositorSurfaceYFlipsBottomLeftAndClearsFlag)
{
  RefPtr<OffscreenCanvasDisplayHelper> helper =
      MakeRefPtr<OffscreenCanvasDisplayHelper>(nullptr, 2, 4);
  RefPtr<gfx::SourceSurface> surface = MakeRowTaggedSurface(2, 4, 255);
  ASSERT_TRUE(surface);

  layers::TextureFlags flags =
      layers::TextureFlags::IMMUTABLE | layers::TextureFlags::ORIGIN_BOTTOM_LEFT;
  helper->StealthPrepareCompositorSurface(
      surface, flags, /* aHasAlpha */ true, /* aIsAlphaPremult */ true,
      gl::OriginPos::BottomLeft);

  EXPECT_FALSE(bool(flags & layers::TextureFlags::ORIGIN_BOTTOM_LEFT));
  ASSERT_TRUE(surface);
  RefPtr<gfx::DataSourceSurface> data = surface->GetDataSurface();
  ASSERT_TRUE(data);
  gfx::DataSourceSurface::ScopedMap map(data, gfx::DataSourceSurface::READ);
  ASSERT_TRUE(map.IsMapped());
  // Row 0 of flipped TopLeft surface must match original row 3 (y=3).
  const uint8_t* topRow = map.GetData();
  EXPECT_EQ(topRow[0], static_cast<uint8_t>(3 * 40 + 10));
  EXPECT_EQ(topRow[2], static_cast<uint8_t>(200 - 3 * 40));
  // Row 3 of flipped TopLeft surface must match original row 0 (y=0).
  const uint8_t* botRow = map.GetData() + 3 * map.GetStride();
  EXPECT_EQ(botRow[0], static_cast<uint8_t>(10));
  EXPECT_EQ(botRow[2], static_cast<uint8_t>(200));
}

TEST(StealthWorkerWebGLYFlip, PrepareCompositorSurfacePremultipliesNonPremultWebGL)
{
  RefPtr<OffscreenCanvasDisplayHelper> helper =
      MakeRefPtr<OffscreenCanvasDisplayHelper>(nullptr, 2, 2);
  RefPtr<gfx::SourceSurface> surface = MakeRowTaggedSurface(2, 2, 128);
  ASSERT_TRUE(surface);

  layers::TextureFlags flags = layers::TextureFlags::IMMUTABLE |
                               layers::TextureFlags::ORIGIN_BOTTOM_LEFT |
                               layers::TextureFlags::NON_PREMULTIPLIED;
  helper->StealthPrepareCompositorSurface(
      surface, flags, /* aHasAlpha */ true, /* aIsAlphaPremult */ false,
      gl::OriginPos::BottomLeft);

  EXPECT_FALSE(bool(flags & layers::TextureFlags::ORIGIN_BOTTOM_LEFT));
  EXPECT_FALSE(bool(flags & layers::TextureFlags::NON_PREMULTIPLIED));
  RefPtr<gfx::DataSourceSurface> data = surface->GetDataSurface();
  ASSERT_TRUE(data);
  gfx::DataSourceSurface::ScopedMap map(data, gfx::DataSourceSurface::READ);
  ASSERT_TRUE(map.IsMapped());
  // Original row 1 had R = 200 - 40 = 160, A = 128 -> premult ~80.
  const uint8_t* topRow = map.GetData();
  EXPECT_LE(topRow[2], 82u);
  EXPECT_GE(topRow[2], 78u);
  EXPECT_EQ(topRow[3], 128u);
}

TEST(StealthWorkerWebGLYFlip, PrepareCompositorSurfaceLeavesTopLeftUntouched)
{
  RefPtr<OffscreenCanvasDisplayHelper> helper =
      MakeRefPtr<OffscreenCanvasDisplayHelper>(nullptr, 2, 2);
  RefPtr<gfx::SourceSurface> surface = MakeRowTaggedSurface(2, 2, 255);
  ASSERT_TRUE(surface);
  gfx::SourceSurface* originalPtr = surface.get();

  layers::TextureFlags flags = layers::TextureFlags::IMMUTABLE;
  helper->StealthPrepareCompositorSurface(
      surface, flags, /* aHasAlpha */ true, /* aIsAlphaPremult */ true,
      gl::OriginPos::TopLeft);

  EXPECT_EQ(surface.get(), originalPtr);
  EXPECT_EQ(flags, layers::TextureFlags::IMMUTABLE);
}

}  // namespace mozilla::dom
