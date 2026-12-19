// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRFrameRegion.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>

#include "Common/Logging/Log.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/VideoCommon.h"
#include "VideoCommon/VideoConfig.h"
#include "VideoCommon/XFMemory.h"

namespace VR
{
namespace
{
// The frames go on the flat panel (SetVRNativeFrames).
bool s_native_frames = false;
// Read by the VR menu.
std::atomic<bool> s_n64_projection_seen = false;
// Union of the XFB copy rects seen since the current frame's first copy.
VRFrameRegion s_pending{};
// Previous completed frame's display region — what consumers read.
VRFrameRegion s_current{};

struct SceneRegionSample
{
  VRFrameRegion region{};
  u32 draw_count = 0;
};

// A game can change viewport several times in one frame (world, weapon, HUD, effect
// buffers). Counting actual draws makes the world viewport win without relying on shader
// hashes or game-specific dimensions.
constexpr size_t MAX_SCENE_REGION_SAMPLES = 8;
struct SceneRegionSamples
{
  std::array<SceneRegionSample, MAX_SCENE_REGION_SAMPLES> samples{};
  size_t count = 0;
};
// The perspective draws' viewports (ObserveVRPerspectiveViewport), and those of the 3D and 2D
// draws projected for the headset (ObserveVRCanvasViewport), since the last XFB copy.
SceneRegionSamples s_scene_regions{};
SceneRegionSamples s_canvas_3d_regions{};
SceneRegionSamples s_canvas_2d_regions{};

VRFrameRegion s_last_presentation_source{};
VRFrameRegion s_last_presentation_xfb{};

// The distinct rectangles (EFB pixels) of the EFB->texture copies of the frame being drawn, and
// of the last completed frames, which the classifier reads. Several frames, because a game can
// render its panes on alternate frames: Wii Sports Resort's Wakeboarding copies a 152x114
// reflection on one frame and a 304x228 view under the water on the next.
constexpr size_t MAX_TEXTURE_COPIES = 16;
constexpr size_t TEXTURE_COPY_FRAMES = 4;
struct TextureCopies
{
  std::array<MathUtil::Rectangle<int>, MAX_TEXTURE_COPIES> rects{};
  size_t count = 0;
};
TextureCopies s_pending_texture_copies{};
std::array<TextureCopies, TEXTURE_COPY_FRAMES> s_recent_texture_copies{};
size_t s_next_recent_texture_copies = 0;

bool SameRegion(const VRFrameRegion& a, const VRFrameRegion& b)
{
  return a.left == b.left && a.top == b.top && a.width == b.width && a.height == b.height;
}

// Whether the viewport is a pane at the EFB's top-left corner which one of the last completed
// frames copied whole to a texture: Wii Sports' Boxing draws each boxer of its "VS" screen in a
// 350x456 pane there, blurs it and copies it, then composes both copies on the screen. Also a pane
// inside such a copy with a band of up to COPIED_PANE_GUARD pixels around it: SpongeBob's Boating
// Bash renders its shadow map in a 504x504 pane 4 pixels in from the corner and copies 512x512.
constexpr int COPIED_PANE_GUARD = 8;

bool IsCopiedPane(const Viewport& v, int x_off, int y_off)
{
  const int left = static_cast<int>(std::lround(v.xOrig - std::fabs(v.wd))) - x_off;
  const int top = static_cast<int>(std::lround(v.yOrig - std::fabs(v.ht))) - y_off;
  const int right = left + static_cast<int>(std::lround(2.0f * std::fabs(v.wd)));
  const int bottom = top + static_cast<int>(std::lround(2.0f * std::fabs(v.ht)));
  if (left < -1 || top < -1 || left > COPIED_PANE_GUARD + 1 || top > COPIED_PANE_GUARD + 1)
    return false;
  const auto guard = [](int inside) { return inside >= 0 && inside <= COPIED_PANE_GUARD; };
  for (const TextureCopies& frame_copies : s_recent_texture_copies)
  {
    for (size_t i = 0; i < frame_copies.count; ++i)
    {
      const MathUtil::Rectangle<int>& copy = frame_copies.rects[i];
      if (std::abs(copy.left - left) <= 1 && std::abs(copy.top - top) <= 1 &&
          std::abs(copy.right - right) <= 1 && std::abs(copy.bottom - bottom) <= 1)
      {
        return true;
      }
      if (std::abs(copy.left) <= 1 && std::abs(copy.top) <= 1 && guard(left - copy.left) &&
          guard(top - copy.top) && guard(copy.right - right) && guard(copy.bottom - bottom))
      {
        return true;
      }
    }
  }
  return false;
}
}  // namespace

void NotifyVRXFBCopyRegion(int left, int top, int right, int bottom)
{
  const int width = right - left;
  const int height = bottom - top;
  if (width <= 0 || height <= 0)
    return;

  // Games copy the strips of one picture top-down, each one where the last one ended (give or
  // take a line). Any other copy starts a new frame: one at or above the pending union, and one
  // that overlaps it (Rogue Leader's gameplay copies lines 16 to 466, after a picture that started
  // at line 0: taken for a strip, it never ended the frame and the display region stayed the old
  // one).
  constexpr int STRIP_OVERLAP_LINES = 2;
  if (!s_pending.valid || top <= s_pending.top ||
      top < s_pending.top + s_pending.height - STRIP_OVERLAP_LINES)
  {
    // First copy of a new frame. Commit the finished union.
    s_recent_texture_copies[s_next_recent_texture_copies] = s_pending_texture_copies;
    s_next_recent_texture_copies = (s_next_recent_texture_copies + 1) % TEXTURE_COPY_FRAMES;
    s_pending_texture_copies = {};
    if (s_pending.valid)
    {
      if (!SameRegion(s_pending, s_current))
      {
        INFO_LOG_FMT(VIDEO, "VR_FRAME: display region {}x{} at ({},{})", s_pending.width,
                     s_pending.height, s_pending.left, s_pending.top);
      }
      s_current = s_pending;
      s_current.valid = true;
    }
    s_pending = VRFrameRegion{left, top, width, height, true};
  }
  else
  {
    // Additional strip of the same frame (hybrid-XFB games copy the display in pieces).
    const int new_left = std::min(s_pending.left, left);
    const int new_top = std::min(s_pending.top, top);
    const int new_right = std::max(s_pending.left + s_pending.width, right);
    const int new_bottom = std::max(s_pending.top + s_pending.height, bottom);
    s_pending = VRFrameRegion{new_left, new_top, new_right - new_left, new_bottom - new_top, true};
  }
}

void SetVRNativeFrames(bool native)
{
  s_native_frames = native;
}

bool IsVRNativeFrames()
{
  return s_native_frames;
}

VRFrameRegion GetVRFrameRegion()
{
  return s_current;
}

void ResetVRFrameRegion()
{
  s_native_frames = false;
  s_n64_projection_seen = false;
  s_pending = VRFrameRegion{};
  s_current = VRFrameRegion{};
  s_scene_regions = {};
  s_canvas_3d_regions = {};
  s_canvas_2d_regions = {};
  s_last_presentation_source = VRFrameRegion{};
  s_last_presentation_xfb = VRFrameRegion{};
  s_pending_texture_copies = {};
  s_recent_texture_copies = {};
  s_next_recent_texture_copies = 0;
}

void NotifyVRTextureCopyRegion(int left, int top, int right, int bottom)
{
  if (right <= left || bottom <= top)
    return;
  const MathUtil::Rectangle<int> rect{left, top, right, bottom};
  for (size_t i = 0; i < s_pending_texture_copies.count; ++i)
  {
    if (s_pending_texture_copies.rects[i] == rect)
      return;
  }
  if (s_pending_texture_copies.count < MAX_TEXTURE_COPIES)
    s_pending_texture_copies.rects[s_pending_texture_copies.count++] = rect;
}

VRScissor GetVRScissor()
{
  return {static_cast<int>(bpmem.scissorTL.x), static_cast<int>(bpmem.scissorTL.y),
          static_cast<int>(bpmem.scissorBR.x), static_cast<int>(bpmem.scissorBR.y)};
}

// Port of Hydra's SetViewportType (VertexShaderManager.cpp), measured against the XFB
// display region instead of Hydra's g_final_screen_region. Thresholds kept identical —
// they are field-proven across Hydra's game library:
//  - "full" means >= 90% of the frame extent, anchored within the remaining 10%.
//  - Full-width bands that aren't split-screen halves are LETTERBOXED (this includes
//    Metroid Prime's morph-ball 640x358 viewport, which must stay head-tracked).
//  - Square, edge-anchored, multiple-of-8 viewports are render-to-texture passes, and so are
//    draws scissored to a small box at the top-left corner and split-screen or HUD panes at the
//    top-left corner which the game copies whole to a texture.
namespace
{
VRViewportClass ClassifyVRViewportShape(const Viewport& v, const VRScissor& scissor, int x_off,
                                        int y_off)
{
  const VRFrameRegion frame = GetVRFrameRegion();
  if (!frame.valid)
    return VRViewportClass::MainScene;

  const float width = 2.0f * std::fabs(v.wd);
  const float height = 2.0f * std::fabs(v.ht);
  // Position relative to the frame region's origin (EFB coords).
  const float left = (v.xOrig - std::fabs(v.wd)) - static_cast<float>(x_off + frame.left);
  const float top = (v.yOrig - std::fabs(v.ht)) - static_cast<float>(y_off + frame.top);
  const float screen_width = static_cast<float>(frame.width);
  const float screen_height = static_cast<float>(frame.height);
  const float min_screen_width = 0.9f * screen_width;
  const float min_screen_height = 0.9f * screen_height;
  const float max_left = screen_width - min_screen_width;
  const float max_top = screen_height - min_screen_height;

  // Square texture on any screen edge with size a multiple of 8 (Hydra's relaxed rule:
  // catches shadow/env maps incl. Twilight Princess's 216x216 and 384x384), except the
  // 512x512-on-512x512 games that really render like that.
  if (width == height &&
      (width == 1.0f || width == 2.0f || width == 4.0f ||
       (width >= 8.0f && std::fmod(width, 8.0f) == 0.0f)) &&
      (left == 0.0f || top == 0.0f || top == screen_height - height ||
       left == screen_width - width) &&
      !(width == 512.0f && screen_width == 512.0f && screen_height == 512.0f))
  {
    return VRViewportClass::RenderToTexture;
  }
  // A draw clipped by its scissor to a small box at the frame's top-left corner, whatever its
  // viewport: the Mii library (RFL) composes faces, colour swatches and icons there with an
  // orthographic projection over the whole frame and a 8x8 to 256x256 scissor (Wii Sports,
  // Mario Kart Wii), then copies the box to a texture.
  const float scissor_left = static_cast<float>(scissor.left - x_off - frame.left);
  const float scissor_top = static_cast<float>(scissor.top - y_off - frame.top);
  const float scissor_width = static_cast<float>(scissor.right - scissor.left + 1);
  const float scissor_height = static_cast<float>(scissor.bottom - scissor.top + 1);
  if (scissor_left == 0.0f && scissor_top == 0.0f && scissor_width >= 1.0f &&
      scissor_height >= 1.0f && scissor_width <= 256.0f && scissor_height <= 256.0f &&
      scissor_width < width && scissor_height < height)
  {
    return VRViewportClass::RenderToTexture;
  }
  // Zelda Twilight Princess renders the map screen's coloured highlights with this
  // strange viewport (makes no sense as a real one).
  if (width == 457.0f && height == 341.0f && left == 0.0f && top == 0.0f)
    return VRViewportClass::RenderToTexture;

  // A viewport the size of the frame, moved further from the frame origin than the 10%
  // tolerance below but still overlapping the frame, together with a scissor covering the same
  // rectangle: the game pans the whole scene with the scissor offset (PSO slides it aside to
  // make room for its menus). It is still the main scene, not an offscreen pass;
  // SetScissorAndViewport puts it back over the frame. A viewport moved inside a scissor that
  // stays put places one element instead (Mario Golf's menu icons), and smaller moves (screen
  // shake, a pixel or two between the scene and the XFB copy) stay MainScene.
  const bool viewport_matches_scissor =
      std::fabs((v.xOrig - std::fabs(v.wd)) - static_cast<float>(scissor.left)) <= 1.0f &&
      std::fabs((v.yOrig - std::fabs(v.ht)) - static_cast<float>(scissor.top)) <= 1.0f &&
      std::fabs((v.xOrig + std::fabs(v.wd)) - static_cast<float>(scissor.right + 1)) <= 1.0f &&
      std::fabs((v.yOrig + std::fabs(v.ht)) - static_cast<float>(scissor.bottom + 1)) <= 1.0f;
  if (std::fabs(width - screen_width) < 1.0f && std::fabs(height - screen_height) < 1.0f &&
      (std::fabs(left) > max_left || std::fabs(top) > max_top) && left < screen_width &&
      top < screen_height && left + width > 0.0f && top + height > 0.0f && viewport_matches_scissor)
  {
    return VRViewportClass::DisplacedScene;
  }

  // Entirely outside the displayed region, whatever its shape: nobody sees it, the game copies it
  // out (Wii Sports Resort lights its Miis with two 32x32 textures drawn in a 608x72 band under
  // its 456-line frame).
  if (left >= screen_width || top >= screen_height || left + width <= 0.0f || top + height <= 0.0f)
  {
    return VRViewportClass::Offscreen;
  }

  // Full width: fullscreen, letterboxed, or top/bottom split-screen.
  if (width >= min_screen_width)
  {
    if (left > max_left)
      return VRViewportClass::Offscreen;
    if (height >= min_screen_height)
    {
      if (top > max_top)
        return VRViewportClass::Offscreen;
      if (width == screen_width && height == screen_height)
        return VRViewportClass::MainScene;
      return VRViewportClass::Letterboxed;
    }
    if (height >= min_screen_height * 0.5f && height <= screen_height * 0.5f)
    {
      if (top <= max_top)
        return VRViewportClass::SplitScreen;  // top half
      if (top >= height && top <= height + max_top)
        return VRViewportClass::SplitScreen;  // bottom half
      return VRViewportClass::Letterboxed;    // band across the middle
    }
    return VRViewportClass::Letterboxed;  // full-width band (cinematic bars, morph ball)
  }

  // Full height: left/right split-screen or a column.
  if (height >= min_screen_height)
  {
    if (top > max_top)
      return VRViewportClass::Offscreen;
    if (width >= min_screen_width * 0.5f)
    {
      if (left <= max_left)
        return VRViewportClass::SplitScreen;  // left half
      if (left >= width)
        return VRViewportClass::SplitScreen;  // right half
      return VRViewportClass::HudElement;     // column down the middle
    }
    return VRViewportClass::Letterboxed;  // narrow column (Hydra kept these head-tracked)
  }

  // Quadrants (4-player split-screen) — must be corner-anchored half-size viewports.
  if (width >= min_screen_width * 0.5f && height >= min_screen_height * 0.5f &&
      width <= screen_width * 0.5f && height <= screen_height * 0.5f)
  {
    const bool left_col = left <= max_left;
    const bool right_col = left >= width;
    const bool top_row = top <= max_top;
    const bool bottom_row = top >= height;
    if ((left_col || right_col) && (top_row || bottom_row))
      return VRViewportClass::SplitScreen;
    return VRViewportClass::HudElement;
  }

  return VRViewportClass::HudElement;
}
}  // namespace

VRViewportClass ClassifyVRViewport(const Viewport& v, const VRScissor& scissor, int x_off,
                                   int y_off)
{
  const VRViewportClass vclass = ClassifyVRViewportShape(v, scissor, x_off, y_off);
  // A real split-screen pane goes to the screen with the rest of the frame. One the game copies
  // to a texture renders natively, so that the copy holds what the game drew.
  if ((vclass == VRViewportClass::SplitScreen || vclass == VRViewportClass::HudElement) &&
      IsCopiedPane(v, x_off, y_off))
  {
    return VRViewportClass::RenderToTexture;
  }
  return vclass;
}

namespace
{
// Counts a full-width scene or letterboxed viewport among the frame's samples.
void AddRegionSample(SceneRegionSamples* samples, const Viewport& v, const VRScissor& scissor,
                     int x_off, int y_off)
{
  const VRViewportClass vclass = ClassifyVRViewport(v, scissor, x_off, y_off);
  if (vclass != VRViewportClass::MainScene && vclass != VRViewportClass::Letterboxed)
    return;

  const float half_width = std::fabs(v.wd);
  const float half_height = std::fabs(v.ht);
  const int left = static_cast<int>(std::lround(v.xOrig - half_width)) - x_off;
  const int top = static_cast<int>(std::lround(v.yOrig - half_height)) - y_off;
  const int right = static_cast<int>(std::lround(v.xOrig + half_width)) - x_off;
  const int bottom = static_cast<int>(std::lround(v.yOrig + half_height)) - y_off;

  VRFrameRegion region{std::clamp(left, 0, static_cast<int>(EFB_WIDTH)),
                       std::clamp(top, 0, static_cast<int>(EFB_HEIGHT)), 0, 0, true};
  const int clamped_right = std::clamp(right, 0, static_cast<int>(EFB_WIDTH));
  const int clamped_bottom = std::clamp(bottom, 0, static_cast<int>(EFB_HEIGHT));
  region.width = clamped_right - region.left;
  region.height = clamped_bottom - region.top;

  // Before the first XFB region has latched, ClassifyVRViewport deliberately returns
  // MainScene for everything. Retain only plausible full-width display draws here.
  if (region.width < static_cast<int>(EFB_WIDTH) * 9 / 10 || region.height <= 0)
    return;

  for (size_t i = 0; i < samples->count; ++i)
  {
    if (SameRegion(samples->samples[i].region, region))
    {
      ++samples->samples[i].draw_count;
      return;
    }
  }

  if (samples->count < samples->samples.size())
    samples->samples[samples->count++] = SceneRegionSample{region, 1};
}

bool SameHorizontalExtent(const VRFrameRegion& region, const VRFrameRegion& xfb_source)
{
  const int max_horizontal_error = std::max(2, xfb_source.width / 10);
  return std::abs(region.left - xfb_source.left) <= max_horizontal_error &&
         std::abs(region.width - xfb_source.width) <= max_horizontal_error;
}

// The scene whose lines the copy should take instead of its own: a close raster-contract
// mismatch (Trilogy 448->480, Golf 480->448), the top edges aligned. Invalid when none.
VRFrameRegion FindSceneContractRegion(const VRFrameRegion& xfb_source)
{
  const int min_contract_delta = std::max(8, xfb_source.height / 20);
  const int max_contract_delta = std::max(min_contract_delta, xfb_source.height / 10);
  const SceneRegionSample* best = nullptr;
  for (size_t i = 0; i < s_scene_regions.count; ++i)
  {
    const SceneRegionSample& sample = s_scene_regions.samples[i];
    const int height_delta = std::abs(sample.region.height - xfb_source.height);
    const bool top_edge_aligned = std::abs(sample.region.top - xfb_source.top) <= 2;
    const bool plausible_contract_height =
        height_delta <= 2 ||
        (height_delta >= min_contract_delta && height_delta <= max_contract_delta);

    // This correction is for a close raster-contract mismatch (448 vs 480), not an
    // arbitrary letterboxed or animated full-width viewport. In particular, MKDD's
    // character-select viewport is 608x348 at y=100 and must not move the composed screen.
    if (!SameHorizontalExtent(sample.region, xfb_source) || !top_edge_aligned ||
        !plausible_contract_height)
    {
      continue;
    }

    if (!best || sample.draw_count > best->draw_count ||
        (sample.draw_count == best->draw_count && sample.region.height > best->region.height))
    {
      best = &sample;
    }
  }
  if (!best)
    return {};
  const int height_delta = std::abs(best->region.height - xfb_source.height);
  if (height_delta < min_contract_delta || height_delta > max_contract_delta)
    return {};
  return best->region;
}

// The viewport the eye images fill, when the copy takes only part of it: Rogue Leader renders 480
// lines and copies the 450 in the middle, and only 304 of the 480 of its intro's virtual screen.
// Shown as they are, the eye images would be cropped and stretched over the view, and the world
// would swim as the head moves. The viewport of most 3D draws projected for the headset, or in a
// frame without them, the 2D one that holds the others. Only for the frame's single copy: a picture
// copied in strips has a copy for each part.
VRFrameRegion FindCanvasRegion(const VRFrameRegion& xfb_source)
{
  if (!s_current.valid || !SameRegion(s_current, xfb_source))
    return {};
  const SceneRegionSample* canvas = nullptr;
  for (size_t i = 0; i < s_canvas_3d_regions.count; ++i)
  {
    const SceneRegionSample& sample = s_canvas_3d_regions.samples[i];
    if (!canvas || sample.draw_count > canvas->draw_count ||
        (sample.draw_count == canvas->draw_count && sample.region.height > canvas->region.height))
    {
      canvas = &sample;
    }
  }
  if (!canvas)
  {
    for (size_t i = 0; i < s_canvas_2d_regions.count; ++i)
    {
      const SceneRegionSample& sample = s_canvas_2d_regions.samples[i];
      if (!canvas || sample.region.height > canvas->region.height)
        canvas = &sample;
    }
    for (size_t i = 0; canvas && i < s_canvas_2d_regions.count; ++i)
    {
      const VRFrameRegion& other = s_canvas_2d_regions.samples[i].region;
      if (other.top < canvas->region.top ||
          other.top + other.height > canvas->region.top + canvas->region.height)
      {
        canvas = nullptr;
      }
    }
  }
  if (!canvas)
    return {};
  const VRFrameRegion& region = canvas->region;
  const bool contains_copy = region.top <= xfb_source.top &&
                             region.top + region.height >= xfb_source.top + xfb_source.height;
  if (!SameHorizontalExtent(region, xfb_source) || !contains_copy ||
      region.height <= xfb_source.height + 2)
  {
    return {};
  }
  return region;
}
}  // namespace

void ObserveVRPerspectiveViewport(const Viewport& v, const VRScissor& scissor, int x_off, int y_off)
{
  AddRegionSample(&s_scene_regions, v, scissor, x_off, y_off);
}

void ObserveVRCanvasViewport(const Viewport& v, const VRScissor& scissor, int x_off, int y_off,
                             bool perspective)
{
  AddRegionSample(perspective ? &s_canvas_3d_regions : &s_canvas_2d_regions, v, scissor, x_off,
                  y_off);
}

bool ConsumeVRPresentationSourceRegion(const VRFrameRegion& xfb_source,
                                       VRFrameRegion* presentation_source)
{
  if (!presentation_source)
    return false;

  VRFrameRegion region = FindSceneContractRegion(xfb_source);
  if (!region.valid)
    region = FindCanvasRegion(xfb_source);
  s_scene_regions = {};
  s_canvas_3d_regions = {};
  s_canvas_2d_regions = {};
  if (!region.valid)
    return false;

  // Preserve the game's requested horizontal copy exactly. The observed viewport is
  // used only to repair the vertical scene/display contract (Trilogy 448->480, Golf
  // 480->448, Rogue Leader 450 of 480), avoiding unrelated aspect or split-screen changes.
  *presentation_source = xfb_source;
  presentation_source->top = region.top;
  presentation_source->height = region.height;
  presentation_source->valid = true;

  if (SameRegion(*presentation_source, xfb_source))
    return false;

  if (!SameRegion(*presentation_source, s_last_presentation_source) ||
      !SameRegion(xfb_source, s_last_presentation_xfb))
  {
    INFO_LOG_FMT(VIDEO,
                 "VR_FRAME: presentation samples EFB {}x{} at ({},{}) into XFB {}x{} at ({},{})",
                 presentation_source->width, presentation_source->height, presentation_source->left,
                 presentation_source->top, xfb_source.width, xfb_source.height, xfb_source.left,
                 xfb_source.top);
    s_last_presentation_source = *presentation_source;
    s_last_presentation_xfb = xfb_source;
  }

  return true;
}

std::array<float, 4> CalculateVRPaneRemap(const Viewport& viewport, int x_off, int y_off,
                                          const VRFrameRegion& frame)
{
  if (!frame.valid || frame.width <= 0 || frame.height <= 0)
    return {1.0f, 1.0f, 0.0f, 0.0f};

  const float frame_half_width = static_cast<float>(frame.width) * 0.5f;
  const float frame_half_height = static_cast<float>(frame.height) * 0.5f;
  const float frame_center_x = static_cast<float>(frame.left) + frame_half_width;
  const float frame_center_y = static_cast<float>(frame.top) + frame_half_height;
  const float viewport_center_x = viewport.xOrig - static_cast<float>(x_off);
  const float viewport_center_y = viewport.yOrig - static_cast<float>(y_off);

  return {viewport.wd / frame_half_width, -viewport.ht / frame_half_height,
          (viewport_center_x - frame_center_x) / frame_half_width,
          -(viewport_center_y - frame_center_y) / frame_half_height};
}

std::array<float, 4> CalculateVRPaneClip(int scissor_left, int scissor_top, int scissor_right,
                                         int scissor_bottom, int x_off, int y_off,
                                         const VRFrameRegion& frame)
{
  std::array<float, 4> clip{-VR_PANE_CLIP_OPEN, VR_PANE_CLIP_OPEN, -VR_PANE_CLIP_OPEN,
                            VR_PANE_CLIP_OPEN};
  if (!frame.valid || frame.width <= 0 || frame.height <= 0)
    return clip;

  const float frame_half_width = static_cast<float>(frame.width) * 0.5f;
  const float frame_half_height = static_cast<float>(frame.height) * 0.5f;
  const float frame_center_x = static_cast<float>(frame.left) + frame_half_width;
  const float frame_center_y = static_cast<float>(frame.top) + frame_half_height;

  // Pixel edges in EFB coordinates.
  const int left = scissor_left - x_off;
  const int top = scissor_top - y_off;
  const int right = scissor_right - x_off + 1;
  const int bottom = scissor_bottom - y_off + 1;

  if (left > frame.left)
    clip[0] = (static_cast<float>(left) - frame_center_x) / frame_half_width;
  if (right < frame.left + frame.width)
    clip[1] = (static_cast<float>(right) - frame_center_x) / frame_half_width;
  if (bottom < frame.top + frame.height)
    clip[2] = -(static_cast<float>(bottom) - frame_center_y) / frame_half_height;
  if (top > frame.top)
    clip[3] = -(static_cast<float>(top) - frame_center_y) / frame_half_height;
  return clip;
}

std::array<float, 4> CalculateVRPaneRect(const Viewport& viewport, int scissor_left,
                                         int scissor_top, int scissor_right, int scissor_bottom,
                                         int x_off, int y_off, const VRFrameRegion& frame)
{
  const std::array<float, 4> remap = CalculateVRPaneRemap(viewport, x_off, y_off, frame);
  std::array<float, 4> rect = CalculateVRPaneClip(scissor_left, scissor_top, scissor_right,
                                                  scissor_bottom, x_off, y_off, frame);
  rect[0] = std::max(rect[0], remap[2] - std::fabs(remap[0]));
  rect[1] = std::min(rect[1], remap[2] + std::fabs(remap[0]));
  rect[2] = std::max(rect[2], remap[3] - std::fabs(remap[1]));
  rect[3] = std::min(rect[3], remap[3] + std::fabs(remap[1]));
  return rect;
}

bool IsVRSceneScissorWindow(const Viewport& viewport, const VRScissor& scissor, int x_off,
                            int y_off)
{
  // The viewport's pixels and the scissor's (its bottom-right corner inclusive), in EFB pixels.
  const int vp_left =
      static_cast<int>(std::lround(viewport.xOrig - std::fabs(viewport.wd))) - x_off;
  const int vp_right =
      static_cast<int>(std::lround(viewport.xOrig + std::fabs(viewport.wd))) - x_off;
  const int vp_top = static_cast<int>(std::lround(viewport.yOrig - std::fabs(viewport.ht))) - y_off;
  const int vp_bottom =
      static_cast<int>(std::lround(viewport.yOrig + std::fabs(viewport.ht))) - y_off;
  const int vp_width = vp_right - vp_left;
  const int vp_height = vp_bottom - vp_top;
  if (vp_width <= 0 || vp_height <= 0)
    return false;
  const int left = std::max(scissor.left - x_off, vp_left);
  const int right = std::min(scissor.right - x_off + 1, vp_right);
  const int top = std::max(scissor.top - y_off, vp_top);
  const int bottom = std::min(scissor.bottom - y_off + 1, vp_bottom);
  // A pixel of tolerance on each edge.
  const bool cuts =
      left > vp_left + 1 || right < vp_right - 1 || top > vp_top + 1 || bottom < vp_bottom - 1;
  const bool bars = right - left >= vp_width * 9 / 10 && bottom - top >= vp_height / 2;
  return cuts && !bars;
}

VRSceneWindow GetVRSceneWindow(const Viewport& viewport, const VRScissor& scissor, int x_off,
                               int y_off)
{
  if (!IsVRSceneScissorWindow(viewport, scissor, x_off, y_off))
    return VRSceneWindow::None;
  const VRViewportClass vp_class = ClassifyVRViewport(viewport, scissor, x_off, y_off);
  if (vp_class != VRViewportClass::MainScene && vp_class != VRViewportClass::Letterboxed)
    return VRSceneWindow::None;
  if (g_ActiveConfig.vr_open_scene_windows)
    return VRSceneWindow::Open;
  const bool four_planes =
      (g_backend_info.api_type == APIType::Vulkan && g_backend_info.bSupportsDepthClamp) ||
      g_backend_info.api_type == APIType::D3D;
  return four_planes ? VRSceneWindow::Planes : VRSceneWindow::None;
}

std::array<float, 4> CalculateVRViewportClip(const Viewport& viewport, int scissor_left,
                                             int scissor_top, int scissor_right, int scissor_bottom,
                                             int x_off, int y_off)
{
  std::array<float, 4> clip{-VR_PANE_CLIP_OPEN, VR_PANE_CLIP_OPEN, -VR_PANE_CLIP_OPEN,
                            VR_PANE_CLIP_OPEN};
  if (!(std::fabs(viewport.wd) > 0.0f) || !(std::fabs(viewport.ht) > 0.0f))
    return clip;

  // The viewport puts NDC x at its centre plus x times wd, and y at its centre plus y times ht
  // (ht is negative: Y up in NDC, down on the screen).
  const float center_x = viewport.xOrig - static_cast<float>(x_off);
  const float center_y = viewport.yOrig - static_cast<float>(y_off);
  // Pixel edges in EFB coordinates (the scissor's bottom-right is inclusive).
  const float left = (static_cast<float>(scissor_left - x_off) - center_x) / viewport.wd;
  const float right = (static_cast<float>(scissor_right - x_off + 1) - center_x) / viewport.wd;
  const float top = (static_cast<float>(scissor_top - y_off) - center_y) / viewport.ht;
  const float bottom = (static_cast<float>(scissor_bottom - y_off + 1) - center_y) / viewport.ht;
  clip[0] = std::max(std::min(left, right), -1.0f);
  clip[1] = std::min(std::max(left, right), 1.0f);
  clip[2] = std::max(std::min(top, bottom), -1.0f);
  clip[3] = std::min(std::max(top, bottom), 1.0f);
  return clip;
}

std::array<float, 4> GetVRDrawEfbRect(const std::array<float, 4>& ndc_box, const Viewport& viewport,
                                      int scissor_left, int scissor_top, int scissor_right,
                                      int scissor_bottom, int x_off, int y_off)
{
  // Where the viewport puts the box, in EFB pixels (ht is negative: NDC Y up, EFB Y down).
  const float center_x = viewport.xOrig - static_cast<float>(x_off);
  const float center_y = viewport.yOrig - static_cast<float>(y_off);
  const float x0 = center_x + ndc_box[0] * viewport.wd;
  const float x1 = center_x + ndc_box[1] * viewport.wd;
  const float y0 = center_y + ndc_box[2] * viewport.ht;
  const float y1 = center_y + ndc_box[3] * viewport.ht;
  // Cut by the scissor (its bottom-right corner is inclusive).
  return {std::max(std::min(x0, x1), static_cast<float>(scissor_left - x_off)),
          std::max(std::min(y0, y1), static_cast<float>(scissor_top - y_off)),
          std::min(std::max(x0, x1), static_cast<float>(scissor_right - x_off + 1)),
          std::min(std::max(y0, y1), static_cast<float>(scissor_bottom - y_off + 1))};
}

bool CoversVRFrame(const std::array<float, 4>& ndc_box, const Viewport& viewport, int scissor_left,
                   int scissor_top, int scissor_right, int scissor_bottom, int x_off, int y_off,
                   const VRFrameRegion& frame)
{
  if (!frame.valid || frame.width <= 0 || frame.height <= 0)
    return false;

  const auto [left, top, right, bottom] = GetVRDrawEfbRect(
      ndc_box, viewport, scissor_left, scissor_top, scissor_right, scissor_bottom, x_off, y_off);
  constexpr float TOLERANCE = 1.0f;
  return left <= static_cast<float>(frame.left) + TOLERANCE &&
         right >= static_cast<float>(frame.left + frame.width) - TOLERANCE &&
         top <= static_cast<float>(frame.top) + TOLERANCE &&
         bottom >= static_cast<float>(frame.top + frame.height) - TOLERANCE;
}

bool CoversEfbRect(const std::array<float, 4>& ndc_box, const Viewport& viewport, int scissor_left,
                   int scissor_top, int scissor_right, int scissor_bottom, int x_off, int y_off,
                   const MathUtil::Rectangle<int>& rect)
{
  if (rect.GetWidth() <= 0 || rect.GetHeight() <= 0)
    return false;

  const std::array<float, 4> drawn = GetVRDrawEfbRect(ndc_box, viewport, scissor_left, scissor_top,
                                                      scissor_right, scissor_bottom, x_off, y_off);
  const std::array<float, 4> taken{static_cast<float>(rect.left), static_cast<float>(rect.top),
                                   static_cast<float>(rect.right), static_cast<float>(rect.bottom)};
  constexpr float TOLERANCE = 1.0f;
  for (size_t i = 0; i < drawn.size(); ++i)
  {
    if (!(std::fabs(drawn[i] - taken[i]) <= TOLERANCE))
      return false;
  }
  return true;
}

bool LogicOpReadsEfb(LogicOp op)
{
  return op != LogicOp::Clear && op != LogicOp::Copy && op != LogicOp::CopyInverted &&
         op != LogicOp::Set;
}

float CalculateVRPaneReferenceW(float model_origin_view_z, float projection_z, float projection_w)
{
  if (std::isfinite(model_origin_view_z) && model_origin_view_z < -1.0e-4f)
    return -model_origin_view_z;

  if (std::isfinite(projection_z) && std::isfinite(projection_w) && projection_z != 0.0f &&
      projection_z != 1.0f)
  {
    const float far_distance = projection_w / projection_z;
    const float near_distance = far_distance * projection_z / (projection_z - 1.0f);
    if (std::isfinite(near_distance) && std::isfinite(far_distance) && near_distance > 1.0e-4f &&
        far_distance > near_distance)
    {
      return std::sqrt(near_distance * far_distance);
    }
  }

  return 1.0f;
}

std::array<float, 2> MapGameNDCToEyeNDC(const std::array<float, 6>& game_projection,
                                        const VREyeTangents& eye, float x, float y)
{
  // LoadProjectionMatrix puts raw[1] and raw[3] in the z column and -z in w, so the game's
  // NDC is raw[0] * tan - raw[1]. The eye's is GetEyeProjectionRows' asymmetric frustum.
  const float tan_x = (x + game_projection[1]) / game_projection[0];
  const float tan_y = (y + game_projection[3]) / game_projection[2];
  return {2.0f * (tan_x - eye.left) / (eye.right - eye.left) - 1.0f,
          2.0f * (tan_y - eye.down) / (eye.up - eye.down) - 1.0f};
}

std::array<float, 2> MapGameNDCToEyeViewNDC(const std::array<float, 6>& game_projection,
                                            const VREyeViewRows& eye, float x, float y)
{
  // The direction (tan_x, tan_y, -1) in the game's view space; see MapGameNDCToEyeNDC.
  const float tan_x = (x + game_projection[1]) / game_projection[0];
  const float tan_y = (y + game_projection[3]) / game_projection[2];
  const auto dot = [tan_x, tan_y](const std::array<float, 4>& row) {
    return row[0] * tan_x + row[1] * tan_y - row[2];
  };
  const float w = -dot(eye.z);
  if (!(w > 0.0f))
    return {NAN, NAN};
  return {dot(eye.x) / w, dot(eye.y) / w};
}

bool IsVRCentredCopyRectangle(const MathUtil::Rectangle<int>& rect, const VRFrameRegion& frame)
{
  return frame.valid && std::abs(rect.left + rect.right - 2 * frame.left - frame.width) <= 4 &&
         std::abs(rect.top + rect.bottom - 2 * frame.top - frame.height) <= 4 &&
         rect.GetWidth() * 2 <= frame.width && rect.GetHeight() * 2 <= frame.height;
}

bool IsVRReticleCopyRectangle(const MathUtil::Rectangle<int>& rect, const VRFrameRegion& frame)
{
  if (!frame.valid)
    return false;
  const bool small_inside = rect.GetWidth() * 4 <= frame.width &&
                            rect.GetHeight() * 4 <= frame.height && rect.left > frame.left &&
                            rect.top > frame.top && rect.right < frame.left + frame.width &&
                            rect.bottom < frame.top + frame.height;
  return IsVRCentredCopyRectangle(rect, frame) || small_inside;
}

bool IsVRPerEyeCopyRectangle(const MathUtil::Rectangle<int>& rect, const VRFrameRegion& frame)
{
  return frame.valid && rect.GetWidth() > 0 && rect.GetHeight() > 0 &&
         rect.GetWidth() * 3 <= frame.width && rect.GetHeight() * 2 <= frame.height;
}

namespace
{
// Moves the rectangle so that its centre goes where map(game NDC) says, in the frame's pixels.
template <typename Map>
MathUtil::Rectangle<int> MoveCopyRectangle(const MathUtil::Rectangle<int>& rect,
                                           const VRFrameRegion& frame, const Map& map)
{
  const float center_x = (rect.left + rect.right) * 0.5f;
  const float center_y = (rect.top + rect.bottom) * 0.5f;
  const auto [eye_x, eye_y] = map(2.0f * (center_x - frame.left) / frame.width - 1.0f,
                                  1.0f - 2.0f * (center_y - frame.top) / frame.height);
  if (!std::isfinite(eye_x) || !std::isfinite(eye_y))
    return rect;

  const int dx = std::clamp(
      static_cast<int>(std::lround(frame.left + (eye_x + 1.0f) * 0.5f * frame.width - center_x)),
      frame.left - rect.left, frame.left + frame.width - rect.right);
  const int dy = std::clamp(
      static_cast<int>(std::lround(frame.top + (1.0f - eye_y) * 0.5f * frame.height - center_y)),
      frame.top - rect.top, frame.top + frame.height - rect.bottom);
  return {rect.left + dx, rect.top + dy, rect.right + dx, rect.bottom + dy};
}
}  // namespace

MathUtil::Rectangle<int> MapVRGazeCopyRectangle(const MathUtil::Rectangle<int>& rect,
                                                const VRFrameRegion& frame,
                                                const std::array<float, 6>& game_projection,
                                                const VREyeTangents& eye)
{
  if (!frame.valid || rect.GetWidth() > frame.width || rect.GetHeight() > frame.height ||
      game_projection[0] == 0.0f || game_projection[2] == 0.0f || eye.right <= eye.left ||
      eye.up <= eye.down)
  {
    return rect;
  }
  return MoveCopyRectangle(rect, frame, [&](float x, float y) {
    return MapGameNDCToEyeNDC(game_projection, eye, x, y);
  });
}

MathUtil::Rectangle<int> MapVRViewCopyRectangle(const MathUtil::Rectangle<int>& rect,
                                                const VRFrameRegion& frame,
                                                const std::array<float, 6>& game_projection,
                                                const VREyeViewRows& eye)
{
  if (!frame.valid || rect.GetWidth() > frame.width || rect.GetHeight() > frame.height ||
      game_projection[0] == 0.0f || game_projection[2] == 0.0f)
  {
    return rect;
  }
  return MoveCopyRectangle(rect, frame, [&](float x, float y) {
    return MapGameNDCToEyeViewNDC(game_projection, eye, x, y);
  });
}

std::optional<VRScenePlacement> CalculateVRScenePlacement(const VRSceneView& scene,
                                                          const Viewport& viewport, int x_off,
                                                          int y_off, float depth)
{
  const auto& p = scene.projection;
  if (!(depth > 0.0f) || !std::isfinite(depth) || p[0] == 0.0f || p[2] == 0.0f ||
      !std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]) ||
      !std::isfinite(p[3]) || scene.half_width == 0.0f || scene.half_height == 0.0f)
  {
    return std::nullopt;
  }

  // The draw's NDC to its EFB pixel, to the scene's NDC. The scene's perspective puts the view
  // point (x, y, -depth) at NDC x = p0 x / depth - p1 (y alike): the plane's coordinate is the NDC
  // plus p1, times depth / p0. A mirrored projection (p0 < 0) is mirrored back by the shaders
  // before the eye rows, as the scene's draws are, so the plane keeps the magnitude.
  const float center_x = viewport.xOrig - static_cast<float>(x_off);
  const float center_y = viewport.yOrig - static_cast<float>(y_off);
  VRScenePlacement placement;
  placement.remap = {viewport.wd / scene.half_width, viewport.ht / scene.half_height,
                     (center_x - scene.center_x) / scene.half_width + p[1],
                     (center_y - scene.center_y) / scene.half_height + p[3]};
  placement.screen = {depth / std::fabs(p[0]), depth / std::fabs(p[2]), depth};
  return placement;
}

std::optional<VRSceneDepthPlacement>
CalculateVRSceneDepthPlacement(const VRSceneView& scene, const std::array<float, 2>& scene_depth,
                               const std::array<float, 6>& draw_projection,
                               const Viewport& viewport, int x_off, int y_off)
{
  const auto& o = draw_projection;
  const float p4 = scene_depth[0];
  const float p5 = scene_depth[1];
  if (p5 == 0.0f || !std::isfinite(p4) || !std::isfinite(p5) ||
      !std::all_of(o.begin(), o.end(), [](float v) { return std::isfinite(v); }))
  {
    return std::nullopt;
  }
  // The plane at depth 1: the remap to the scene's NDC plus its offsets, and 1 / |p0|, 1 / |p2|.
  const auto plane = CalculateVRScenePlacement(scene, viewport, x_off, y_off, 1.0f);
  if (!plane)
    return std::nullopt;
  const auto& r = plane->remap;
  const auto& s = plane->screen;
  VRSceneDepthPlacement placement;
  placement.xy = {o[0] * r[0] * s[0], o[2] * r[1] * s[1], (o[1] * r[0] + r[2]) * s[0],
                  (o[3] * r[1] + r[3]) * s[1]};
  placement.depth = {o[4] / p5, (o[5] + p4) / p5};
  return placement;
}

bool IsVRN64Projection(const std::array<float, 4>& projection)
{
  if (projection[0] != 1.0f || projection[2] != 1.0f)
    return false;
  return (projection[1] == 0.0f && projection[3] == 0.0f) ||
         (projection[1] == 1.0f && projection[3] == 1.0f);
}

void NoteVRN64Projection()
{
  if (!s_n64_projection_seen.load(std::memory_order_relaxed))
    s_n64_projection_seen.store(true, std::memory_order_relaxed);
}

bool HasSeenVRN64Projection()
{
  return s_n64_projection_seen.load(std::memory_order_relaxed);
}

std::optional<std::array<float, 4>> CalculateVRN64ViewRemap(const std::array<float, 4>& projection,
                                                            float hfov_degrees)
{
  if (!(hfov_degrees >= 1.0f && hfov_degrees <= 179.0f) || !IsVRN64Projection(projection))
    return std::nullopt;
  constexpr float DEGREES_TO_RADIANS = 3.14159265358979f / 180.0f;
  const float x_scale = std::tan(hfov_degrees * 0.5f * DEGREES_TO_RADIANS);
  // The N64's 4:3 picture.
  const float y_scale = x_scale * 0.75f;
  return std::array<float, 4>{x_scale * projection[0], y_scale * projection[2],
                              x_scale * projection[1], y_scale * projection[3]};
}

std::array<float, 4> ApplyVRN64ViewRemap(const std::array<float, 4>& placement_xy,
                                         const std::array<float, 4>& remap)
{
  // x' = r.x * w (x a + c) + r.z * (-w) = w (x a r.x + c r.x - r.z), and the same for y.
  return {placement_xy[0] * remap[0], placement_xy[1] * remap[1],
          placement_xy[2] * remap[0] - remap[2], placement_xy[3] * remap[1] - remap[3]};
}

std::array<float, 4> ApplyVRN64ViewRemapToRow(const std::array<float, 4>& row,
                                              const std::array<float, 4>& remap)
{
  // row . (r.x x + r.z z, r.y y + r.w z, z, w)
  return {row[0] * remap[0], row[1] * remap[1], row[2] + row[0] * remap[2] + row[1] * remap[3],
          row[3]};
}

std::array<float, 4> RemapVRPaneClip(const std::array<float, 4>& clip,
                                     const std::array<float, 4>& from,
                                     const std::array<float, 4>& to)
{
  std::array<float, 4> out = clip;
  for (size_t axis = 0; axis < 2; ++axis)
  {
    const float from_scale = from[axis];
    const float to_scale = to[axis];
    if (from_scale == 0.0f)
      continue;
    const float slope = to_scale / from_scale;
    const auto map = [&](float c) {
      return (c - from[2 + axis]) / from_scale * to_scale + to[2 + axis];
    };
    const float low = clip[axis * 2];
    const float high = clip[axis * 2 + 1];
    const float open = slope >= 0.0f ? VR_PANE_CLIP_OPEN : -VR_PANE_CLIP_OPEN;
    const float a = low <= -VR_PANE_CLIP_OPEN ? -open : map(low);
    const float b = high >= VR_PANE_CLIP_OPEN ? open : map(high);
    out[axis * 2] = std::min(a, b);
    out[axis * 2 + 1] = std::max(a, b);
  }
  return out;
}

const char* GetVRViewportClassName(VRViewportClass vclass)
{
  switch (vclass)
  {
  case VRViewportClass::MainScene:
    return "MainScene";
  case VRViewportClass::Letterboxed:
    return "Letterboxed";
  case VRViewportClass::SplitScreen:
    return "SplitScreen";
  case VRViewportClass::HudElement:
    return "HudElement";
  case VRViewportClass::RenderToTexture:
    return "RenderToTexture";
  case VRViewportClass::Offscreen:
    return "Offscreen";
  case VRViewportClass::DisplacedScene:
    return "DisplacedScene";
  }
  return "Unknown";
}
}  // namespace VR
