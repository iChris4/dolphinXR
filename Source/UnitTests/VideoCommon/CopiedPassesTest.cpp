// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "VideoCommon/VR/CopiedPasses.h"
#include "VideoCommon/XFMemory.h"

namespace
{
// A draw's key, with xfmem set to its projection and viewport (as VertexManagerBase sees them).
u64 SetDraw(bool perspective, float p0, float width, float height)
{
  xfmem.projection.type = perspective ? ProjectionType::Perspective : ProjectionType::Orthographic;
  xfmem.projection.rawProjection = {p0, 0.0f, p0 * 1.33f, 0.0f, -1.0f, -1.0f};
  xfmem.viewport.wd = width * 0.5f;
  xfmem.viewport.ht = -height * 0.5f;
  xfmem.viewport.xOrig = 342.0f + width * 0.5f;
  xfmem.viewport.yOrig = 342.0f + height * 0.5f;
  return VR::CopiedPasses::GetCurrentDrawKey();
}

constexpr u32 SHADOW_COPY = 0x00500000;
constexpr u32 MIRROR_COPY = 0x00600000;
constexpr u32 SCENE_COPY = 0x00700000;

class CopiedPassesTest : public testing::Test
{
protected:
  void SetUp() override
  {
    VR::CopiedPasses::Reset();
    m_shadow = SetDraw(false, 0.13f, 512.0f, 384.0f);
    m_mirror = SetDraw(true, 4.3f, 140.0f, 200.0f);
    m_camera = SetDraw(true, 2.6f, 640.0f, 480.0f);
  }

  // Wario World: casters drawn orthographically, the band's depth copied, the camera's draws
  // sample it in the same frame.
  void ShadowFrame()
  {
    using namespace VR::CopiedPasses;
    SetDraw(false, 0.13f, 512.0f, 384.0f);
    OnDraw(m_shadow);
    OnDraw(m_shadow);
    OnTextureCopy(SHADOW_COPY, true, 0, 0, 512, 384);
    SetDraw(true, 2.6f, 640.0f, 480.0f);
    OnDraw(m_camera);
    OnSampleCopy(m_camera, true, SHADOW_COPY);
    OnXFBCopy(0, 0, 640, 480);
    OnFrameEnd();
  }

  // Luigi's Mansion: the mirror's pane is copied, and the copy is sampled in the next frame, before
  // the pane is drawn again (here by camera draws that end with a copy of the whole frame).
  void MirrorFrame()
  {
    using namespace VR::CopiedPasses;
    SetDraw(true, 2.6f, 640.0f, 480.0f);
    OnDraw(m_camera);
    OnSampleCopy(m_camera, true, MIRROR_COPY);
    OnTextureCopy(SCENE_COPY, false, 0, 0, 640, 480);
    SetDraw(true, 4.3f, 140.0f, 200.0f);
    OnDraw(m_mirror);
    OnTextureCopy(MIRROR_COPY, false, 0, 0, 140, 200);
    SetDraw(true, 2.6f, 640.0f, 480.0f);
    OnDraw(m_camera);
    OnXFBCopy(0, 0, 640, 480);
    OnFrameEnd();
  }

  u64 m_shadow = 0;
  u64 m_mirror = 0;
  u64 m_camera = 0;
};
}  // namespace

TEST_F(CopiedPassesTest, ShadowPassIsDrawnNativelyFromTheNextFrame)
{
  EXPECT_FALSE(VR::CopiedPasses::IsCopiedPassKey(m_shadow));
  ShadowFrame();
  EXPECT_TRUE(VR::CopiedPasses::IsCopiedPassKey(m_shadow));
  EXPECT_FALSE(VR::CopiedPasses::IsCopiedPassKey(m_camera));
}

TEST_F(CopiedPassesTest, MirrorSampledOneFrameLater)
{
  // The XFB copy of the first frame gives the frame's size; the pane's copy of the first frame is
  // sampled in the second.
  MirrorFrame();
  MirrorFrame();
  MirrorFrame();
  EXPECT_TRUE(VR::CopiedPasses::IsCopiedPassKey(m_mirror));
  EXPECT_FALSE(VR::CopiedPasses::IsCopiedPassKey(m_camera));
}

TEST_F(CopiedPassesTest, FullFrameColourCopyIsNotAPass)
{
  using namespace VR::CopiedPasses;
  // A copy of the whole frame (a post effect) sampled by the camera: its draws stay in VR.
  for (int frame = 0; frame < 3; ++frame)
  {
    SetDraw(true, 2.6f, 640.0f, 480.0f);
    OnDraw(m_camera);
    OnTextureCopy(MIRROR_COPY, false, 0, 0, 640, 480);
    OnDraw(m_camera);
    OnSampleCopy(m_camera, true, MIRROR_COPY);
    OnXFBCopy(0, 0, 640, 480);
    OnFrameEnd();
  }
  EXPECT_FALSE(IsCopiedPassKey(m_camera));
}

TEST_F(CopiedPassesTest, KeyAlsoDrawnInTheShownPassStaysInVR)
{
  using namespace VR::CopiedPasses;
  // The same projection and viewport draw the shadow casters and something shown on screen: the
  // key is not a copied pass's.
  for (int frame = 0; frame < 2; ++frame)
  {
    SetDraw(false, 0.13f, 512.0f, 384.0f);
    OnDraw(m_shadow);
    OnTextureCopy(SHADOW_COPY, true, 0, 0, 512, 384);
    SetDraw(true, 2.6f, 640.0f, 480.0f);
    OnDraw(m_camera);
    OnSampleCopy(m_camera, true, SHADOW_COPY);
    SetDraw(false, 0.13f, 512.0f, 384.0f);
    OnDraw(m_shadow);
    OnXFBCopy(0, 0, 640, 480);
    OnFrameEnd();
  }
  EXPECT_FALSE(IsCopiedPassKey(m_shadow));
}

TEST_F(CopiedPassesTest, ForgottenWhenTheGameStopsSamplingIt)
{
  using namespace VR::CopiedPasses;
  ShadowFrame();
  ASSERT_TRUE(IsCopiedPassKey(m_shadow));
  // The copy is still made but nothing samples it any more (another room): after a while the pass
  // is drawn in VR again.
  for (int frame = 0; frame < 40; ++frame)
  {
    SetDraw(false, 0.13f, 512.0f, 384.0f);
    OnDraw(m_shadow);
    OnTextureCopy(SHADOW_COPY, true, 0, 0, 512, 384);
    SetDraw(true, 2.6f, 640.0f, 480.0f);
    OnDraw(m_camera);
    OnXFBCopy(0, 0, 640, 480);
    OnFrameEnd();
  }
  EXPECT_FALSE(IsCopiedPassKey(m_shadow));
}
