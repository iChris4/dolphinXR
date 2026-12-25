// Copyright 2014 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/GeometryShaderManager.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include "Common/ChunkFile.h"
#include "Common/CommonTypes.h"
#include "Core/System.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/DrawDepth.h"
#include "VideoCommon/FreeLookCamera.h"
#include "VideoCommon/RenderState.h"
#include "VideoCommon/VR/CopiedPasses.h"
#include "VideoCommon/VR/VRFrameRegion.h"
#include "VideoCommon/VertexShaderManager.h"
#include "VideoCommon/VideoConfig.h"
#include "VideoCommon/XFMemory.h"

#ifdef ENABLE_VR
#include "VideoCommon/VR/OpenXRManager.h"
#endif

static constexpr int LINE_PT_TEX_OFFSETS[8] = {0, 16, 8, 4, 2, 1, 1, 1};

namespace
{
static constexpr float PERSPECTIVE_HUD_FORWARD_OFFSET = 1.0f;

struct PerspectiveHudTransform
{
  std::array<float, 3> scale{};
  std::array<float, 3> position{};
  float zobj = 0.0f;
  float distance = 0.0f;
  float origin_z = 0.0f;
  float ref_minus_one_z = 0.0f;
  float ref_plus_one_z = 0.0f;
  float hydra_like_position_z = 0.0f;
  float hydra_like_origin_z = 0.0f;
  float znear = 0.0f;
  float zfar = 0.0f;
  float hydra_default_zobj = 0.0f;
  bool valid = false;
};

void ApplyRowTransform(std::array<std::array<float, 4>, 4>* rows, const Common::Matrix44& matrix)
{
  for (auto& row : *rows)
  {
    const std::array<float, 4> src = row;
    row[0] = src[0] * matrix.data[0] + src[1] * matrix.data[4] + src[2] * matrix.data[8] +
             src[3] * matrix.data[12];
    row[1] = src[0] * matrix.data[1] + src[1] * matrix.data[5] + src[2] * matrix.data[9] +
             src[3] * matrix.data[13];
    row[2] = src[0] * matrix.data[2] + src[1] * matrix.data[6] + src[2] * matrix.data[10] +
             src[3] * matrix.data[14];
    row[3] = src[0] * matrix.data[3] + src[1] * matrix.data[7] + src[2] * matrix.data[11] +
             src[3] * matrix.data[15];
  }
}

void ApplyRowTransform(std::array<std::array<float, 4>, 2>* rows, const Common::Matrix44& matrix)
{
  for (auto& row : *rows)
  {
    const std::array<float, 4> src = row;
    row[0] = src[0] * matrix.data[0] + src[1] * matrix.data[4] + src[2] * matrix.data[8] +
             src[3] * matrix.data[12];
    row[1] = src[0] * matrix.data[1] + src[1] * matrix.data[5] + src[2] * matrix.data[9] +
             src[3] * matrix.data[13];
    row[2] = src[0] * matrix.data[2] + src[1] * matrix.data[6] + src[2] * matrix.data[10] +
             src[3] * matrix.data[14];
    row[3] = src[0] * matrix.data[3] + src[1] * matrix.data[7] + src[2] * matrix.data[11] +
             src[3] * matrix.data[15];
  }
}

bool IsFinite(float value)
{
  return std::isfinite(value);
}

PerspectiveHudTransform CalculatePerspectiveHudTransform(const Projection::Raw& projection,
                                                         float units_per_meter,
                                                         float reference_view_z)
{
  PerspectiveHudTransform result;

  if (projection[0] == 0.0f || projection[2] == 0.0f || reference_view_z >= 0.0f)
    return result;  // need a valid frustum and a HUD model in front of the camera

  // Reference depth = the HUD model's ACTUAL view-space distance (|reference_view_z|), not the
  // frustum mid-point.  Metroid's HUD perspective frustum is enormous (znear~1, zfar~4000+), so a
  // frustum-interpolated reference put zobj in the thousands while the models actually sit only
  // ~20 units away.  That made scale = size_reference/zobj ~100x too small, shrinking the HUD to a
  // dot.  Using the real model depth makes the apparent size depend only on size_reference/distance
  // (i.e. the Size/Distance sliders), independent of the model's view-space depth.
  const float zobj = -reference_view_z;

  if (!IsFinite(zobj) || zobj < 1.0e-4f)
    return result;

  result.zobj = zobj;
  if (projection[4] != 0.0f && projection[4] != 1.0f)
  {
    result.zfar = projection[5] / projection[4];
    result.znear = result.zfar * projection[4] / (projection[4] - 1.0f);
    result.hydra_default_zobj = result.znear + (result.zfar - result.znear) * 0.5f;
  }

  const float left = (-(projection[1] + 1.0f) / projection[0]) * zobj;
  const float right = left + (2.0f / projection[0]) * zobj;
  const float bottom = (-(projection[3] + 1.0f) / projection[2]) * zobj;
  const float top = bottom + (2.0f / projection[2]) * zobj;
  const float width = right - left;
  const float height = top - bottom;

  if (width == 0.0f || height == 0.0f || !IsFinite(width) || !IsFinite(height))
    return result;

  result.distance = units_per_meter * g_ActiveConfig.vr_screen_distance;
  const float size_reference = units_per_meter * g_ActiveConfig.vr_screen_size;
  const float hud_width = std::abs((2.0f / projection[0]) * size_reference);
  const float hud_height = std::abs((2.0f / projection[2]) * size_reference);

  result.scale[0] = hud_width / width;
  result.scale[1] = hud_height / height;
  result.scale[2] = result.scale[0];
  result.position[0] = result.scale[0] * (-(right + left) * 0.5f);
  result.position[1] = result.scale[1] * (-(top + bottom) * 0.5f);
  // Centre the HUD model near the screen-distance plane, independent of Size, while biasing the
  // perspective HUD models slightly toward the viewer.  This preserves the original depth direction
  // but keeps the Prime beam/visor boxes in front of the flat HUD reference, matching Hydra.
  // reference_view_z is the model origin's view-space z (the position-matrix translation), so the
  // un-biased model sits exactly `distance` in front regardless of scale; the per-vertex
  // scale[2] * (viewPos.z - reference_view_z) deviation still supplies the relative model depth.
  // This decouples the sliders (Distance = forward placement, Size = scale).  The earlier
  // `scale[2] * zobj - distance` coupled them and assumed the model sat at view-z == -zobj;
  // a plain -distance assumed view-z == 0.  Neither held, so the HUD floated too far away.
  result.position[2] = result.scale[2] * (zobj + PERSPECTIVE_HUD_FORWARD_OFFSET) - result.distance;
  result.origin_z = result.scale[2] * reference_view_z + result.position[2];
  result.ref_minus_one_z = result.scale[2] * (reference_view_z - 1.0f) + result.position[2];
  result.ref_plus_one_z = result.scale[2] * (reference_view_z + 1.0f) + result.position[2];
  result.hydra_like_position_z = result.scale[2] * zobj - result.distance;
  result.hydra_like_origin_z = result.scale[2] * reference_view_z + result.hydra_like_position_z;

  result.valid = IsFinite(result.scale[0]) && IsFinite(result.scale[1]) &&
                 IsFinite(result.scale[2]) && IsFinite(result.position[0]) &&
                 IsFinite(result.position[1]) && IsFinite(result.position[2]) &&
                 IsFinite(result.distance) && IsFinite(result.origin_z) &&
                 IsFinite(result.ref_minus_one_z) && IsFinite(result.ref_plus_one_z);
  return result;
}

// The depth remap {scale, offset} of the VR perspective route (cvr_depth.zw): the viewport's depth
// range when the vertex shader applies it.
std::array<float, 2> GetVRViewportDepthRemap()
{
  if (!VertexShaderManager::UseVertexDepthRange())
    return {1.0f, 0.0f};
  if (g_backend_info.bSupportsReversedDepthRange)
  {
    const float scale = std::fabs(xfmem.viewport.zRange) / 16777215.0f;
    if (xfmem.viewport.zRange < 0.0f)
      return {scale, xfmem.viewport.farZ / 16777215.0f};
    return {scale, 1.0f - xfmem.viewport.farZ / 16777215.0f};
  }
  return {xfmem.viewport.zRange / 16777215.0f, 1.0f - xfmem.viewport.farZ / 16777215.0f};
}
}  // namespace

void GeometryShaderManager::Init()
{
  constants = {};
  // New game boot: forget the previous game's XFB display region.
  VR::ResetVRFrameRegion();
  VR::CopiedPasses::Reset();
  m_vr_hud_shared_reference_valid = false;
  m_vr_hud_shared_reference_context = 0;
  m_vr_hud_stable_reference_valid = false;
  m_vr_hud_stable_reference_context = 0;
  m_vr_hud_frame_anchor_candidate_valid = false;
  m_vr_hud_frame_anchor_candidate_context = 0;
  m_vr_pane_frame_reference_w.clear();
  vr_pane_group_override = 0;
  vr_flat_screen_pane_override = false;
  vr_pane_reference_w_override = -1.0f;
  vr_pane_depth_strength = 1.0f;

  // Init any initial constants which aren't zero when bpmem is zero.
  SetViewportChanged();
  SetProjectionChanged();

  dirty = true;
}

void GeometryShaderManager::Dirty()
{
  // This function is called after a savestate is loaded.
  // Any constants that can changed based on settings should be re-calculated
  m_projection_changed = true;

  // Uses EFB scale config
  SetLinePtWidthChanged();

  dirty = true;
}

void GeometryShaderManager::SetVSExpand(VSExpand expand)
{
  if (constants.vs_expand != expand)
  {
    constants.vs_expand = expand;
    dirty = true;
  }
}

void GeometryShaderManager::SetConstants(PrimitiveType prim)
{
  if (g_ActiveConfig.stereo_mode != StereoMode::Off)
  {
#ifdef ENABLE_VR
    const bool openxr_mode = (g_ActiveConfig.stereo_mode == StereoMode::OpenXR);
#else
    const bool openxr_mode = false;
#endif

    if (m_projection_changed || openxr_mode)
    {
      m_projection_changed = false;

#ifdef ENABLE_VR
      if (openxr_mode)
      {
        auto& system = Core::System::GetInstance();
        auto& vertex_shader_manager = system.GetVertexShaderManager();
        const bool perspective = xfmem.projection.type == ProjectionType::Perspective;
        constants.stereoparams = {0.0f, 0.0f, 0.0f, 0.0f};
        constants.eye_projection = {};
        constants.eye_z_row = {};
        constants.depth_params = {};
        constants.vr_screen = {};
        constants.head_projection = {};
        constants.head_locked_params = {};
        constants.pixel_center_correction = {};
        constants.vr_pane_remap = {1.0f, 1.0f, 0.0f, 0.0f};
        constants.vr_pane_clip = {-VR::VR_PANE_CLIP_OPEN, VR::VR_PANE_CLIP_OPEN,
                                  -VR::VR_PANE_CLIP_OPEN, VR::VR_PANE_CLIP_OPEN};
        // Whether a perspective pane on the virtual screen set its clip, in the frame's NDC.
        bool pane_clipped = false;
        constants.vr_screen_texgen = {};
        const std::optional<VRScreenTexGen> screen_texgen = std::exchange(vr_screen_texgen, {});
        const bool pane_screen_override = vr_pane_screen_override;
        vr_pane_screen_override = false;  // consume
        const bool flat_screen_pane_override = vr_flat_screen_pane_override;
        vr_flat_screen_pane_override = false;  // consume
        const u64 pane_group_override = vr_pane_group_override;
        vr_pane_group_override = 0;  // consume
        const float pane_reference_w_override = vr_pane_reference_w_override;
        vr_pane_reference_w_override = -1.0f;  // consume
        const float pane_depth_strength = vr_pane_depth_strength;
        vr_pane_depth_strength = 1.0f;  // consume
        const float upm_override = vr_units_per_meter_override;
        vr_units_per_meter_override = -1.0f;  // consume
        const float headlocked_projection_scale_x = vr_headlocked_projection_scale_x;
        const float headlocked_projection_scale_y = vr_headlocked_projection_scale_y;
        const float headlocked_projection_offset_x = vr_headlocked_projection_offset_x;
        const float headlocked_projection_offset_y = vr_headlocked_projection_offset_y;
        const bool hud_self_center = vr_hud_self_center;
        vr_hud_self_center = false;  // consume
        const bool hud_anchor_candidate = vr_hud_anchor_candidate;
        vr_hud_anchor_candidate = false;  // consume
        const float hud_anchor_z_min = vr_hud_anchor_z_min;
        vr_hud_anchor_z_min = -std::numeric_limits<float>::infinity();  // consume
        const float hud_anchor_z_max = vr_hud_anchor_z_max;
        vr_hud_anchor_z_max = std::numeric_limits<float>::infinity();  // consume
        const int hud_reference_context = vr_hud_reference_context;
        vr_hud_reference_context = 0;  // consume
        vr_headlocked_projection_scale_x = 1.0f;
        vr_headlocked_projection_scale_y = 1.0f;
        vr_headlocked_projection_offset_x = 0.0f;
        vr_headlocked_projection_offset_y = 0.0f;
        // Hoisted out of the session block so it is also available when finalizing the
        // ortho/head-locked depth_params (HUD thickness) below.
        // Base scale: an engaged Camera Anchor may impose its own world scale (a first-person
        // anchor often wants a different one than the game's global value); per-draw
        // UnitsPerMeter overrides still win over both.
        const float base_upm = VR::g_openxr ? VR::g_openxr->GetEffectiveUnitsPerMeter() :
                                              g_ActiveConfig.vr_units_per_meter;
        const float upm = std::max(upm_override > 0.0f ? upm_override : base_upm, 0.0001f);
        vr_draw_units_per_meter = upm;

        const VREyeRows* vr_rows = nullptr;
        if (VR::g_openxr && VR::g_openxr->IsSessionRunning())
        {
          // Projection rows for this scale, cached until the pose they were built from changes
          // (see RefreshVREyeRowCache).
          vr_rows = &GetVREyeRows(upm);

          // Unrotated per-eye projection rows for head-locked content.
          constants.head_projection[0] = vr_rows->head_projection[0];
          constants.head_projection[1] = vr_rows->head_projection[1];
          constants.head_projection[2] = vr_rows->head_projection[2];
          constants.head_projection[3] = vr_rows->head_projection[3];
          for (u32 eye = 0; eye < 2; ++eye)
          {
            auto& row0 = constants.head_projection[eye * 2 + 0];
            auto& row1 = constants.head_projection[eye * 2 + 1];
            row0[0] *= headlocked_projection_scale_x;
            row0[3] *= headlocked_projection_scale_x;
            row0[2] -= headlocked_projection_offset_x;
            row1[1] *= headlocked_projection_scale_y;
            row1[3] *= headlocked_projection_scale_y;
            row1[2] -= headlocked_projection_offset_y;
          }
          constants.head_locked_params = {g_ActiveConfig.vr_head_locked_curvature, 0.0f, 0.0f,
                                          0.0f};
          constants.pixel_center_correction = vertex_shader_manager.constants.pixelcentercorrection;

          // Virtual screen params (for ortho draws: menus, FMV, HUD).
          const float dist = upm * g_ActiveConfig.vr_screen_distance;
          const float half_h = upm * g_ActiveConfig.vr_screen_size * 0.5f;
          const float half_w = half_h * (16.0f / 9.0f);
          // .w is unused since the per-draw depth layering was removed (Exact Screen Depth
          // reproduces the game's own depth instead of synthesizing layer offsets).
          constants.vr_screen = {half_w, half_h, dist, 0.0f};

          if (perspective)
          {
            // Detect if the game's projection flips the X axis (e.g. mirror mode in
            // Mario Kart).  The VR GS path replaces the game's projection entirely with
            // the VR eye projection, which always has a positive X scale.  If the game's
            // projection has a negative X scale, triangle winding reverses and the game
            // adjusts its cull mode accordingly — but our VR projection doesn't reproduce
            // the flip, so the cull mode becomes wrong and back-faces are shown instead of
            // front-faces.  Pass the sign to the GS so it can negate the output X when
            // needed, restoring correct winding AND the intended mirrored view.
            const float proj_x_sign = (xfmem.projection.rawProjection[0] < 0.0f) ? -1.0f : 1.0f;
            constants.stereoparams[0] = proj_x_sign;
            // The same for Y: Red Steel 2's view space points Y down, with a reflection in its
            // view matrix, and its projection flips Y back. Without the flip the VR projection
            // drew the world upside down with every triangle reversed (front faces culled).
            const float proj_y_sign = (xfmem.projection.rawProjection[2] < 0.0f) ? -1.0f : 1.0f;
            constants.stereoparams[1] = proj_y_sign;

            const std::array<float, 2> depth_remap = GetVRViewportDepthRemap();
            constants.depth_params = {xfmem.projection.rawProjection[4],
                                      xfmem.projection.rawProjection[5], depth_remap[0],
                                      depth_remap[1]};

            // Perspective flag consumed in the OpenXR GS path.
            constants.stereoparams[3] = 1.0f;

            // Skybox heuristic (Hydra "Detect Skybox", decided per draw by VertexManagerBase with
            // IsSkyboxDraw): an object drawn at the camera origin is rendered with the eye
            // position locked at 0,0,0 (rotation only, no IPD/positional offset) so it sits at
            // infinity instead of appearing too close.  cstereo.z is the per-draw world-position
            // weight consumed in the GS perspective path: 1.0 = normal (apply eye position), 0.0 =
            // skybox (rotation only).  This must be set for EVERY perspective VR draw, otherwise
            // normal geometry would lose its per-eye offset and stereo would break.
            constants.stereoparams[2] = vr_skybox_draw ? 0.0f : 1.0f;

            // Hydra-style viewport classification (measured against the XFB display region):
            // perspective draws in sub-screen panes (MKDD character select) must NOT be
            // head-tracked — they'd sway inside their fixed pane. Route them to the virtual
            // screen instead, with a pane->frame NDC remap so they keep their on-screen place
            // and size. Render-to-texture / offscreen passes get no VR transform at all.
            // BPFunctions::SetScissorAndViewport applies the matching viewport/scissor
            // replacement — both sides classify identically from the same latched region.
            if (g_ActiveConfig.vr_panes_on_screen || g_ActiveConfig.vr_detect_render_targets)
            {
              const int pane_x_off = bpmem.scissorOffset.x << 1;
              const int pane_y_off = bpmem.scissorOffset.y << 1;
              const VR::VRFrameRegion frame = VR::GetVRFrameRegion();
              const VR::VRViewportClass vp_class = VR::ClassifyVRViewport(
                  xfmem.viewport, VR::GetVRScissor(), pane_x_off, pane_y_off);
              if (g_ActiveConfig.vr_panes_on_screen && g_ActiveConfig.vr_virtual_screen &&
                  frame.valid && vp_class == VR::VRViewportClass::HudElement)
              {
                constants.stereoparams[3] = -1.0f;  // virtual-screen (Screen) route
                constants.vr_pane_remap =
                    VR::CalculateVRPaneRemap(xfmem.viewport, pane_x_off, pane_y_off, frame);
                // Clipped to its pane, as the console's viewport and scissor clip it: the road
                // of Scarface: The World Is Yours' minimap runs far beyond its pane, and showed
                // beside the screen.
                constants.vr_pane_clip = VR::CalculateVRPaneRect(
                    xfmem.viewport, bpmem.scissorTL.x, bpmem.scissorTL.y, bpmem.scissorBR.x,
                    bpmem.scissorBR.y, pane_x_off, pane_y_off, frame);
                pane_clipped = true;
              }
              else if (g_ActiveConfig.vr_detect_render_targets &&
                       (vp_class == VR::VRViewportClass::RenderToTexture ||
                        vp_class == VR::VRViewportClass::Offscreen))
              {
                // Shadow/env-map pass (or draw outside the display region): keep the game's
                // own projection untouched — the result is sampled as a texture, so any VR
                // reprojection would bake head pose into it.
                constants.stereoparams[3] = 0.0f;
              }
            }
          }
          else if (g_ActiveConfig.vr_virtual_screen)
          {
            // Orthographic VR flag — signals GS to use virtual screen path.
            constants.stereoparams[3] = -1.0f;

            // Ortho render-to-texture / offscreen passes (see the perspective branch above):
            // keep the game's projection; their output is read back, not shown on screen.
            if (g_ActiveConfig.vr_detect_render_targets)
            {
              const int pane_x_off = bpmem.scissorOffset.x << 1;
              const int pane_y_off = bpmem.scissorOffset.y << 1;
              const VR::VRViewportClass vp_class = VR::ClassifyVRViewport(
                  xfmem.viewport, VR::GetVRScissor(), pane_x_off, pane_y_off);
              if (vp_class == VR::VRViewportClass::RenderToTexture ||
                  vp_class == VR::VRViewportClass::Offscreen)
              {
                constants.stereoparams[3] = 0.0f;
              }
            }
          }

          // Explicit Screen Pane is intentionally independent of the broad classifier. It is
          // for game-specific full-width or otherwise unusual perspective panes which must stay
          // attached to the virtual screen (for example MKDD's 608x348 character band). Unlike
          // the flat Screen route, it retains the model's perspective depth around the screen
          // plane. The shaders normalize each vertex's original clip W by this model-origin W.
          if (perspective && pane_screen_override)
          {
            const int pane_x_off = bpmem.scissorOffset.x << 1;
            const int pane_y_off = bpmem.scissorOffset.y << 1;
            const VR::VRFrameRegion frame = VR::GetVRFrameRegion();
            const float reference_view_z = vertex_shader_manager.constants.posnormalmatrix[2][3];
            if (frame.valid)
            {
              constants.stereoparams[3] = VR_STEREO_SCREEN_PANE_3D;
              constants.vr_pane_remap =
                  VR::CalculateVRPaneRemap(xfmem.viewport, pane_x_off, pane_y_off, frame);
              // What the console shows of it: its viewport cut by its scissor. A scissor alone
              // leaves the frame's edges open, and the background disc of Super Smash Bros.
              // Melee's versus screen, drawn far beyond the frame, showed above and below it.
              constants.vr_pane_clip = VR::CalculateVRPaneRect(
                  xfmem.viewport, bpmem.scissorTL.x, bpmem.scissorTL.y, bpmem.scissorBR.x,
                  bpmem.scissorBR.y, pane_x_off, pane_y_off, frame);
              pane_clipped = true;
              constants.head_locked_params[2] = 1.0f - std::clamp(pane_depth_strength, 0.0f, 1.0f);
              const float draw_reference_w =
                  pane_reference_w_override > 0.0f ?
                      pane_reference_w_override :
                      VR::CalculateVRPaneReferenceW(reference_view_z,
                                                    xfmem.projection.rawProjection[4],
                                                    xfmem.projection.rawProjection[5]);
              if (pane_group_override != 0)
              {
                const auto it =
                    m_vr_pane_frame_reference_w.try_emplace(pane_group_override, draw_reference_w)
                        .first;
                constants.head_locked_params[3] = it->second;
              }
              else
              {
                constants.head_locked_params[3] = draw_reference_w;
              }
            }
          }
        }

        // Per-draw VR stereo override (screen/fullscreen handling from shader overrides). Its
        // routes place the draw with the session's eye rows and virtual screen, which only a
        // running session sets. Without one (the window while the headset shows nothing: the
        // visionOS window after the immersive space closed) they are zero, and a routed HUD or
        // menu collapsed to nothing; the draw keeps the game's own projection instead.
        if (!std::isnan(vr_stereo_override))
        {
          if (vr_rows)
            constants.stereoparams[3] = vr_stereo_override;
          vr_stereo_override = std::numeric_limits<float>::quiet_NaN();
        }

        // A frame the headset shows on the flat panel (VR::IsVRNativeFrames): every draw as the
        // console draws it, both layers alike.
        if (VR::IsVRNativeFrames())
          constants.stereoparams[3] = 0.0f;

        // Scene: an orthographic draw put back in the 3D scene at the depth it writes, on the
        // perspective route with the game camera's rows at the scene's scale. Its view point goes
        // to the scene camera's view in the shaders (VR::CalculateVRSceneDepthPlacement); its
        // depth is the scene's (cvr_depth). Without a 3D view in this frame or the one before, the
        // virtual screen.
        if (constants.stereoparams[3] == VR_STEREO_SCENE_DEPTH)
        {
          std::optional<VR::VRSceneDepthPlacement> placement;
          VR::VRSceneView scene;
          std::array<float, 2> scene_depth{};
          std::array<float, 4> scene_viewport{};
          float scene_upm = upm;
          if (vr_rows && !perspective &&
              GetVRSceneCamera(&scene.projection, &scene_depth, &scene_viewport, &scene_upm))
          {
            scene.center_x = scene_viewport[0];
            scene.center_y = scene_viewport[1];
            scene.half_width = scene_viewport[2];
            scene.half_height = scene_viewport[3];
            placement = VR::CalculateVRSceneDepthPlacement(
                scene, scene_depth, xfmem.projection.rawProjection, xfmem.viewport,
                bpmem.scissorOffset.x << 1, bpmem.scissorOffset.y << 1);
          }
          if (placement)
          {
            // The scene's draws mirror their view point back when their projection mirrors
            // (stereoparams.xy); the placement already did, with the magnitudes of p0 and p2.
            constants.stereoparams = {1.0f, 1.0f, 1.0f, VR_STEREO_SCENE_DEPTH};
            constants.vr_pane_remap = placement->xy;
            // An N64 scene (N64FOV): the scene's own draws take their view back to the game
            // camera's (below), and so does the placement.
            if (const auto n64 =
                    VR::CalculateVRN64ViewRemap(scene.projection, g_ActiveConfig.vr_n64_fov))
            {
              constants.vr_pane_remap = VR::ApplyVRN64ViewRemap(placement->xy, *n64);
            }
            constants.vr_screen = {placement->depth[0], placement->depth[1], 0.0f, 0.0f};
            const std::array<float, 2> depth_remap = GetVRViewportDepthRemap();
            constants.depth_params = {scene_depth[0], scene_depth[1], depth_remap[0],
                                      depth_remap[1]};
            constants.vr_pane_clip = {-VR::VR_PANE_CLIP_OPEN, VR::VR_PANE_CLIP_OPEN,
                                      -VR::VR_PANE_CLIP_OPEN, VR::VR_PANE_CLIP_OPEN};
            if (std::abs(scene_upm - upm) > 0.0001f)
            {
              vr_rows = &GetVREyeRows(scene_upm);
              vr_draw_units_per_meter = scene_upm;
            }
          }
          else
          {
            constants.stereoparams[3] = -1.0f;
          }
        }

        // The frame's 3D view (SceneHUDDepth): a draw from the game camera.
        if (perspective && constants.stereoparams[3] > 0.5f && constants.stereoparams[3] < 1.5f)
        {
          const auto& raw = xfmem.projection.rawProjection;
          m_vr_scene_camera.projection = {raw[0], raw[1], raw[2], raw[3]};
          m_vr_scene_camera.depth = {raw[4], raw[5]};
          m_vr_scene_camera.viewport = {
              xfmem.viewport.xOrig - static_cast<float>(bpmem.scissorOffset.x << 1),
              xfmem.viewport.yOrig - static_cast<float>(bpmem.scissorOffset.y << 1),
              xfmem.viewport.wd, xfmem.viewport.ht};
          m_vr_scene_camera.units_per_meter = upm;
          m_vr_scene_camera.frame = m_vr_frame_count;
          m_vr_scene_camera.valid = true;
        }

        // An orthographic pane on the virtual screen: its NDC spans its viewport only. The shaders
        // clip it exactly (OpenGL's GS only at its left and right edges); the scissor
        // VertexManagerBase sets covers the pane in both eyes.
        if (std::exchange(vr_ortho_pane, false) && !perspective &&
            constants.stereoparams[3] == -1.0f)
        {
          const int x_off = bpmem.scissorOffset.x << 1;
          const int y_off = bpmem.scissorOffset.y << 1;
          const VR::VRFrameRegion frame = VR::GetVRFrameRegion();
          constants.vr_pane_remap = VR::CalculateVRPaneRemap(xfmem.viewport, x_off, y_off, frame);
          constants.vr_pane_clip =
              VR::CalculateVRPaneRect(xfmem.viewport, bpmem.scissorTL.x, bpmem.scissorTL.y,
                                      bpmem.scissorBR.x, bpmem.scissorBR.y, x_off, y_off, frame);
        }
        // Any other draw on the virtual screen (orthographic, or perspective with a screen
        // override): what the console shows of it, its viewport cut by its scissor (parts of a
        // menu waiting beside the screen, scenery beyond the camera's view). The shaders clip to it
        // exactly, OpenGL's GS only at its left and right edges. A perspective pane has its own
        // clip in the frame (pane_clipped).
        else if (constants.stereoparams[3] == -1.0f && !(perspective && pane_clipped))
        {
          constants.vr_pane_clip = VR::CalculateVRViewportClip(
              xfmem.viewport, bpmem.scissorTL.x, bpmem.scissorTL.y, bpmem.scissorBR.x,
              bpmem.scissorBR.y, bpmem.scissorOffset.x << 1, bpmem.scissorOffset.y << 1);
        }

        // SceneHUDDepth: in a frame with a 3D scene, a draw headed for the virtual screen goes over
        // the scene instead, where the game's camera shows its place on the screen, at that depth
        // in the camera's view: a flare drawn in 2D at an engine, a frame around a target or the
        // crosshair stay on what they mark (Rogue Leader). Its clip follows it to the new
        // coordinates, and it takes the scene's scale.
        vr_last_draw_scene_screen = false;
        if (vr_rows && constants.stereoparams[3] == -1.0f)
        {
          VR::VRSceneView scene;
          std::array<float, 4> scene_viewport{};
          float scene_upm = upm;
          if (GetVRSceneView(&scene.projection, &scene_viewport, &scene_upm))
          {
            scene.center_x = scene_viewport[0];
            scene.center_y = scene_viewport[1];
            scene.half_width = scene_viewport[2];
            scene.half_height = scene_viewport[3];
            const auto placement = VR::CalculateVRScenePlacement(
                scene, xfmem.viewport, bpmem.scissorOffset.x << 1, bpmem.scissorOffset.y << 1,
                g_ActiveConfig.vr_scene_hud_depth);
            if (placement)
            {
              constants.vr_pane_clip = VR::RemapVRPaneClip(
                  constants.vr_pane_clip, constants.vr_pane_remap, placement->remap);
              constants.vr_pane_remap = placement->remap;
              constants.vr_screen = {placement->screen[0], placement->screen[1],
                                     placement->screen[2], 0.0f};
              constants.stereoparams[3] = VR_STEREO_SCENE_SCREEN;
              vr_last_draw_scene_screen = true;
              if (std::abs(scene_upm - upm) > 0.0001f)
              {
                vr_rows = &GetVREyeRows(scene_upm);
                vr_draw_units_per_meter = scene_upm;
              }
            }
          }
        }

        // A 3D scene draw the game cuts with a window of its screen (Perfect Dark draws each room
        // through the doorways it is seen by): the shaders cut it with the planes through the
        // game's camera and the window's edges, and BPFunctions opens the EFB scissor
        // (VR::GetVRSceneWindow decides both). The EFB rectangle cut each eye's view at the wrong
        // place: black bands that followed the head.
        if (perspective && constants.stereoparams[3] == 1.0f)
        {
          // The perspective route's view point remap (vp.xy * r.xy + vp.z * r.zw in the shaders):
          // an N64 game's coordinates taken back to its camera (N64FOV), else the identity.
          const auto& raw = xfmem.projection.rawProjection;
          const std::array<float, 4> projection = {raw[0], raw[1], raw[2], raw[3]};
          if (VR::IsVRN64Projection(projection))
            VR::NoteVRN64Projection();
          constants.vr_pane_remap =
              VR::CalculateVRN64ViewRemap(projection, g_ActiveConfig.vr_n64_fov)
                  .value_or(std::array<float, 4>{1.0f, 1.0f, 0.0f, 0.0f});
        }
        if (vr_rows && perspective && constants.stereoparams[3] == 1.0f)
        {
          const int x_off = bpmem.scissorOffset.x << 1;
          const int y_off = bpmem.scissorOffset.y << 1;
          if (VR::GetVRSceneWindow(xfmem.viewport, VR::GetVRScissor(), x_off, y_off) ==
              VR::VRSceneWindow::Planes)
          {
            constants.vr_pane_clip =
                VR::CalculateVRViewportClip(xfmem.viewport, bpmem.scissorTL.x, bpmem.scissorTL.y,
                                            bpmem.scissorBR.x, bpmem.scissorBR.y, x_off, y_off);
          }
        }

        if (vr_rows)
        {
          // Only the normal immersive-perspective route represents the game camera (and the draws
          // placed over its scene).  Virtual screens (including orthographic HUD and perspective
          // Screen Pane draws) stay tied to the tracked room pose and therefore do not inherit
          // Free Look or camera offsets (the Lean Back Angle turns both rows).
          const bool use_game_camera =
              (constants.stereoparams[3] > 0.5f && constants.stereoparams[3] < 1.5f) ||
              constants.stereoparams[3] == VR_STEREO_SCENE_SCREEN;
          const auto& eye_projection =
              use_game_camera ? vr_rows->eye_projection : vr_rows->tracked_eye_projection;
          const auto& eye_z_row = use_game_camera ? vr_rows->eye_z_row : vr_rows->tracked_eye_z_row;
          constants.eye_projection[0] = eye_projection[0];
          constants.eye_projection[1] = eye_projection[1];
          constants.eye_projection[2] = eye_projection[2];
          constants.eye_projection[3] = eye_projection[3];
          constants.eye_z_row[0] = eye_z_row[0];
          constants.eye_z_row[1] = eye_z_row[1];
        }
        // The fullscreen route projects nothing: each eye's first projection row carries its
        // offset instead.
        if (constants.stereoparams[3] == VR_STEREO_FULLSCREEN_PER_EYE)
        {
          for (size_t eye = 0; eye < 2; ++eye)
          {
            constants.eye_projection[eye * 2] = {vr_fullscreen_eye_offsets[eye][0],
                                                 vr_fullscreen_eye_offsets[eye][1], 0.0f, 0.0f};
          }
        }
        // A texgen that is the vertex's place on the game's screen, on the perspective route: the
        // shaders compute it with each eye's clip position (PerEyeScreenTexCoords).
        if (screen_texgen && vr_rows && constants.stereoparams[3] > 0.5f &&
            constants.stereoparams[3] < 1.5f)
        {
          for (size_t row = 0; row < 3; ++row)
          {
            constants.vr_screen_texgen[row] = {screen_texgen->rows[row][0],
                                               screen_texgen->rows[row][1],
                                               screen_texgen->rows[row][2], 0.0f};
          }
          constants.vr_screen_texgen[0][3] = static_cast<float>(screen_texgen->texgen + 1);
          constants.vr_screen_texgen[1][3] = screen_texgen->mirror_x ? 1.0f : 0.0f;
          constants.vr_screen_texgen[2][3] = screen_texgen->mirror_y ? 1.0f : 0.0f;
        }

        const bool perspective_hud = perspective && VR::g_openxr &&
                                     VR::g_openxr->IsSessionRunning() &&
                                     constants.stereoparams[3] < -2.5f;
        if (perspective_hud)
        {
          // Model origin's view-space z (position-matrix translation).
          const float reference_view_z = vertex_shader_manager.constants.posnormalmatrix[2][3];
          // A radar or minimap (hud_self_center, Metroid Prime's radar) is a flat overlay whose
          // blip geometry spans a large depth.  Under the SHARED scene transform that spread clips
          // behind the camera and the whole minimap vanishes at low HUD distances.  Self-centre it
          // on its own origin depth (its own, smaller scale — the pre-shared-reference behaviour)
          // so it stays at `distance` and visible.  Coherent 3D content (Samus + hook, beam boxes)
          // keeps the shared reference so its relative depth survives. (Metroid Prime's combat
          // radar draws share the HUD body's projection, so the depth-outlier check below is what
          // actually catches them.  The flag is kept as a cheap explicit opt-out.)
          const bool self_center_layer = hud_self_center;
          const bool valid_reference = std::isfinite(reference_view_z) && reference_view_z < 0.0f;
          if (hud_anchor_candidate && !self_center_layer && valid_reference)
          {
            // Pick the farthest stable HUD-body origin seen this frame as the anchor for the next
            // frame. Free-aim adds/moves nearer reticle pieces, but those are not anchor candidates
            // and cannot pull the whole 3D HUD plane toward the camera. The entry's depth range
            // keeps out anchors that sit elsewhere (Prime 1's grappling-hook arm, around -32).
            const bool stable_reference_allowed =
                reference_view_z >= hud_anchor_z_min && reference_view_z <= hud_anchor_z_max;
            const bool replace_candidate =
                stable_reference_allowed &&
                (!m_vr_hud_frame_anchor_candidate_valid ||
                 hud_reference_context != m_vr_hud_frame_anchor_candidate_context ||
                 reference_view_z < m_vr_hud_frame_anchor_candidate_z);
            if (replace_candidate)
            {
              m_vr_hud_frame_anchor_candidate_z = reference_view_z;
              m_vr_hud_frame_anchor_candidate_valid = true;
              m_vr_hud_frame_anchor_candidate_context = hud_reference_context;
            }
          }
          // Reuse ONE shared reference for all coherent -3 draws in this frame, so every Prime
          // perspective-HUD model shares a single headlocked transform and keeps its relative scene
          // depth (the grappling hook behind Samus's arm, stacked beam boxes). The reference comes
          // from the previous frame's stable HUD body anchor when available. First-frame fallback
          // uses the first coherent draw only until a stable anchor is promoted at the frame
          // boundary.
          const bool stable_reference_matches =
              m_vr_hud_stable_reference_valid &&
              m_vr_hud_stable_reference_context == hud_reference_context;
          if ((!m_vr_hud_shared_reference_valid ||
               m_vr_hud_shared_reference_context != hud_reference_context) &&
              !self_center_layer)
          {
            if (stable_reference_matches)
            {
              m_vr_hud_shared_reference_z = m_vr_hud_stable_reference_z;
              m_vr_hud_shared_reference_valid = true;
              m_vr_hud_shared_reference_context = hud_reference_context;
            }
            else if (valid_reference)
            {
              m_vr_hud_shared_reference_z = reference_view_z;
              m_vr_hud_shared_reference_valid = true;
              m_vr_hud_shared_reference_context = hud_reference_context;
            }
          }
          const float shared_reference_z =
              m_vr_hud_shared_reference_valid ? m_vr_hud_shared_reference_z : reference_view_z;
          // Depth-outlier draws self-centre on their own origin (their own, smaller/larger scale —
          // the pre-shared-reference behaviour).  Under the SHARED transform, a draw sitting much
          // closer to the camera than the reference (the minimap surface/blips at view-z ~-1..-5 vs
          // the ~-20 HUD reference) slides behind the near plane whenever Distance < Size
          // (pos.z = sizeRef - dist) and progressively vanishes.  Coherent draws (Samus + hook,
          // beam boxes — all within ~0.7-1.2x of the reference) keep the shared scene so their
          // relative depth survives.
          bool depth_outlier = false;
          if (std::isfinite(reference_view_z) && reference_view_z < 0.0f &&
              shared_reference_z < 0.0f)
          {
            const float depth_ratio = reference_view_z / shared_reference_z;
            depth_outlier = depth_ratio < 0.5f || depth_ratio > 2.0f;
            // The origin is the model's, not always its geometry's: Metroid Prime 3's frame lines
            // and counters and Metroid Prime's energy tanks have it 4 to 6 units in front of the
            // camera, their vertices 16 to 22 units away with the rest of the HUD. Self-centred on
            // the origin, those vertices went metres behind the HUD. A model whose vertices lie
            // in the reference's depth band keeps the shared transform; Prime 3's hyper mode
            // overlays, 0 to 7 units away, stay outliers.
            if (depth_outlier && vr_hud_draw_depth)
            {
              const DrawDepthRange& depth = vr_hud_draw_depth->GetFew();
              const float reference_depth = -shared_reference_z;
              if (depth.valid && depth.min >= 0.4f * reference_depth &&
                  depth.max <= 2.0f * reference_depth)
              {
                depth_outlier = false;
              }
            }
          }
          const float ref_for_transform =
              (self_center_layer || depth_outlier) ? reference_view_z : shared_reference_z;
          const PerspectiveHudTransform transform = CalculatePerspectiveHudTransform(
              xfmem.projection.rawProjection, upm, ref_for_transform);
          if (transform.valid)
          {
            constants.vr_screen[0] = transform.position[0];
            constants.vr_screen[1] = transform.position[1];
            constants.vr_screen[2] = transform.position[2];
            constants.head_locked_params[1] = transform.scale[0];
            constants.head_locked_params[2] = transform.scale[1];
            constants.head_locked_params[3] = transform.scale[2];
            constants.depth_params[3] = transform.distance;
          }
          else
          {
            constants.stereoparams[3] = -2.0f;
          }
        }

        // A draw projected for the headset: the eye images fill its viewport, which the VR
        // presentation of the XFB copy takes (VR::ObserveVRCanvasViewport). Not a native one
        // (route 0, or moved per eye).
        if (vr_rows && std::abs(constants.stereoparams[3]) > 0.5f &&
            g_ActiveConfig.vr_remove_bars && g_ActiveConfig.vr_frame_size_from_xfb)
        {
          const int scissor_width =
              static_cast<int>(bpmem.scissorBR.x) - static_cast<int>(bpmem.scissorTL.x) + 1;
          const int scissor_height =
              static_cast<int>(bpmem.scissorBR.y) - static_cast<int>(bpmem.scissorTL.y) + 1;
          if (scissor_width >=
                  static_cast<int>(std::lround(2.0f * std::fabs(xfmem.viewport.wd))) * 9 / 10 &&
              scissor_height >= static_cast<int>(std::lround(std::fabs(xfmem.viewport.ht))))
          {
            VR::ObserveVRCanvasViewport(xfmem.viewport, VR::GetVRScissor(),
                                        bpmem.scissorOffset.x << 1, bpmem.scissorOffset.y << 1,
                                        perspective);
          }
        }

        // For ortho/screen draws, pass depth params via depth_params
        // (depth_params is otherwise unused for non-perspective draws).
        // .x = unused, .y = element depth (within draw call),
        // .z = HUD thickness in game units (world-space depth spread across the layer's ortho-Z)
        if (constants.stereoparams[3] < -0.5f)
        {
          // Per-override element depth if set, otherwise the baked-in default. Element Depth is
          // no longer user-configurable (Exact Screen Depth superseded it); this fixed value is
          // the old slider default, kept only so the legacy fallback path still spreads elements.
          constexpr float kDefaultElementDepth = 0.001f;
          constants.depth_params[1] = (vr_element_depth_override >= 0.0f) ?
                                          vr_element_depth_override :
                                          kDefaultElementDepth;
          vr_element_depth_override = -1.0f;  // consume
          // Gives a 2D layer (HUD/menu) real 3D depth: ortho-Z elements spread across this
          // many game units of world-space thickness (Hydra "HudThickness").  0 = flat.
          constants.depth_params[2] =
              flat_screen_pane_override ? 0.0f : upm * g_ActiveConfig.vr_hud_thickness;
          if (perspective_hud)
            constants.depth_params[3] = constants.depth_params[3] > 0.0f ?
                                            constants.depth_params[3] :
                                            upm * g_ActiveConfig.vr_screen_distance;
        }

        dirty = true;
      }
      else
#endif
          if (xfmem.projection.type == ProjectionType::Perspective)
      {
        const float offset = g_ActiveConfig.stereo_depth;
        constants.stereoparams[0] = g_ActiveConfig.bStereoSwapEyes ? offset : -offset;
        constants.stereoparams[1] = g_ActiveConfig.bStereoSwapEyes ? -offset : offset;
        constants.stereoparams[2] = g_ActiveConfig.stereo_convergence;
        constants.stereoparams[3] = 0.0f;
        dirty = true;
      }
      else
      {
        constants.stereoparams[0] = 0.0f;
        constants.stereoparams[1] = 0.0f;
        constants.stereoparams[2] = 0.0f;
        constants.stereoparams[3] = 0.0f;
        dirty = true;
      }
    }
  }

  if (g_ActiveConfig.UseVSForLinePointExpand())
  {
    if (prim == PrimitiveType::Points)
      SetVSExpand(VSExpand::Point);
    else if (prim == PrimitiveType::Lines)
      SetVSExpand(VSExpand::Line);
    else
      SetVSExpand(VSExpand::None);
  }

  if (m_viewport_changed)
  {
    m_viewport_changed = false;

    constants.lineptparams[0] = 2.0f * xfmem.viewport.wd;
    constants.lineptparams[1] = -2.0f * xfmem.viewport.ht;

    dirty = true;
  }
}

void GeometryShaderManager::SetViewportChanged()
{
  m_viewport_changed = true;
}

void GeometryShaderManager::SetProjectionChanged()
{
  m_projection_changed = true;
}

#ifdef ENABLE_VR
void GeometryShaderManager::RefreshVREyeRowCache()
{
  // Rows stay valid while the pose they were built from does. Under the head-pose lock
  // (ImmediateXFB off) that is until the XFB-copy frame boundary invalidates them, so every
  // draw of a game frame sees one pose even when presents interleave with the next frame's
  // draws. Otherwise it is until OpenXRManager publishes a new pose generation (LocateViews,
  // a Camera Anchor commit), so draws keep using the freshest pose without rebuilding the rows
  // for every draw. Free Look can move the camera between draws: without the lock the rows also
  // follow its view when it changes (rebuilt for every draw while Free Look was merely enabled,
  // they took 6% of the video thread in Sonic Adventure DX's 2000 draws).
  const bool lock = g_ActiveConfig.VRLockHeadPosePerFrame();
  const bool freelook = g_freelook_camera.IsActive();
  const u64 generation = VR::g_openxr->GetPoseGeneration();
  const std::array<float, 16> freelook_view =
      freelook && !lock ? g_freelook_camera.GetView().data : std::array<float, 16>{};
  if (!m_vr_pose_needs_refresh && freelook == m_vr_eye_rows_freelook &&
      (lock ||
       (generation == m_vr_eye_rows_generation && freelook_view == m_vr_eye_rows_freelook_view)))
  {
    return;
  }

  for (VREyeRows& rows : m_vr_eye_rows)
    rows.valid = false;
  m_vr_eye_rows_generation = generation;
  m_vr_eye_rows_freelook = freelook;
  m_vr_eye_rows_freelook_view = freelook_view;
  m_vr_pose_needs_refresh = false;
  // The first draw of a game frame: the game camera has its pitch for this frame, which the rows
  // remove. Only then: without the head-pose lock the rows are also rebuilt for each new head
  // pose, in the middle of a frame, when the CPU thread may already have moved the camera for a
  // later frame, and the draws after it would get that frame's pitch (parts of the world jumped
  // while the camera tilted). A VR patch's Camera Anchor, composed with the game camera of a recent
  // field, is taken at the same point.
  if (m_vr_camera_pitch_needs_latch)
  {
    VR::g_openxr->LatchGameCameraPitch();
    VR::g_openxr->LatchCameraAnchorSource();
    m_vr_camera_pitch_needs_latch = false;
  }
}

const GeometryShaderManager::VREyeRows& GeometryShaderManager::GetVREyeRows(float units_per_meter)
{
  RefreshVREyeRowCache();
  for (const VREyeRows& rows : m_vr_eye_rows)
  {
    if (rows.valid && std::abs(rows.units_per_meter - units_per_meter) <= 0.0001f)
      return rows;
  }

  VREyeRows& rows = m_vr_eye_rows[m_vr_eye_rows_next];
  m_vr_eye_rows_next = (m_vr_eye_rows_next + 1) % static_cast<u32>(m_vr_eye_rows.size());
  rows.valid = true;
  rows.units_per_meter = units_per_meter;
  VR::g_openxr->GetEyeProjectionRows(units_per_meter, rows.eye_projection, rows.eye_z_row);

  // OpenXR stereo bypasses the classic cproj path, so bake Free Look into the cached
  // game-camera rows.  Do this regardless of the current draw type: with the per-frame
  // pose lock, an ortho draw may be the one that refreshes the cache for all later
  // perspective draws in the frame.
  if (g_freelook_camera.IsActive())
  {
    const Common::Matrix44 freelook_view = g_freelook_camera.GetView();
    ApplyRowTransform(&rows.eye_projection, freelook_view);
    ApplyRowTransform(&rows.eye_z_row, freelook_view);
  }

  // A second projection from the exact same tracked pose without any game-camera adjustment.
  // Orthographic HUD and other virtual-screen routes select this, so Free Look, Camera
  // Forward/Height, and Camera Anchor only move immersive 3D geometry.
  VR::g_openxr->GetTrackedEyeProjectionRows(units_per_meter, rows.tracked_eye_projection,
                                            rows.tracked_eye_z_row);

  // Unrotated per-eye projection rows for head-locked content.
  VR::g_openxr->GetRawEyeProjectionRows(units_per_meter, rows.head_projection);

  // CPU culling cone of the game-camera rig, from the same pose as the rows above.
  rows.cull_valid = VR::g_openxr->GetHeadCullProjection(units_per_meter, rows.cull_projection);

  // Snapshot the pose the cache was built from.  SubmitFrame will use
  // this snapshot so render_pose == submit_pose regardless of any
  // later LocateViews that may clobber m_eye_views before xrEndFrame.
  VR::g_openxr->RecordRenderedEyeViews();
  return rows;
}

#endif

const std::array<std::array<float, 4>, 4>* GeometryShaderManager::GetVRCullProjection()
{
#ifdef ENABLE_VR
  if (!VR::g_openxr || !VR::g_openxr->IsSessionRunning())
    return nullptr;

  // Free Look moves the rendered camera away from the rig the cone describes.
  if (g_freelook_camera.IsActive())
    return nullptr;

  const float upm = std::max(VR::g_openxr->GetEffectiveUnitsPerMeter(), 0.0001f);
  const VREyeRows& rows = GetVREyeRows(upm);
  return rows.cull_valid ? &rows.cull_projection : nullptr;
#else
  return nullptr;
#endif
}

std::optional<std::array<float, 4>>
GeometryShaderManager::GetVRScreenRectInEyes(const std::array<float, 4>& rect)
{
#ifdef ENABLE_VR
  if (!VR::g_openxr || !VR::g_openxr->IsSessionRunning())
    return std::nullopt;

  // The virtual screen as SetConstants places it for orthographic draws.
  const float upm = std::max(VR::g_openxr->GetEffectiveUnitsPerMeter(), 0.0001f);
  const VREyeRows* rows = &GetVREyeRows(upm);
  float dist = upm * g_ActiveConfig.vr_screen_distance;
  float half_h = upm * g_ActiveConfig.vr_screen_size * 0.5f;
  float half_w = half_h * (16.0f / 9.0f);
  std::array<float, 4> screen_rect = rect;
  const auto* eye_projection = &rows->tracked_eye_projection;
  const auto* eye_z_row = &rows->tracked_eye_z_row;

  // Or over the 3D scene (SceneHUDDepth), as SetConstants places the draw: the rectangle, in the
  // frame's NDC, in the plane's coordinates, seen with the game camera's rows at the scene's scale.
  VR::VRSceneView scene;
  std::array<float, 4> scene_viewport{};
  float scene_upm = upm;
  if (GetVRSceneView(&scene.projection, &scene_viewport, &scene_upm))
  {
    scene.center_x = scene_viewport[0];
    scene.center_y = scene_viewport[1];
    scene.half_width = scene_viewport[2];
    scene.half_height = scene_viewport[3];
    const int x_off = bpmem.scissorOffset.x << 1;
    const int y_off = bpmem.scissorOffset.y << 1;
    const auto placement = VR::CalculateVRScenePlacement(scene, xfmem.viewport, x_off, y_off,
                                                         g_ActiveConfig.vr_scene_hud_depth);
    if (placement)
    {
      screen_rect = VR::RemapVRPaneClip(
          rect, VR::CalculateVRPaneRemap(xfmem.viewport, x_off, y_off, VR::GetVRFrameRegion()),
          placement->remap);
      half_w = placement->screen[0];
      half_h = placement->screen[1];
      dist = placement->screen[2];
      rows = &GetVREyeRows(scene_upm);
      eye_projection = &rows->eye_projection;
      eye_z_row = &rows->eye_z_row;
    }
  }

  constexpr float inf = std::numeric_limits<float>::infinity();
  std::array<float, 4> box{inf, -inf, inf, -inf};
  const auto dot = [](const std::array<float, 4>& row, const std::array<float, 4>& p) {
    return row[0] * p[0] + row[1] * p[1] + row[2] * p[2] + row[3] * p[3];
  };
  for (size_t eye = 0; eye < 2; ++eye)
  {
    for (const float x : {screen_rect[0], screen_rect[1]})
    {
      for (const float y : {screen_rect[2], screen_rect[3]})
      {
        const std::array<float, 4> p{x * half_w, y * half_h, -dist, 1.0f};
        const float w = -dot((*eye_z_row)[eye], p);
        if (w < 1.0e-5f)
          return std::nullopt;
        const float ndc_x = dot((*eye_projection)[eye * 2], p) / w;
        const float ndc_y = dot((*eye_projection)[eye * 2 + 1], p) / w;
        box = {std::min(box[0], ndc_x), std::max(box[1], ndc_x), std::min(box[2], ndc_y),
               std::max(box[3], ndc_y)};
      }
    }
  }
  return box;
#else
  return std::nullopt;
#endif
}

void GeometryShaderManager::InvalidateVRGameCameraPitch()
{
  m_vr_camera_pitch_needs_latch = true;
  m_vr_pose_needs_refresh = true;
}

void GeometryShaderManager::InvalidateVRHeadPose()
{
  m_vr_pose_needs_refresh = true;
  if (m_vr_hud_frame_anchor_candidate_valid)
  {
    // The candidate already passed its entry's anchor depth range when it was chosen.
    const bool accept_candidate =
        !m_vr_hud_stable_reference_valid ||
        m_vr_hud_frame_anchor_candidate_context != m_vr_hud_stable_reference_context ||
        m_vr_hud_frame_anchor_candidate_z < m_vr_hud_stable_reference_z;
    // Within one HUD context, keep the farthest allowed stable body anchor so free-aim cannot pull
    // the whole 3D HUD toward the camera.  Across contexts, such as combat HUD -> pause/map UI,
    // replace the stable reference so menu models do not inherit the combat HUD depth.
    if (accept_candidate)
    {
      m_vr_hud_stable_reference_z = m_vr_hud_frame_anchor_candidate_z;
      m_vr_hud_stable_reference_valid = true;
      m_vr_hud_stable_reference_context = m_vr_hud_frame_anchor_candidate_context;
    }
    m_vr_hud_frame_anchor_candidate_valid = false;
  }
  // Reuse the promoted stable perspective-HUD reference on the next frame.
  m_vr_hud_shared_reference_valid = false;
}

void GeometryShaderManager::OnEndFrame()
{
  m_vr_pane_frame_reference_w.clear();
  ++m_vr_frame_count;
}

bool GeometryShaderManager::GetVRSceneView(std::array<float, 4>* projection,
                                           std::array<float, 4>* viewport,
                                           float* units_per_meter) const
{
  std::array<float, 2> depth;
  return g_ActiveConfig.vr_scene_hud_depth > 0.0f &&
         GetVRSceneCamera(projection, &depth, viewport, units_per_meter);
}

bool GeometryShaderManager::GetVRSceneCamera(std::array<float, 4>* projection,
                                             std::array<float, 2>* depth,
                                             std::array<float, 4>* viewport,
                                             float* units_per_meter) const
{
  if (!m_vr_scene_camera.valid || m_vr_frame_count - m_vr_scene_camera.frame > 1)
    return false;
  *projection = m_vr_scene_camera.projection;
  *depth = m_vr_scene_camera.depth;
  *viewport = m_vr_scene_camera.viewport;
  *units_per_meter = std::max(m_vr_scene_camera.units_per_meter, 0.0001f);
  return true;
}

void GeometryShaderManager::SetLinePtWidthChanged()
{
  constants.lineptparams[2] = bpmem.lineptwidth.linesize / 6.f;
  constants.lineptparams[3] = bpmem.lineptwidth.pointsize / 6.f;
  constants.texoffset[2] = LINE_PT_TEX_OFFSETS[bpmem.lineptwidth.lineoff];
  constants.texoffset[3] = LINE_PT_TEX_OFFSETS[bpmem.lineptwidth.pointoff];
  dirty = true;
}

void GeometryShaderManager::SetTexCoordChanged(u8 texmapid)
{
  TCoordInfo& tc = bpmem.texcoords[texmapid];
  int bitmask = 1 << texmapid;
  constants.texoffset[0] &= ~bitmask;
  constants.texoffset[0] |= tc.s.line_offset << texmapid;
  constants.texoffset[1] &= ~bitmask;
  constants.texoffset[1] |= tc.s.point_offset << texmapid;
  dirty = true;
}

void GeometryShaderManager::DoState(PointerWrap& p)
{
  p.Do(m_projection_changed);
  p.Do(m_viewport_changed);

  // vr_pane_clip is rebuilt for every draw. Leaving it out keeps the savestate layout, so
  // existing savestates still load.
  p.DoArray(reinterpret_cast<u8*>(&constants),
            static_cast<u32>(offsetof(GeometryShaderConstants, vr_pane_clip)));

  if (p.IsReadMode())
  {
    // Fixup the current state from global GPU state
    // NOTE: This requires that all GPU memory has been loaded already.
    Dirty();
    vr_pane_screen_override = false;
    vr_flat_screen_pane_override = false;
    vr_pane_group_override = 0;
    vr_pane_reference_w_override = -1.0f;
    vr_pane_depth_strength = 1.0f;
    m_vr_pane_frame_reference_w.clear();
  }
}
