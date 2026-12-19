// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include <array>
#include <cmath>

#include "VideoCommon/VR/VRFrameRegion.h"
#include "VideoCommon/XFMemory.h"

namespace
{
Viewport MakeViewport(int left, int top, int width, int height)
{
  return {.wd = width * 0.5f,
          .ht = height * -0.5f,
          .zRange = 0.0f,
          .xOrig = left + width * 0.5f,
          .yOrig = top + height * 0.5f,
          .farZ = 0.0f};
}

// A scissor covering this rectangle (bottom-right corner inclusive, like bpmem).
VR::VRScissor ScissorOf(int left, int top, int width, int height)
{
  return {left, top, left + width - 1, top + height - 1};
}

void LatchDisplayRegion(int width, int height)
{
  VR::NotifyVRXFBCopyRegion(0, 0, width, height);
  VR::NotifyVRXFBCopyRegion(0, 0, width, height);
}
}  // namespace

TEST(VRFrameRegion, TrilogyPresentationExpandsAfterEFBComposition)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 480);

  for (int i = 0; i < 10; ++i)
    VR::ObserveVRPerspectiveViewport(MakeViewport(0, 0, 640, 448), ScissorOf(0, 0, 640, 448), 0, 0);

  const VR::VRFrameRegion xfb_source{0, 0, 640, 480};
  VR::VRFrameRegion presentation_source{};
  EXPECT_TRUE(VR::ConsumeVRPresentationSourceRegion(xfb_source, &presentation_source));
  EXPECT_EQ(presentation_source.left, 0);
  EXPECT_EQ(presentation_source.top, 0);
  EXPECT_EQ(presentation_source.width, 640);
  EXPECT_EQ(presentation_source.height, 448);
}

TEST(VRFrameRegion, GolfPresentationIncludesWholeOversizedScene)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 448);

  for (int i = 0; i < 10; ++i)
    VR::ObserveVRPerspectiveViewport(MakeViewport(0, 0, 640, 480), ScissorOf(0, 0, 640, 480), 0, 0);

  const VR::VRFrameRegion xfb_source{0, 0, 640, 448};
  VR::VRFrameRegion presentation_source{};
  EXPECT_TRUE(VR::ConsumeVRPresentationSourceRegion(xfb_source, &presentation_source));
  EXPECT_EQ(presentation_source.left, 0);
  EXPECT_EQ(presentation_source.top, 0);
  EXPECT_EQ(presentation_source.width, 640);
  EXPECT_EQ(presentation_source.height, 480);
}

TEST(VRFrameRegion, DominantSceneWinsAndMatchingCopyNeedsNoOverride)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 448);

  for (int i = 0; i < 10; ++i)
    VR::ObserveVRPerspectiveViewport(MakeViewport(0, 0, 640, 448), ScissorOf(0, 0, 640, 448), 0, 0);
  VR::ObserveVRPerspectiveViewport(MakeViewport(0, 0, 640, 480), ScissorOf(0, 0, 640, 480), 0, 0);

  const VR::VRFrameRegion xfb_source{0, 0, 640, 448};
  VR::VRFrameRegion presentation_source{};
  EXPECT_FALSE(VR::ConsumeVRPresentationSourceRegion(xfb_source, &presentation_source));
}

TEST(VRFrameRegion, SmallPerspectivePaneCannotDrivePresentationCopy)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 448);

  VR::ObserveVRPerspectiveViewport(MakeViewport(32, 32, 256, 256), ScissorOf(32, 32, 256, 256), 0,
                                   0);

  const VR::VRFrameRegion xfb_source{0, 0, 640, 448};
  VR::VRFrameRegion presentation_source{};
  EXPECT_FALSE(VR::ConsumeVRPresentationSourceRegion(xfb_source, &presentation_source));
}

TEST(VRFrameRegion, MKDDLetterboxedCharacterViewportCannotMoveComposedScreen)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(608, 448);

  for (int i = 0; i < 10; ++i)
    VR::ObserveVRPerspectiveViewport(MakeViewport(0, 100, 608, 348), ScissorOf(0, 100, 608, 348), 0,
                                     0);

  const VR::VRFrameRegion xfb_source{0, 0, 608, 448};
  VR::VRFrameRegion presentation_source{};
  EXPECT_FALSE(VR::ConsumeVRPresentationSourceRegion(xfb_source, &presentation_source));
}

TEST(VRFrameRegion, NearMatchingAnimatedViewportCannotMoveComposedScreen)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 448);

  for (int i = 0; i < 10; ++i)
    VR::ObserveVRPerspectiveViewport(MakeViewport(0, 1, 640, 446), ScissorOf(0, 1, 640, 446), 0, 0);

  const VR::VRFrameRegion xfb_source{0, 0, 640, 448};
  VR::VRFrameRegion presentation_source{};
  EXPECT_FALSE(VR::ConsumeVRPresentationSourceRegion(xfb_source, &presentation_source));
}

TEST(VRFrameRegion, CopyOfTheMiddleOfTheSceneTakesTheWholeCanvas)
{
  // Rogue Leader: 480 lines drawn, the 450 in the middle copied. The eye images fill the 480.
  VR::ResetVRFrameRegion();
  VR::NotifyVRXFBCopyRegion(0, 16, 640, 466);
  VR::NotifyVRXFBCopyRegion(0, 16, 640, 466);

  for (int i = 0; i < 10; ++i)
  {
    VR::ObserveVRPerspectiveViewport(MakeViewport(0, 0, 640, 480), ScissorOf(0, 0, 640, 480), 0, 0);
    VR::ObserveVRCanvasViewport(MakeViewport(0, 0, 640, 480), ScissorOf(0, 0, 640, 480), 0, 0,
                                true);
  }
  VR::ObserveVRCanvasViewport(MakeViewport(0, 0, 640, 480), ScissorOf(0, 0, 640, 480), 0, 0, false);

  const VR::VRFrameRegion xfb_source{0, 16, 640, 450, true};
  VR::VRFrameRegion presentation_source{};
  EXPECT_TRUE(VR::ConsumeVRPresentationSourceRegion(xfb_source, &presentation_source));
  EXPECT_EQ(presentation_source.left, 0);
  EXPECT_EQ(presentation_source.top, 0);
  EXPECT_EQ(presentation_source.width, 640);
  EXPECT_EQ(presentation_source.height, 480);
}

TEST(VRFrameRegion, VirtualScreenCanvasHoldsTheOtherTwoDimensionalViewports)
{
  // Rogue Leader's intro: its 3D drawn as the console draws it into 264 lines, copied to a texture,
  // shown by a quad on the virtual screen through a 480-line viewport, and 304 lines copied.
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 304);

  for (int i = 0; i < 2; ++i)
    VR::ObserveVRCanvasViewport(MakeViewport(0, 0, 640, 264), ScissorOf(0, 0, 640, 264), 0, 0,
                                false);
  VR::ObserveVRCanvasViewport(MakeViewport(0, 0, 640, 480), ScissorOf(0, 0, 640, 480), 0, 0, false);

  const VR::VRFrameRegion xfb_source{0, 0, 640, 304, true};
  VR::VRFrameRegion presentation_source{};
  EXPECT_TRUE(VR::ConsumeVRPresentationSourceRegion(xfb_source, &presentation_source));
  EXPECT_EQ(presentation_source.top, 0);
  EXPECT_EQ(presentation_source.height, 480);
}

TEST(VRFrameRegion, TallerHudViewportCannotMoveAMatchingScene)
{
  // The 3D scene fills the copy: a HUD drawn through a taller viewport does not change it.
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 448);

  for (int i = 0; i < 10; ++i)
    VR::ObserveVRCanvasViewport(MakeViewport(0, 0, 640, 448), ScissorOf(0, 0, 640, 448), 0, 0,
                                true);
  for (int i = 0; i < 3; ++i)
    VR::ObserveVRCanvasViewport(MakeViewport(0, 0, 640, 480), ScissorOf(0, 0, 640, 480), 0, 0,
                                false);

  const VR::VRFrameRegion xfb_source{0, 0, 640, 448, true};
  VR::VRFrameRegion presentation_source{};
  EXPECT_FALSE(VR::ConsumeVRPresentationSourceRegion(xfb_source, &presentation_source));
}

TEST(VRFrameRegion, StripOfAPictureCopiedInPiecesKeepsItsLines)
{
  // Two copies a frame, one for each half: each takes its own lines.
  VR::ResetVRFrameRegion();
  for (int frame = 0; frame < 2; ++frame)
  {
    VR::NotifyVRXFBCopyRegion(0, 0, 640, 226);
    VR::NotifyVRXFBCopyRegion(0, 226, 640, 452);
  }

  for (int i = 0; i < 10; ++i)
    VR::ObserveVRCanvasViewport(MakeViewport(0, 0, 640, 480), ScissorOf(0, 0, 640, 480), 0, 0,
                                true);

  const VR::VRFrameRegion xfb_source{0, 0, 640, 226, true};
  VR::VRFrameRegion presentation_source{};
  EXPECT_FALSE(VR::ConsumeVRPresentationSourceRegion(xfb_source, &presentation_source));
}

TEST(VRFrameRegion, StripsOfOnePictureMakeOneRegion)
{
  VR::ResetVRFrameRegion();
  for (int frame = 0; frame < 2; ++frame)
  {
    VR::NotifyVRXFBCopyRegion(0, 0, 640, 16);
    VR::NotifyVRXFBCopyRegion(0, 16, 640, 242);
    VR::NotifyVRXFBCopyRegion(0, 241, 640, 480);
  }
  const VR::VRFrameRegion region = VR::GetVRFrameRegion();
  EXPECT_TRUE(region.valid);
  EXPECT_EQ(region.top, 0);
  EXPECT_EQ(region.height, 480);
}

TEST(VRFrameRegion, CopyBelowTheTopOfThePreviousPictureStartsAFrame)
{
  // Rogue Leader: the intro copies lines 0 to 304, the game then lines 16 to 466 each frame.
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 304);
  for (int frame = 0; frame < 3; ++frame)
    VR::NotifyVRXFBCopyRegion(0, 16, 640, 466);
  const VR::VRFrameRegion region = VR::GetVRFrameRegion();
  EXPECT_TRUE(region.valid);
  EXPECT_EQ(region.top, 16);
  EXPECT_EQ(region.height, 450);
}

TEST(VRFrameRegion, SceneMovedFarOffTheFrameIsDisplaced)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 480);

  // Phantasy Star Online pans its scene 80 px right and 112 px up under its menus.
  EXPECT_EQ(
      VR::ClassifyVRViewport(MakeViewport(80, -112, 640, 480), ScissorOf(80, -112, 640, 480), 0, 0),
      VR::VRViewportClass::DisplacedScene);
  // Moved up only: it used to stay MainScene and be drawn shifted.
  EXPECT_EQ(
      VR::ClassifyVRViewport(MakeViewport(0, -100, 640, 480), ScissorOf(0, -100, 640, 480), 0, 0),
      VR::VRViewportClass::DisplacedScene);
  // Also through the scissor offset alone, as PSO does.
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(342, 342, 640, 480), ScissorOf(342, 342, 640, 480),
                                   262, 454),
            VR::VRViewportClass::DisplacedScene);
}

TEST(VRFrameRegion, SceneMovedWithinTheToleranceStaysMainScene)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 480);

  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(0, 0, 640, 480), ScissorOf(0, 0, 640, 480), 0, 0),
            VR::VRViewportClass::MainScene);
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(2, 0, 640, 480), ScissorOf(2, 0, 640, 480), 0, 0),
            VR::VRViewportClass::MainScene);
  EXPECT_EQ(
      VR::ClassifyVRViewport(MakeViewport(-1, -2, 640, 480), ScissorOf(-1, -2, 640, 480), 0, 0),
      VR::VRViewportClass::MainScene);
  EXPECT_EQ(
      VR::ClassifyVRViewport(MakeViewport(60, 40, 640, 480), ScissorOf(60, 40, 640, 480), 0, 0),
      VR::VRViewportClass::MainScene);
}

TEST(VRFrameRegion, ViewportMovedInsideAFixedScissorIsNotDisplaced)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 448);

  // Mario Golf places each main menu icon with a 640x448 viewport of its own, inside the
  // unmoved full-frame scissor (raw values from a log, with GX's 342-pixel offsets).
  const VR::VRScissor full_frame = ScissorOf(342, 342, 640, 480);
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(484, 369, 640, 448), full_frame, 342, 342),
            VR::VRViewportClass::Offscreen);
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(177, 238, 640, 448), full_frame, 342, 342),
            VR::VRViewportClass::MainScene);
}

TEST(VRFrameRegion, SceneOutsideTheFrameStaysOffscreen)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 480);

  EXPECT_EQ(
      VR::ClassifyVRViewport(MakeViewport(700, 0, 640, 480), ScissorOf(700, 0, 640, 480), 0, 0),
      VR::VRViewportClass::Offscreen);
}

TEST(VRFrameRegion, MKDDCharacterBandRemapsToItsOriginalScreenPosition)
{
  // These are the raw values captured in the element signature. GX's 342-pixel scissor
  // offset turns the viewport into a 608x348 pane at (0,100) in the 608x448 frame.
  const Viewport viewport{
      .wd = 304.0f, .ht = -174.0f, .zRange = 0.0f, .xOrig = 646.0f, .yOrig = 616.0f, .farZ = 0.0f};
  const VR::VRFrameRegion frame{0, 0, 608, 448, true};

  const auto remap = VR::CalculateVRPaneRemap(viewport, 342, 342, frame);
  EXPECT_FLOAT_EQ(remap[0], 1.0f);
  EXPECT_NEAR(remap[1], 348.0f / 448.0f, 0.0001f);
  EXPECT_FLOAT_EQ(remap[2], 0.0f);
  EXPECT_NEAR(remap[3], -100.0f / 448.0f, 0.0001f);
}

TEST(VRFrameRegion, OffCenterScreenPanesKeepTheirViewportOffsets)
{
  const VR::VRFrameRegion frame{0, 0, 640, 480, true};

  // F-Zero's 128x128 race portrait pane is anchored to the lower-right EFB corner.
  const Viewport fzero_portrait{
      .wd = 64.0f, .ht = -64.0f, .zRange = 0.0f, .xOrig = 918.0f, .yOrig = 758.0f, .farZ = 0.0f};
  const auto portrait_remap = VR::CalculateVRPaneRemap(fzero_portrait, 342, 342, frame);
  EXPECT_NEAR(portrait_remap[0], 128.0f / 640.0f, 0.0001f);
  EXPECT_NEAR(portrait_remap[1], 128.0f / 480.0f, 0.0001f);
  EXPECT_NEAR(portrait_remap[2], 256.0f / 320.0f, 0.0001f);
  EXPECT_NEAR(portrait_remap[3], -176.0f / 240.0f, 0.0001f);

  // Star Fox Adventures uses a full-size viewport shifted right/up; its projection places the
  // inventory within that viewport. The non-zero remap offset must survive the full-frame raster.
  const Viewport starfox_inventory{
      .wd = 320.0f, .ht = -240.0f, .zRange = 0.0f, .xOrig = 906.0f, .yOrig = 537.0f, .farZ = 0.0f};
  const auto inventory_remap = VR::CalculateVRPaneRemap(starfox_inventory, 342, 342, frame);
  EXPECT_FLOAT_EQ(inventory_remap[0], 1.0f);
  EXPECT_FLOAT_EQ(inventory_remap[1], 1.0f);
  EXPECT_NEAR(inventory_remap[2], 244.0f / 320.0f, 0.0001f);
  EXPECT_NEAR(inventory_remap[3], 45.0f / 240.0f, 0.0001f);
}

TEST(VRFrameRegion, ScreenPaneClipIsTheScissorInFrameNDC)
{
  const VR::VRFrameRegion frame{0, 0, 640, 480, true};

  // A 127x127 minimap window at (100,50), with GX's 342-pixel scissor offset. The bottom-right
  // scissor corner is inclusive.
  const auto clip =
      VR::CalculateVRPaneClip(342 + 100, 342 + 50, 342 + 226, 342 + 176, 342, 342, frame);
  EXPECT_FLOAT_EQ(clip[0], (100.0f - 320.0f) / 320.0f);
  EXPECT_FLOAT_EQ(clip[1], (227.0f - 320.0f) / 320.0f);
  EXPECT_FLOAT_EQ(clip[2], -(177.0f - 240.0f) / 240.0f);
  EXPECT_FLOAT_EQ(clip[3], -(50.0f - 240.0f) / 240.0f);
}

TEST(VRFrameRegion, ScreenPaneClipLeavesEdgesAtOrBeyondTheFrameOpen)
{
  const VR::VRFrameRegion frame{0, 16, 640, 448, true};

  const auto full = VR::CalculateVRPaneClip(342, 342 + 16, 342 + 639, 342 + 463, 342, 342, frame);
  EXPECT_FLOAT_EQ(full[0], -VR::VR_PANE_CLIP_OPEN);
  EXPECT_FLOAT_EQ(full[1], VR::VR_PANE_CLIP_OPEN);
  EXPECT_FLOAT_EQ(full[2], -VR::VR_PANE_CLIP_OPEN);
  EXPECT_FLOAT_EQ(full[3], VR::VR_PANE_CLIP_OPEN);

  // Only the right edge is inside the frame.
  const auto right_only = VR::CalculateVRPaneClip(0, 0, 342 + 319, 1023, 342, 342, frame);
  EXPECT_FLOAT_EQ(right_only[0], -VR::VR_PANE_CLIP_OPEN);
  EXPECT_FLOAT_EQ(right_only[1], 0.0f);
  EXPECT_FLOAT_EQ(right_only[2], -VR::VR_PANE_CLIP_OPEN);
  EXPECT_FLOAT_EQ(right_only[3], VR::VR_PANE_CLIP_OPEN);

  const auto no_frame = VR::CalculateVRPaneClip(342 + 100, 342 + 50, 342 + 226, 342 + 176, 342, 342,
                                                VR::VRFrameRegion{});
  EXPECT_FLOAT_EQ(no_frame[0], -VR::VR_PANE_CLIP_OPEN);
  EXPECT_FLOAT_EQ(no_frame[1], VR::VR_PANE_CLIP_OPEN);
}

// Wii Sports Resort's golf course map: a 145x250 viewport at 432,168 of a 608x456 frame, with
// the same scissor. Its viewport limits it even where the scissor is wider, and a smaller scissor
// cuts it.
TEST(VRFrameRegion, OrthographicPaneRectIsItsViewportCutByTheScissor)
{
  const VR::VRFrameRegion frame{0, 0, 608, 456, true};
  const Viewport map = MakeViewport(342 + 432, 342 + 168, 145, 250);
  const auto rect =
      VR::CalculateVRPaneRect(map, 342 + 432, 342 + 168, 342 + 576, 342 + 417, 342, 342, frame);
  EXPECT_NEAR(rect[0], (432.0f - 304.0f) / 304.0f, 1e-5f);
  EXPECT_NEAR(rect[1], (577.0f - 304.0f) / 304.0f, 1e-5f);
  EXPECT_NEAR(rect[2], -(418.0f - 228.0f) / 228.0f, 1e-5f);
  EXPECT_NEAR(rect[3], -(168.0f - 228.0f) / 228.0f, 1e-5f);

  const auto open = VR::CalculateVRPaneRect(map, 0, 0, 1023, 1023, 342, 342, frame);
  EXPECT_NEAR(open[0], rect[0], 1e-5f);
  EXPECT_NEAR(open[1], rect[1], 1e-5f);
  EXPECT_NEAR(open[2], rect[2], 1e-5f);
  EXPECT_NEAR(open[3], rect[3], 1e-5f);

  const auto cut =
      VR::CalculateVRPaneRect(map, 342 + 432, 342 + 200, 342 + 576, 342 + 417, 342, 342, frame);
  EXPECT_NEAR(cut[3], -(200.0f - 228.0f) / 228.0f, 1e-5f);
}

// An orthographic draw over the whole 640x480 screen: the console shows its viewport's NDC
// square, cut by its scissor (Skies of Arcadia's battle results keep parts of the menu beside the
// screen). A viewport larger than the screen clips at its own edges in its NDC, the scissor at the
// screen's.
TEST(VRFrameRegion, ViewportClipIsTheViewportCutByTheScissor)
{
  const Viewport screen = MakeViewport(342, 342, 640, 480);
  const auto full = VR::CalculateVRViewportClip(screen, 342, 342, 342 + 639, 342 + 479, 342, 342);
  EXPECT_NEAR(full[0], -1.0f, 1e-6f);
  EXPECT_NEAR(full[1], 1.0f, 1e-6f);
  EXPECT_NEAR(full[2], -1.0f, 1e-6f);
  EXPECT_NEAR(full[3], 1.0f, 1e-6f);

  // A scissor wider than the screen: the viewport's own edges.
  const auto wide = VR::CalculateVRViewportClip(screen, 0, 0, 1023, 1023, 342, 342);
  EXPECT_NEAR(wide[0], -1.0f, 1e-6f);
  EXPECT_NEAR(wide[1], 1.0f, 1e-6f);
  EXPECT_NEAR(wide[2], -1.0f, 1e-6f);
  EXPECT_NEAR(wide[3], 1.0f, 1e-6f);

  // A window of the screen (Mario Kart: Double Dash!!'s item roulette): x 400..527, y 40..103.
  const auto window =
      VR::CalculateVRViewportClip(screen, 342 + 400, 342 + 40, 342 + 527, 342 + 103, 342, 342);
  EXPECT_NEAR(window[0], (400.0f - 320.0f) / 320.0f, 1e-6f);
  EXPECT_NEAR(window[1], (528.0f - 320.0f) / 320.0f, 1e-6f);
  EXPECT_NEAR(window[2], -(104.0f - 240.0f) / 240.0f, 1e-6f);
  EXPECT_NEAR(window[3], -(40.0f - 240.0f) / 240.0f, 1e-6f);

  // A viewport twice the screen's size around its centre: the scissor (the screen) is half of its
  // NDC.
  const Viewport big = MakeViewport(342 - 320, 342 - 240, 1280, 960);
  const auto half = VR::CalculateVRViewportClip(big, 342, 342, 342 + 639, 342 + 479, 342, 342);
  EXPECT_NEAR(half[0], -0.5f, 1e-6f);
  EXPECT_NEAR(half[1], 0.5f, 1e-6f);
  EXPECT_NEAR(half[2], -0.5f, 1e-6f);
  EXPECT_NEAR(half[3], 0.5f, 1e-6f);

  // No viewport: open.
  const auto none = VR::CalculateVRViewportClip(Viewport{}, 342, 342, 981, 821, 342, 342);
  EXPECT_FLOAT_EQ(none[0], -VR::VR_PANE_CLIP_OPEN);
  EXPECT_FLOAT_EQ(none[3], VR::VR_PANE_CLIP_OPEN);
}

TEST(VRFrameRegion, CoversTheFrame)
{
  // Scarface: The World Is Yours' alpha masks: x 0..640, y 0..480 of an ortho 0..640 x 0..480
  // (NDC Y up), in a 640x480 viewport at the EFB origin 342,342 (its centre at 239.5 lines).
  const VR::VRFrameRegion frame{0, 0, 640, 480, true};
  Viewport screen = MakeViewport(342, 342, 640, 480);
  screen.yOrig -= 0.5f;
  const std::array<float, 4> whole{-1.0f, 1.0f, -1.0f, 1.0f};
  EXPECT_TRUE(VR::CoversVRFrame(whole, screen, 342, 342, 981, 821, 342, 342, frame));
  // Bigger than the frame and cut by the scissor.
  EXPECT_TRUE(
      VR::CoversVRFrame({-3.0f, 3.0f, -2.0f, 2.0f}, screen, 342, 342, 981, 821, 342, 342, frame));

  // A quad of the minimap's corner (x 115..175, y 340..415) does not.
  const std::array<float, 4> corner{(115.0f - 320.0f) / 320.0f, (175.0f - 320.0f) / 320.0f,
                                    -(415.0f - 240.0f) / 240.0f, -(340.0f - 240.0f) / 240.0f};
  EXPECT_FALSE(VR::CoversVRFrame(corner, screen, 342, 342, 981, 821, 342, 342, frame));
  // Nor does the whole quad cut by a scissor of the top half, or drawn in a quarter viewport.
  EXPECT_FALSE(VR::CoversVRFrame(whole, screen, 342, 342, 981, 581, 342, 342, frame));
  EXPECT_FALSE(VR::CoversVRFrame(whole, MakeViewport(342, 342, 320, 240), 342, 342, 981, 821, 342,
                                 342, frame));
  // A frame of 448 lines (Metroid Prime Trilogy's scene) is covered by the 480-line quad.
  EXPECT_TRUE(VR::CoversVRFrame(whole, screen, 342, 342, 981, 821, 342, 342,
                                VR::VRFrameRegion{0, 16, 640, 448, true}));
  // No frame.
  EXPECT_FALSE(VR::CoversVRFrame(whole, screen, 342, 342, 981, 821, 342, 342, {}));
}

TEST(VRFrameRegion, CoversTheRectangleOfACopy)
{
  // Wii Sports' Mii select screen takes EFB 38,0 564x456 and draws it back over its whole ortho
  // width, in a 564x456 viewport at 380,342 cut by the scissor 380,342 - 943,797.
  const MathUtil::Rectangle<int> taken{38, 0, 602, 456};
  const Viewport panel = MakeViewport(380, 342, 564, 456);
  const std::array<float, 4> whole{-1.0f, 1.0f, -1.0f, 1.0f};
  EXPECT_TRUE(VR::CoversEfbRect(whole, panel, 380, 342, 943, 797, 342, 342, taken));
  const auto [left, top, right, bottom] =
      VR::GetVRDrawEfbRect(whole, panel, 380, 342, 943, 797, 342, 342);
  EXPECT_FLOAT_EQ(left, 38.0f);
  EXPECT_FLOAT_EQ(top, 0.0f);
  EXPECT_FLOAT_EQ(right, 602.0f);
  EXPECT_FLOAT_EQ(bottom, 456.0f);
  // Drawn wider, the scissor cuts it to the rectangle.
  EXPECT_TRUE(
      VR::CoversEfbRect({-1.2f, 1.2f, -1.0f, 1.0f}, panel, 380, 342, 943, 797, 342, 342, taken));

  // Over the whole frame (a frozen picture stretched over the screen), or over half of the
  // rectangle: not drawn back.
  EXPECT_FALSE(VR::CoversEfbRect(whole, MakeViewport(342, 342, 640, 456), 342, 342, 981, 797, 342,
                                 342, taken));
  EXPECT_FALSE(
      VR::CoversEfbRect({-1.0f, 0.0f, -1.0f, 1.0f}, panel, 380, 342, 943, 797, 342, 342, taken));
  // An empty rectangle is never covered.
  EXPECT_FALSE(VR::CoversEfbRect(whole, panel, 380, 342, 943, 797, 342, 342, {}));
}

TEST(VRFrameRegion, ScreenPaneReferenceUsesProjectionForPerVertexMatrixDraws)
{
  EXPECT_FLOAT_EQ(VR::CalculateVRPaneReferenceW(-25.0f, 0.5f, 10.0f), 25.0f);

  // F-Zero: near=0.1, far=90000. Per-vertex matrices leave the shared model origin at zero.
  const float fzero_far = 90000.0f;
  const float fzero_near = 0.1f;
  const float fzero_projection_z = fzero_near / (fzero_near - fzero_far);
  const float fzero_projection_w = fzero_far * fzero_projection_z;
  EXPECT_NEAR(VR::CalculateVRPaneReferenceW(0.0f, fzero_projection_z, fzero_projection_w),
              std::sqrt(fzero_near * fzero_far), 0.001f);

  // Star Fox Adventures: near=2.5, far=10000.
  const float starfox_far = 10000.0f;
  const float starfox_near = 2.5f;
  const float starfox_projection_z = starfox_near / (starfox_near - starfox_far);
  const float starfox_projection_w = starfox_far * starfox_projection_z;
  EXPECT_NEAR(VR::CalculateVRPaneReferenceW(0.0f, starfox_projection_z, starfox_projection_w),
              std::sqrt(starfox_near * starfox_far), 0.001f);
}

namespace
{
float TanDegrees(float degrees)
{
  return std::tan(degrees * 3.14159265f / 180.0f);
}

// Metroid Prime 2's world projection (hfov 73.27, vfov 55) as raw XF values.
std::array<float, 6> Prime2WorldProjection()
{
  return {
      1.0f / TanDegrees(73.27f / 2.0f), 0.0f, 1.0f / TanDegrees(55.0f / 2.0f), 0.0f, -1.0f, -0.2f};
}

// A left eye that sees farther to the left and down than to the right and up, like the PSVR2's.
VR::VREyeTangents AsymmetricLeftEye()
{
  return {.left = -TanDegrees(52.0f),
          .right = TanDegrees(42.0f),
          .up = TanDegrees(48.0f),
          .down = -TanDegrees(52.0f)};
}
}  // namespace

TEST(VRFrameRegion, GazeMappingGoesThroughBothProjections)
{
  const std::array<float, 6> game = Prime2WorldProjection();

  // An eye with the game's own FOV sees the game's screen unchanged.
  const VR::VREyeTangents same{.left = -TanDegrees(73.27f / 2.0f),
                               .right = TanDegrees(73.27f / 2.0f),
                               .up = TanDegrees(27.5f),
                               .down = -TanDegrees(27.5f)};
  const auto unchanged = VR::MapGameNDCToEyeNDC(game, same, 0.3f, -0.2f);
  EXPECT_NEAR(unchanged[0], 0.3f, 1e-5f);
  EXPECT_NEAR(unchanged[1], -0.2f, 1e-5f);

  // Straight ahead is right of and above the asymmetric eye's image centre.
  const auto center = VR::MapGameNDCToEyeNDC(game, AsymmetricLeftEye(), 0.0f, 0.0f);
  EXPECT_NEAR(center[0], 0.17407f, 1e-4f);
  EXPECT_NEAR(center[1], 0.07083f, 1e-4f);
  const auto off_center = VR::MapGameNDCToEyeNDC(game, AsymmetricLeftEye(), 0.5f, 0.25f);
  EXPECT_NEAR(off_center[0], 0.51513f, 1e-4f);
  EXPECT_NEAR(off_center[1], 0.17971f, 1e-4f);
}

// Echoes copies a 32x64 block at the centre of its 640x448 scene to find the object under the
// scan reticle; in the left eye's image that direction is 56 pixels right and 16 up.
TEST(VRFrameRegion, GazeCopyRectangleMovesToStraightAhead)
{
  const VR::VRFrameRegion frame{.left = 0, .top = 0, .width = 640, .height = 448, .valid = true};
  const MathUtil::Rectangle<int> block{304, 192, 336, 256};

  EXPECT_EQ(VR::MapVRGazeCopyRectangle(block, frame, Prime2WorldProjection(), AsymmetricLeftEye()),
            (MathUtil::Rectangle<int>{360, 176, 392, 240}));

  // It stays inside the frame.
  const VR::VREyeTangents far_left{.left = -TanDegrees(80.0f),
                                   .right = TanDegrees(5.0f),
                                   .up = TanDegrees(45.0f),
                                   .down = -TanDegrees(45.0f)};
  const MathUtil::Rectangle<int> clamped =
      VR::MapVRGazeCopyRectangle(block, frame, Prime2WorldProjection(), far_left);
  EXPECT_EQ(clamped.right, 640);
  EXPECT_EQ(clamped.GetWidth(), 32);

  // Unknown frame: unchanged.
  EXPECT_EQ(VR::MapVRGazeCopyRectangle(block, VR::VRFrameRegion{}, Prime2WorldProjection(),
                                       AsymmetricLeftEye()),
            block);
}

namespace
{
// OpenXRManager::GetEyeProjectionRows for an eye at the game camera, turned left by yaw degrees.
VR::VREyeViewRows TurnedEyeRows(const VR::VREyeTangents& eye, float yaw_degrees)
{
  const float c = std::cos(yaw_degrees * 3.14159265f / 180.0f);
  const float s = std::sin(yaw_degrees * 3.14159265f / 180.0f);
  // The eye's axes in view space, as columns: a rotation about +Y.
  const float m[3][3] = {{c, 0.0f, s}, {0.0f, 1.0f, 0.0f}, {-s, 0.0f, c}};
  const float p0x = 2.0f / (eye.right - eye.left);
  const float p0z = (eye.right + eye.left) / (eye.right - eye.left);
  const float p1y = 2.0f / (eye.up - eye.down);
  const float p1z = (eye.up + eye.down) / (eye.up - eye.down);
  return {.x = {m[0][0] * p0x + m[0][2] * p0z, m[1][0] * p0x + m[1][2] * p0z,
                m[2][0] * p0x + m[2][2] * p0z, 0.0f},
          .y = {m[0][1] * p1y + m[0][2] * p1z, m[1][1] * p1y + m[1][2] * p1z,
                m[2][1] * p1y + m[2][2] * p1z, 0.0f},
          .z = {m[0][2], m[1][2], m[2][2], 0.0f}};
}
}  // namespace

TEST(VRFrameRegion, ViewMappingFollowsTheHeadTurn)
{
  const std::array<float, 6> game = Prime2WorldProjection();
  const VR::VREyeTangents eye = AsymmetricLeftEye();

  // Looking along the game camera, the eye's view is the tangent mapping.
  const auto straight = VR::MapGameNDCToEyeViewNDC(game, TurnedEyeRows(eye, 0.0f), 0.5f, 0.25f);
  const auto gaze = VR::MapGameNDCToEyeNDC(game, eye, 0.5f, 0.25f);
  EXPECT_NEAR(straight[0], gaze[0], 1e-5f);
  EXPECT_NEAR(straight[1], gaze[1], 1e-5f);

  // With the head turned 10 degrees left, the game's screen centre is 10 degrees right of the
  // eye's straight ahead.
  const auto turned = VR::MapGameNDCToEyeViewNDC(game, TurnedEyeRows(eye, 10.0f), 0.0f, 0.0f);
  EXPECT_NEAR(turned[0], 2.0f * (TanDegrees(10.0f) - eye.left) / (eye.right - eye.left) - 1.0f,
              1e-4f);

  // Behind the eye: no place in its image, and a copy rectangle stays where it is.
  EXPECT_TRUE(std::isnan(VR::MapGameNDCToEyeViewNDC(game, TurnedEyeRows(eye, 180.0f), 0, 0)[0]));
  const VR::VRFrameRegion frame{.left = 0, .top = 0, .width = 640, .height = 448, .valid = true};
  const MathUtil::Rectangle<int> block{270, 204, 302, 236};
  EXPECT_EQ(VR::MapVRViewCopyRectangle(block, frame, game, TurnedEyeRows(eye, 180.0f)), block);

  // Without a head turn the view mapping moves a block like the gaze mapping.
  EXPECT_EQ(VR::MapVRViewCopyRectangle(block, frame, game, TurnedEyeRows(eye, 0.0f)),
            VR::MapVRGazeCopyRectangle(block, frame, game, eye));
}

// The blocks Metroid Prime 2 and 3 read back under their reticles, and the copies that must stay
// where they are.
TEST(VRFrameRegion, ReticleCopyRectangles)
{
  const VR::VRFrameRegion frame{.left = 0, .top = 0, .width = 640, .height = 448, .valid = true};
  // Echoes: the scan block and the scan box's view, centred.
  EXPECT_TRUE(VR::IsVRReticleCopyRectangle({304, 192, 336, 256}, frame));
  EXPECT_TRUE(VR::IsVRReticleCopyRectangle({216, 178, 424, 270}, frame));
  // Corruption: a block under the pointer.
  EXPECT_TRUE(VR::IsVRReticleCopyRectangle({270, 204, 302, 236}, frame));
  EXPECT_TRUE(VR::IsVRReticleCopyRectangle({382, 350, 414, 382}, frame));
  // A quarter of the scene, render-to-texture passes and downscaled buffers at the edges, a
  // centred copy bigger than half the frame.
  EXPECT_FALSE(VR::IsVRReticleCopyRectangle({0, 0, 320, 224}, frame));
  EXPECT_FALSE(VR::IsVRReticleCopyRectangle({0, 384, 64, 448}, frame));
  EXPECT_FALSE(VR::IsVRReticleCopyRectangle({0, 416, 32, 448}, frame));
  EXPECT_FALSE(VR::IsVRReticleCopyRectangle({0, 0, 160, 112}, frame));
  EXPECT_FALSE(VR::IsVRReticleCopyRectangle({114, 86, 522, 372}, frame));
  EXPECT_FALSE(VR::IsVRReticleCopyRectangle({270, 204, 302, 236}, VR::VRFrameRegion{}));

  // Centred: Echoes' scan blocks, the Trilogy's scan box views (Prime, Echoes); not the blocks
  // under the Trilogy's or Corruption's pointer, nor Echoes' sun glare test (a block around the
  // sun, restored in place by the game; GameCube, Trilogy).
  EXPECT_TRUE(VR::IsVRCentredCopyRectangle({304, 192, 336, 256}, frame));
  EXPECT_TRUE(VR::IsVRCentredCopyRectangle({216, 178, 424, 270}, frame));
  EXPECT_TRUE(VR::IsVRCentredCopyRectangle({266, 176, 374, 272}, frame));
  EXPECT_TRUE(VR::IsVRCentredCopyRectangle({276, 184, 364, 264}, frame));
  EXPECT_FALSE(VR::IsVRCentredCopyRectangle({350, 206, 382, 270}, frame));
  EXPECT_FALSE(VR::IsVRCentredCopyRectangle({270, 204, 302, 236}, frame));
  EXPECT_FALSE(VR::IsVRCentredCopyRectangle({390, 76, 454, 140}, frame));
  EXPECT_TRUE(VR::IsVRReticleCopyRectangle({390, 76, 454, 140}, frame));
  EXPECT_FALSE(VR::IsVRCentredCopyRectangle({326, 92, 390, 156}, frame));
  EXPECT_TRUE(VR::IsVRReticleCopyRectangle({326, 92, 390, 156}, frame));

  // Blocks drawn back in place (PerEyeScreenCopies): Metroid Prime's charged shot warp (192x192,
  // also cut at the frame's edge), Echoes' sun glare test; not a quarter-size effect buffer nor a
  // copy wider than a third of the frame.
  EXPECT_TRUE(VR::IsVRPerEyeCopyRectangle({232, 140, 424, 332}, frame));
  EXPECT_TRUE(VR::IsVRPerEyeCopyRectangle({0, 140, 100, 332}, frame));
  EXPECT_TRUE(VR::IsVRPerEyeCopyRectangle({390, 76, 454, 140}, frame));
  EXPECT_FALSE(VR::IsVRPerEyeCopyRectangle({0, 0, 320, 224}, frame));
  EXPECT_FALSE(VR::IsVRPerEyeCopyRectangle({200, 140, 440, 332}, frame));
  EXPECT_FALSE(VR::IsVRPerEyeCopyRectangle({232, 140, 232, 332}, frame));
  EXPECT_FALSE(VR::IsVRPerEyeCopyRectangle({232, 140, 424, 332}, VR::VRFrameRegion{}));
  EXPECT_FALSE(VR::IsVRCentredCopyRectangle({114, 86, 522, 372}, frame));
  EXPECT_FALSE(VR::IsVRCentredCopyRectangle({304, 192, 336, 256}, VR::VRFrameRegion{}));
}

// The Mii library composes faces with an orthographic projection over the whole frame and a
// scissor clipping it to a small box at the EFB's corner (Wii Sports: 64x64 in a 608x448
// viewport), then copies the box: a render-to-texture pass. The same scissor elsewhere, or one
// as large as the viewport, is not.
TEST(VRFrameRegion, SmallScissorAtTheCornerIsRenderToTexture)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 456);
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(0, 0, 608, 448), ScissorOf(0, 0, 64, 64), 0, 0),
            VR::VRViewportClass::RenderToTexture);
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(0, 0, 608, 448), ScissorOf(0, 0, 8, 8), 0, 0),
            VR::VRViewportClass::RenderToTexture);
  // With the EFB origin offset (342) the game's raw coordinates.
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(342, 342, 608, 448), ScissorOf(342, 342, 64, 64),
                                   342, 342),
            VR::VRViewportClass::RenderToTexture);
  EXPECT_NE(VR::ClassifyVRViewport(MakeViewport(0, 0, 608, 448), ScissorOf(40, 40, 64, 64), 0, 0),
            VR::VRViewportClass::RenderToTexture);
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(0, 0, 640, 456), ScissorOf(0, 0, 640, 456), 0, 0),
            VR::VRViewportClass::MainScene);
  EXPECT_NE(VR::ClassifyVRViewport(MakeViewport(0, 0, 300, 200), ScissorOf(0, 0, 300, 200), 0, 0),
            VR::VRViewportClass::RenderToTexture);
}

// Wii Sports' Boxing draws each boxer of its "VS" screen in a 350x456 pane at the EFB's corner,
// copies the pane to a texture and composes both copies on the screen: the pane is a render
// target from the frame after the copy, not the left half of a split screen.
TEST(VRFrameRegion, PaneCopiedToATextureIsRenderToTexture)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 456);
  const Viewport pane = MakeViewport(342, 342, 350, 456);
  const VR::VRScissor pane_scissor = ScissorOf(342, 342, 350, 456);
  EXPECT_EQ(VR::ClassifyVRViewport(pane, pane_scissor, 342, 342), VR::VRViewportClass::SplitScreen);

  // The copies count once the frame is complete (its XFB copy).
  VR::NotifyVRTextureCopyRegion(0, 0, 350, 456);
  VR::NotifyVRTextureCopyRegion(0, 0, 175, 228);
  EXPECT_EQ(VR::ClassifyVRViewport(pane, pane_scissor, 342, 342), VR::VRViewportClass::SplitScreen);
  VR::NotifyVRXFBCopyRegion(0, 0, 640, 456);
  EXPECT_EQ(VR::ClassifyVRViewport(pane, pane_scissor, 342, 342),
            VR::VRViewportClass::RenderToTexture);
  // Another pane, the whole frame and a letterboxed scene copied whole stay what they are.
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(342, 342, 320, 456), ScissorOf(342, 342, 320, 456),
                                   342, 342),
            VR::VRViewportClass::SplitScreen);
  VR::NotifyVRTextureCopyRegion(0, 0, 640, 456);
  VR::NotifyVRTextureCopyRegion(0, 0, 640, 400);
  VR::NotifyVRXFBCopyRegion(0, 0, 640, 456);
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(342, 342, 640, 456), ScissorOf(342, 342, 640, 456),
                                   342, 342),
            VR::VRViewportClass::MainScene);
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(342, 342, 640, 400), ScissorOf(342, 342, 640, 400),
                                   342, 342),
            VR::VRViewportClass::Letterboxed);
  // Copied in one of the last four frames: still a render target (Wii Sports Resort renders its
  // water panes on alternate frames).
  EXPECT_EQ(VR::ClassifyVRViewport(pane, pane_scissor, 342, 342),
            VR::VRViewportClass::RenderToTexture);
  VR::NotifyVRXFBCopyRegion(0, 0, 640, 456);
  VR::NotifyVRXFBCopyRegion(0, 0, 640, 456);
  EXPECT_EQ(VR::ClassifyVRViewport(pane, pane_scissor, 342, 342),
            VR::VRViewportClass::RenderToTexture);
  // Four frames without it: a split-screen half again.
  VR::NotifyVRXFBCopyRegion(0, 0, 640, 456);
  EXPECT_EQ(VR::ClassifyVRViewport(pane, pane_scissor, 342, 342), VR::VRViewportClass::SplitScreen);
  // A copied pane away from the corner is not taken for a render target.
  VR::NotifyVRTextureCopyRegion(320, 0, 640, 456);
  VR::NotifyVRXFBCopyRegion(0, 0, 640, 456);
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(662, 342, 320, 456), ScissorOf(662, 342, 320, 456),
                                   342, 342),
            VR::VRViewportClass::SplitScreen);
}

// SpongeBob's Boating Bash renders its shadow map from the light in a 504x504 pane 4 pixels in from
// the EFB's corner, then copies 512x512 from the corner: a render target, drawn with the game's
// projection, not the left half of a split screen. A band wider than 8 pixels, or a copy away from
// the corner, is not one.
TEST(VRFrameRegion, PaneInsideACopiedGuardBandIsRenderToTexture)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 480);
  const Viewport shadow_map = MakeViewport(346, 346, 504, 504);
  const VR::VRScissor shadow_scissor = ScissorOf(346, 346, 504, 504);
  EXPECT_EQ(VR::ClassifyVRViewport(shadow_map, shadow_scissor, 342, 342),
            VR::VRViewportClass::SplitScreen);
  VR::NotifyVRTextureCopyRegion(0, 0, 512, 512);
  VR::NotifyVRXFBCopyRegion(0, 0, 640, 480);
  EXPECT_EQ(VR::ClassifyVRViewport(shadow_map, shadow_scissor, 342, 342),
            VR::VRViewportClass::RenderToTexture);
  // 12 pixels in: not a guard band.
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(354, 354, 488, 488), ScissorOf(354, 354, 488, 488),
                                   342, 342),
            VR::VRViewportClass::SplitScreen);

  VR::ResetVRFrameRegion();
  LatchDisplayRegion(640, 480);
  VR::NotifyVRTextureCopyRegion(4, 4, 512, 512);
  VR::NotifyVRXFBCopyRegion(0, 0, 640, 480);
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(350, 350, 504, 504), ScissorOf(350, 350, 504, 504),
                                   342, 342),
            VR::VRViewportClass::SplitScreen);
}

// Wii Sports Resort draws the textures that light its Miis in a full-width 608x72 band under its
// 456-line frame: outside the displayed region, not a letterboxed scene.
TEST(VRFrameRegion, FullWidthBandUnderTheFrameIsOffscreen)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(608, 456);
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(342, 798, 608, 72), ScissorOf(342, 798, 608, 72),
                                   342, 342),
            VR::VRViewportClass::Offscreen);
  // The same band inside the frame is still a letterboxed scene.
  EXPECT_EQ(VR::ClassifyVRViewport(MakeViewport(342, 600, 608, 72), ScissorOf(342, 600, 608, 72),
                                   342, 342),
            VR::VRViewportClass::Letterboxed);
}

// Wii Sports Resort's Wakeboarding renders the scene for its water into a 152x114 pane on one
// frame and a 304x228 pane on the next, each copied at the end of its frame: during either frame
// the last copy of its pane is two frames old, and both panes are render targets.
TEST(VRFrameRegion, PanesCopiedOnAlternateFramesAreRenderTargets)
{
  VR::ResetVRFrameRegion();
  LatchDisplayRegion(608, 456);
  const Viewport small_pane = MakeViewport(342, 342, 152, 114);
  const Viewport half_pane = MakeViewport(342, 342, 304, 228);
  const VR::VRScissor scissor = ScissorOf(342, 342, 608, 456);
  for (int frame = 0; frame < 6; ++frame)
  {
    const bool small = frame % 2 == 0;
    if (frame >= 2)
    {
      EXPECT_EQ(VR::ClassifyVRViewport(small ? small_pane : half_pane, scissor, 342, 342),
                VR::VRViewportClass::RenderToTexture);
    }
    if (small)
      VR::NotifyVRTextureCopyRegion(0, 0, 152, 114);
    else
      VR::NotifyVRTextureCopyRegion(0, 0, 304, 228);
    VR::NotifyVRXFBCopyRegion(0, 0, 608, 456);
  }
}

TEST(VRFrameRegion, ScenePlacementPutsAScreenPointWhereTheCameraShowsIt)
{
  // The scene drawn in a 640x480 viewport at (342, 342) with a perspective of x scale 1.2,
  // y scale 1.6 and small offsets; a 2D draw over the right half of the scene.
  VR::VRSceneView scene;
  scene.projection = {1.2f, 0.05f, 1.6f, -0.02f};
  scene.center_x = 320.0f;
  scene.center_y = 240.0f;
  scene.half_width = 320.0f;
  scene.half_height = -240.0f;
  const Viewport draw = MakeViewport(342 + 320, 342, 320, 480);
  const float depth = 31.0f;
  const auto placement = VR::CalculateVRScenePlacement(scene, draw, 342, 342, depth);
  ASSERT_TRUE(placement.has_value());
  for (const float u : {-1.0f, 0.0f, 0.7f})
  {
    for (const float v : {-1.0f, 0.3f, 1.0f})
    {
      // The draw's point on the plane, in the camera's view space.
      const float x = (u * placement->remap[0] + placement->remap[2]) * placement->screen[0];
      const float y = (v * placement->remap[1] + placement->remap[3]) * placement->screen[1];
      // The camera projects it to the same EFB pixel as the draw's NDC.
      const float ndc_x = scene.projection[0] * x / depth - scene.projection[1];
      const float ndc_y = scene.projection[2] * y / depth - scene.projection[3];
      const float draw_px = draw.xOrig - 342 + u * draw.wd;
      const float draw_py = draw.yOrig - 342 + v * draw.ht;
      EXPECT_NEAR(scene.center_x + ndc_x * scene.half_width, draw_px, 1e-3f);
      EXPECT_NEAR(scene.center_y + ndc_y * scene.half_height, draw_py, 1e-3f);
    }
  }
  EXPECT_FLOAT_EQ(placement->screen[2], depth);
}

TEST(VRFrameRegion, ScenePlacementNeedsAUsableView)
{
  VR::VRSceneView scene;
  scene.projection = {1.2f, 0.0f, 1.6f, 0.0f};
  scene.center_x = 320.0f;
  scene.center_y = 240.0f;
  scene.half_width = 320.0f;
  scene.half_height = -240.0f;
  const Viewport draw = MakeViewport(0, 0, 640, 480);
  EXPECT_FALSE(VR::CalculateVRScenePlacement(scene, draw, 0, 0, 0.0f).has_value());
  EXPECT_FALSE(VR::CalculateVRScenePlacement(scene, draw, 0, 0, NAN).has_value());
  scene.half_width = 0.0f;
  EXPECT_FALSE(VR::CalculateVRScenePlacement(scene, draw, 0, 0, 31.0f).has_value());
}

TEST(VRFrameRegion, SceneDepthPlacementPutsADrawnPointBackWhereTheCameraSawIt)
{
  // The scene drawn in a 640x480 viewport at (342, 342) with a perspective of x scale 1.2, y scale
  // 1.6, small offsets, near 100 and far 20000 (GX: depth -1 at the near plane, 0 at the far one).
  VR::VRSceneView scene;
  scene.projection = {1.2f, 0.05f, 1.6f, -0.02f};
  scene.center_x = 320.0f;
  scene.center_y = 240.0f;
  scene.half_width = 320.0f;
  scene.half_height = -240.0f;
  const float near_z = 100.0f;
  const float far_z = 20000.0f;
  const std::array<float, 2> scene_depth = {-near_z / (far_z - near_z),
                                            -near_z * far_z / (far_z - near_z)};
  // A 2D draw over the right half of the scene, as Wii64 sends triangles divided by W: x and y
  // in -1..1, z from 1 at the near plane to -1 at the far one, with a small depth offset.
  const Viewport draw = MakeViewport(342 + 320, 342, 320, 480);
  const std::array<float, 6> ortho = {2.0f, -0.4f, -1.5f, 0.1f, -0.5f, -0.5002f};
  const auto placement =
      VR::CalculateVRSceneDepthPlacement(scene, scene_depth, ortho, draw, 342, 342);
  ASSERT_TRUE(placement.has_value());
  for (const std::array<float, 3>& point :
       {std::array<float, 3>{40.0f, -15.0f, 700.0f}, std::array<float, 3>{-300.0f, 120.0f, 2500.0f},
        std::array<float, 3>{5.0f, 2.0f, 150.0f}})
  {
    const float w = point[2];
    // Where the camera shows the point, and the depth it writes.
    const float ndc_x = scene.projection[0] * point[0] / w - scene.projection[1];
    const float ndc_y = scene.projection[2] * point[1] / w - scene.projection[3];
    const float depth = -scene_depth[0] + scene_depth[1] / w;
    // The draw's vertex at that pixel and depth.
    const float u = (scene.center_x + ndc_x * scene.half_width - (draw.xOrig - 342)) / draw.wd;
    const float v = (scene.center_y + ndc_y * scene.half_height - (draw.yOrig - 342)) / draw.ht;
    const float x = (u - ortho[1]) / ortho[0];
    const float y = (v - ortho[3]) / ortho[2];
    const float z = (depth - ortho[5]) / ortho[4];
    const float placed_w = 1.0f / (placement->depth[0] * z + placement->depth[1]);
    EXPECT_NEAR(placed_w, w, w * 1e-3f);
    EXPECT_NEAR(placed_w * (placement->xy[0] * x + placement->xy[2]), point[0], w * 1e-3f);
    EXPECT_NEAR(placed_w * (placement->xy[1] * y + placement->xy[3]), point[1], w * 1e-3f);
  }

  // Not without a depth encoding or a usable view.
  EXPECT_FALSE(
      VR::CalculateVRSceneDepthPlacement(scene, {0.0f, 0.0f}, ortho, draw, 342, 342).has_value());
  scene.half_width = 0.0f;
  EXPECT_FALSE(
      VR::CalculateVRSceneDepthPlacement(scene, scene_depth, ortho, draw, 342, 342).has_value());
}

TEST(VRFrameRegion, N64ViewRemapTakesWii64PositionsBackToTheGameCamera)
{
  // Super Mario 64: 45 degrees vertical, 4:3, so about 57.8 degrees horizontal. Wii64 sends a
  // point of the game camera's view (x, y, z) as the N64's clip coordinates (sx x, sy y, z), with
  // the GX projection {1, 0, 1, 0}.
  constexpr float PI = 3.14159265358979f;
  const float sy = 1.0f / std::tan(22.5f * PI / 180.0f);
  const float sx = sy * 0.75f;
  const float hfov = 2.0f * std::atan(1.0f / sx) * 180.0f / PI;
  const std::array<float, 4> wii64 = {1.0f, 0.0f, 1.0f, 0.0f};
  const auto remap = VR::CalculateVRN64ViewRemap(wii64, hfov);
  ASSERT_TRUE(remap.has_value());
  const std::array<float, 3> point = {35.0f, -20.0f, -400.0f};
  const float sent_x = sx * point[0];
  const float sent_y = sy * point[1];
  EXPECT_NEAR(sent_x * (*remap)[0] + point[2] * (*remap)[2], point[0], 1e-3f);
  EXPECT_NEAR(sent_y * (*remap)[1] + point[2] * (*remap)[3], point[1], 1e-3f);

  // The Virtual Console's projection {1, 1, 1, 1}: clip x = x + z.
  const std::array<float, 4> vc = {1.0f, 1.0f, 1.0f, 1.0f};
  const auto vc_remap = VR::CalculateVRN64ViewRemap(vc, hfov);
  ASSERT_TRUE(vc_remap.has_value());
  const float vc_x = sx * point[0] - point[2];
  const float vc_y = sy * point[1] - point[2];
  EXPECT_NEAR(vc_x * (*vc_remap)[0] + point[2] * (*vc_remap)[2], point[0], 1e-3f);
  EXPECT_NEAR(vc_y * (*vc_remap)[1] + point[2] * (*vc_remap)[3], point[1], 1e-3f);

  // An eye row applied to the remapped point, or the remapped row to the sent one: the same.
  const std::array<float, 4> row = {0.8f, -0.1f, 0.3f, 12.0f};
  const auto remapped_row = VR::ApplyVRN64ViewRemapToRow(row, *remap);
  EXPECT_NEAR(remapped_row[0] * sent_x + remapped_row[1] * sent_y + remapped_row[2] * point[2] +
                  remapped_row[3],
              row[0] * point[0] + row[1] * point[1] + row[2] * point[2] + row[3], 1e-2f);

  // After a Scene placement whose view point is w (x a + c), w (y b + d), -w.
  const std::array<float, 4> placement = {0.7f, -1.3f, 0.2f, 0.05f};
  const auto combined = VR::ApplyVRN64ViewRemap(placement, *vc_remap);
  const float w = 250.0f;
  const float x = 0.4f;
  const float y = -0.6f;
  const float placed_x = w * (x * placement[0] + placement[2]);
  const float placed_y = w * (y * placement[1] + placement[3]);
  EXPECT_NEAR(w * (x * combined[0] + combined[2]), placed_x * (*vc_remap)[0] - w * (*vc_remap)[2],
              1e-3f);
  EXPECT_NEAR(w * (y * combined[1] + combined[3]), placed_y * (*vc_remap)[1] - w * (*vc_remap)[3],
              1e-3f);

  // 90 degrees: the 4:3 correction alone. Off, out of range or another projection: nothing.
  const auto ninety = VR::CalculateVRN64ViewRemap(wii64, 90.0f);
  ASSERT_TRUE(ninety.has_value());
  EXPECT_NEAR((*ninety)[0], 1.0f, 1e-5f);
  EXPECT_NEAR((*ninety)[1], 0.75f, 1e-5f);
  EXPECT_FALSE(VR::CalculateVRN64ViewRemap(wii64, 0.0f).has_value());
  EXPECT_FALSE(VR::CalculateVRN64ViewRemap(wii64, 180.0f).has_value());
  EXPECT_FALSE(VR::CalculateVRN64ViewRemap({1.2f, 0.0f, 1.6f, 0.0f}, 60.0f).has_value());
  EXPECT_FALSE(VR::CalculateVRN64ViewRemap({1.0f, 0.0f, 1.0f, 1.0f}, 60.0f).has_value());
}

TEST(VRFrameRegion, SceneScissorWindowIsAPortalNotTheViewportNorBars)
{
  // Wii64's viewport for an N64 picture: 640x480 at the EFB origin (342, 342).
  const Viewport viewport = MakeViewport(342, 342, 640, 480);
  // Perfect Dark's room seen through a doorway: a 6x82 box.
  EXPECT_TRUE(VR::IsVRSceneScissorWindow(viewport, {708, 387, 713, 468}, 342, 342));
  // A quarter of the picture (a split screen's player).
  EXPECT_TRUE(VR::IsVRSceneScissorWindow(viewport, ScissorOf(342, 342, 320, 240), 342, 342));
  // The whole viewport, or more, and a pixel short on an edge: no window.
  EXPECT_FALSE(VR::IsVRSceneScissorWindow(viewport, ScissorOf(342, 342, 640, 480), 342, 342));
  EXPECT_FALSE(VR::IsVRSceneScissorWindow(viewport, ScissorOf(0, 0, 1024, 1024), 342, 342));
  EXPECT_FALSE(VR::IsVRSceneScissorWindow(viewport, ScissorOf(343, 342, 639, 480), 342, 342));
  // Cinematic bars (the whole width, 85 % of the height) and the N64's own border (8 lines at the
  // top and bottom): Remove Bars' business.
  EXPECT_FALSE(VR::IsVRSceneScissorWindow(viewport, ScissorOf(342, 378, 640, 408), 342, 342));
  EXPECT_FALSE(VR::IsVRSceneScissorWindow(viewport, ScissorOf(342, 358, 640, 448), 342, 342));
}

TEST(VRFrameRegion, PaneClipFollowsTheDrawToTheSceneAndOpenEdgesStayOpen)
{
  // A clip given in pane coordinates (identity remap) moved to a remap of half scale and an
  // offset; the y axis is mirrored (negative scale), so its edges swap.
  const std::array<float, 4> from = {1.0f, 1.0f, 0.0f, 0.0f};
  const std::array<float, 4> to = {0.5f, -0.5f, 0.25f, 0.1f};
  const std::array<float, 4> clip = {-0.5f, VR::VR_PANE_CLIP_OPEN, -1.0f, 0.6f};
  const std::array<float, 4> out = VR::RemapVRPaneClip(clip, from, to);
  EXPECT_FLOAT_EQ(out[0], 0.0f);
  EXPECT_FLOAT_EQ(out[1], VR::VR_PANE_CLIP_OPEN);
  EXPECT_FLOAT_EQ(out[2], -0.2f);
  EXPECT_FLOAT_EQ(out[3], 0.6f);
}
