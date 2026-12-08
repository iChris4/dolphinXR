// Copyright 2014 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>

#include "Common/CommonTypes.h"
#include "VideoCommon/ConstantManager.h"

class DrawDepthSource;
class PointerWrap;
enum class PrimitiveType : u32;

// Detect Skybox: a perspective draw placed at the camera (its position matrix has no
// translation) and not the identity is a sky, rendered with head rotation only.
// - Games compute that translation as the camera position minus itself, and float rounding
//   leaves noise that grows with the world coordinates: a few millionths in Rogue Leader, 1/64 in
//   SSX 3 (positions around 200000). With an exact test the sky jumped between infinity and its
//   real distance from frame to frame. So the object's origin only has to be nearer to the camera
//   than the near plane (Metroid Prime's map pieces, 2 units away with a near plane of 1, are not
//   at the camera) and within a small fraction of the distance of the draw's closest vertex.
// - A HUD drawn in perspective at the camera has no translation either (Rogue Leader's cockpit
//   gauges, 6 near planes away), while a sky is far: the closest vertex must be this many near
//   planes away (Metroid Prime's sky starts at 43, Rogue Leader's at 200, SSX 3's at about 100).
// - Once a sky is drawn, the objects drawn with it, at the camera and with the same projection
//   load, are part of it from fewer near planes: Metroid Prime 3 draws a planet's atmosphere
//   around the camera after its sky, 13 near planes away (Norion from the gunship, from the
//   GFS Olympus and in the intro), and it floated in front of the planet the sky put at infinity.
// - Some games keep their sky dome off the camera. Sonic Adventure DX's follows the camera across
//   the ground (to a ten-thousandth of a unit) but keeps its own height: in Emerald Coast it is
//   130 units below the camera on the beach and 429 below it on the bridges, its closest vertex
//   1349 units away or more; a fixed limit on the whole offset lost the sky up there. A game's
//   SkyboxMaxOffset (game units, 0 by default) lets the origin be that far from the camera across
//   the dome's up axis (its model Y axis) and within a tenth of the closest vertex's distance.
//   Along that axis, the origin may be as far as the closest vertex: the camera is still inside
//   the dome.
// - Only a draw rendered in the 3D world is a sky (VertexManagerBase): the same game's character
//   select draws its sky picture far away at the camera, on a screen pane.
constexpr float VR_SKYBOX_MAX_RELATIVE_TRANSLATION = 1.0e-3f;
constexpr float VR_SKYBOX_MAX_RELATIVE_OFFSET = 0.1f;
constexpr float VR_SKYBOX_MAX_RELATIVE_HEIGHT = 1.0f;
constexpr float VR_SKYBOX_MIN_NEAR_PLANES = 20.0f;
constexpr float VR_SKYBOX_MIN_NEAR_PLANES_AFTER_SKY = 10.0f;

inline float SkyboxTranslationLength(const float* matrix)
{
  return std::sqrt(matrix[3] * matrix[3] + matrix[7] * matrix[7] + matrix[11] * matrix[11]);
}

// Where the model's origin is from the camera, split along its up axis (the matrix's Y column):
// across the ground (horizontal, never negative) and up (vertical, negative below the camera).
struct SkyboxOffset
{
  float horizontal = 0.0f;
  float vertical = 0.0f;
};

inline SkyboxOffset GetSkyboxOffset(const float* matrix)
{
  const float up_length =
      std::sqrt(matrix[1] * matrix[1] + matrix[5] * matrix[5] + matrix[9] * matrix[9]);
  if (!(up_length > 0.0f))
    return {SkyboxTranslationLength(matrix), 0.0f};
  const float up[3] = {matrix[1] / up_length, matrix[5] / up_length, matrix[9] / up_length};
  const float vertical = matrix[3] * up[0] + matrix[7] * up[1] + matrix[11] * up[2];
  const float across[3] = {matrix[3] - vertical * up[0], matrix[7] - vertical * up[1],
                           matrix[11] - vertical * up[2]};
  return {std::sqrt(across[0] * across[0] + across[1] * across[1] + across[2] * across[2]),
          vertical};
}

// Draws already in view space use the identity. The whole diagonal is tested: a camera that turns
// about one axis only keeps a 1 on that axis (Metroid Prime 3's gunship cockpit only pitches, and
// its [0][0] is 1 or one rounding step under it from frame to frame: testing it alone made the sky
// jump between infinity and its distance).
inline bool IsIdentityRotation(const float* matrix)
{
  return matrix[0] == 1.0f && matrix[5] == 1.0f && matrix[10] == 1.0f;
}

// The test before reading any vertex: `matrix` is the 3x4 row-major position matrix, its origin
// must be nearer to the camera than the near plane, or, across the ground, than the game's
// max_offset.
inline bool IsSkyboxCandidate(const float* matrix, float near_z, float max_offset = 0.0f)
{
  if (IsIdentityRotation(matrix))
    return false;
  if (max_offset > 0.0f)
    return GetSkyboxOffset(matrix).horizontal <= std::max(near_z, max_offset);
  return SkyboxTranslationLength(matrix) <= near_z;
}

// The full test, with the distance of the draw's closest vertex from the camera. after_sky: a sky
// was drawn earlier in the frame with the same projection load.
inline bool IsSkyboxDraw(const float* matrix, float min_distance, float near_z,
                         bool after_sky = false, float max_offset = 0.0f)
{
  const float min_near_planes =
      after_sky ? VR_SKYBOX_MIN_NEAR_PLANES_AFTER_SKY : VR_SKYBOX_MIN_NEAR_PLANES;
  if (!IsSkyboxCandidate(matrix, near_z, max_offset) || min_distance < min_near_planes * near_z)
    return false;
  if (max_offset > 0.0f)
  {
    const SkyboxOffset offset = GetSkyboxOffset(matrix);
    return offset.horizontal <= VR_SKYBOX_MAX_RELATIVE_OFFSET * min_distance &&
           std::fabs(offset.vertical) <= VR_SKYBOX_MAX_RELATIVE_HEIGHT * min_distance;
  }
  return SkyboxTranslationLength(matrix) <= VR_SKYBOX_MAX_RELATIVE_TRANSLATION * min_distance;
}

// The non-API dependent parts.
class GeometryShaderManager
{
public:
  // Special OpenXR stereo route for a perspective element anchored to a virtual-screen pane.
  // Values above 1.5 select the world-fixed 3D pane branch in the generated VR shaders.
  static constexpr float VR_STEREO_SCREEN_PANE_3D = 2.0f;
  // Same pane projection, but preserve the element's shared Z composition and write its physically
  // projected VR depth instead of reusing the game's original depth buffer values.
  static constexpr float VR_STEREO_SCREEN_PANE_3D_VR_DEPTH = 3.0f;
  // A fullscreen draw moved in each eye by vr_fullscreen_eye_offsets (PerEyeScreenCopies).
  static constexpr float VR_STEREO_FULLSCREEN_PER_EYE = 0.25f;
  // A draw headed for the virtual screen, placed over the frame's 3D scene where the game's camera
  // shows it, at SceneHUDDepth: the virtual-screen branch of the shaders with the game camera's
  // rows and the scene camera's plane (VR::CalculateVRScenePlacement).
  static constexpr float VR_STEREO_SCENE_SCREEN = -0.75f;
  // An orthographic draw put back in the frame's 3D scene at the depth it writes (the Scene
  // handling): the perspective route, whose shaders first take the draw's view point to the scene
  // camera's view (VR::CalculateVRSceneDepthPlacement, in cvr_pane_remap and cvr_screen.xy).
  static constexpr float VR_STEREO_SCENE_DEPTH = 1.25f;

  void Init();
  void Dirty();
  void DoState(PointerWrap& p);

  void SetConstants(PrimitiveType prim);
  void SetViewportChanged();
  void SetProjectionChanged();
  void SetLinePtWidthChanged();
  void SetTexCoordChanged(u8 texmapid);
  void OnEndFrame();

  // VR head-pose cache: marks the cached eye projection as stale so the next
  // SetConstants() call re-fetches it from OpenXR.  Called from BPStructs at the
  // XFB-copy boundary so a single game frame's draws all see one consistent pose.
  void InvalidateVRHeadPose();

  // A game frame ended (its XFB copy, in FIFO order): the next eye rows read the game camera's
  // pitch again (OpenXRManager::LatchGameCameraPitch).
  void InvalidateVRGameCameraPitch();

  // VR head-cone CPU culling projection for the current pose at the base world scale (see
  // OpenXRManager::GetHeadCullProjection), built together with the eye rows that draws at that
  // scale render with. nullptr while there is no usable pose.
  const std::array<std::array<float, 4>, 4>* GetVRCullProjection();

  GeometryShaderConstants constants{};
  bool dirty = false;

  // Per-draw VR stereo mode override (set before RenderDrawCall, consumed in SetConstants).
  // NaN = no override; -3.0 = force headlocked perspective HUD; -2.0 = force headlocked screen;
  // -1.0 = force screen; 0.0 = force fullscreen; 1.0 = force perspective;
  // VR_STEREO_SCREEN_PANE_3D = force a world-fixed perspective pane.
  // VR_STEREO_SCREEN_PANE_3D_VR_DEPTH = same, with physically projected depth.
  // VR_STEREO_FULLSCREEN_PER_EYE = fullscreen, moved in each eye by vr_fullscreen_eye_offsets.
  // VR_STEREO_SCENE_DEPTH = an orthographic draw put in the 3D scene at its depth (else the
  // virtual screen).
  float vr_stereo_override = std::numeric_limits<float>::quiet_NaN();
  // Per eye, the NDC offset (x, y up) of a VR_STEREO_FULLSCREEN_PER_EYE draw: a block of the
  // scene the game copied and draws back in place, taken where each eye sees it.
  std::array<std::array<float, 2>, 2> vr_fullscreen_eye_offsets{};
  // PerEyeScreenTexCoords, for the next draw: a texgen that is the vertex's place on the game's
  // screen (its index and its rows on clip x, y and w). Kept on the perspective route only, where
  // the shaders compute it from each eye's clip position (constants.vr_screen_texgen).
  struct VRScreenTexGen
  {
    u32 texgen = 0;
    std::array<std::array<float, 3>, 3> rows{};
    // The axes the game mirrors (VR::ScreenTexGen::GetMirroredAxes).
    bool mirror_x = false;
    bool mirror_y = false;
  };
  std::optional<VRScreenTexGen> vr_screen_texgen;
  // Detect Skybox's verdict for the next draw (IsSkyboxDraw), set by VertexManagerBase before
  // every draw.
  bool vr_skybox_draw = false;

  // Apply the original perspective viewport as a pane-to-frame NDC remap for one explicit
  // Screen Pane draw. The matching full-frame GPU viewport is installed by VertexManagerBase.
  bool vr_pane_screen_override = false;

  // Route one Screen Pane draw through the world-fixed 2D screen path with zero visual thickness.
  // The pane remap above still preserves its original X/Y placement.
  bool vr_flat_screen_pane_override = false;

  // An orthographic draw in a pane of the frame (Wii Sports Resort's golf course map) that goes to
  // the virtual screen: remap its NDC to the pane's place on the screen. VertexManagerBase sets it
  // for one draw, with the full-frame GPU viewport and a scissor around the pane in the eyes.
  bool vr_ortho_pane = false;

  // Where a rectangle of the virtual screen, in frame NDC {left, right, bottom, top}, shows in
  // the eyes: the box of its corners in both eyes' NDC, same layout. nullopt outside an OpenXR
  // session or when a corner is behind an eye.
  std::optional<std::array<float, 4>> GetVRScreenRectInEyes(const std::array<float, 4>& rect);

  // Whether the last draw went over the 3D scene (VR_STEREO_SCENE_SCREEN), for the agent's capture.
  bool vr_last_draw_scene_screen = false;

  // Nonzero only for a Physical VR Depth Screen Pane draw. Draws belonging to the same element
  // override share one reference W for the frame, preserving their original relative Z positions.
  u64 vr_pane_group_override = 0;

  // Screen Pane draw: the game W that lands on the virtual screen, in game units (<= 0 = the
  // model origin's W), and how much of the game's depth spread around it is kept (1 = all,
  // 0 = flat). A fixed reference is for HUDs drawn in camera space, whose model origin is the
  // camera itself.
  float vr_pane_reference_w_override = -1.0f;
  float vr_pane_depth_strength = 1.0f;

  // Per-draw element depth override from shader overrides (-1 = use global setting).
  float vr_element_depth_override = -1.0f;

  // Per-draw UPM override from shader overrides (-1 = use global setting).
  float vr_units_per_meter_override = -1.0f;

  // Per-draw headlocked projection tuning (an entry's hud_width/height/right/up).
  float vr_headlocked_projection_scale_x = 1.0f;
  float vr_headlocked_projection_scale_y = 1.0f;
  float vr_headlocked_projection_offset_x = 0.0f;
  float vr_headlocked_projection_offset_y = 0.0f;

  // Set by VertexManagerBase for the current -3 (perspective HUD) draw from its entry
  // (ShaderHunter::HeadLockedParams): a radar or minimap that self-centres on its own origin
  // depth instead of the shared per-frame reference (see SetConstants).
  bool vr_hud_self_center = false;

  // A stable perspective-HUD body piece that may give the shared reference depth when its
  // origin's view z is within [vr_hud_anchor_z_min, vr_hud_anchor_z_max]. Transient reticle or
  // menu pieces move during free-aim and must not become the anchor.
  bool vr_hud_anchor_candidate = false;
  float vr_hud_anchor_z_min = -std::numeric_limits<float>::infinity();
  float vr_hud_anchor_z_max = std::numeric_limits<float>::infinity();
  int vr_hud_reference_context = 0;

  // The vertices of the draw being rendered, set by VertexManagerBase::Flush around
  // RenderDrawCall only: the 3D HUD reads their depth when a model's origin is a depth outlier.
  const DrawDepthSource* vr_hud_draw_depth = nullptr;

  // The world scale the last SetConstants built the OpenXR eye rows for (a VR frame
  // interpolation replay rebuilds the draw's rows at that scale). 0 outside an OpenXR session.
  float vr_draw_units_per_meter = 0.0f;

private:
  // OpenXR projection rows for one world scale, all built from the same pose.
  struct VREyeRows
  {
    bool valid = false;
    float units_per_meter = 0.0f;
    std::array<std::array<float, 4>, 4> eye_projection{};
    std::array<std::array<float, 4>, 2> eye_z_row{};
    // Same pose, but without game-camera adjustments. Screen/HUD routes use these so their
    // placement is independent of Free Look and camera offsets.
    std::array<std::array<float, 4>, 4> tracked_eye_projection{};
    std::array<std::array<float, 4>, 2> tracked_eye_z_row{};
    std::array<std::array<float, 4>, 4> head_projection{};
    bool cull_valid = false;
    std::array<std::array<float, 4>, 4> cull_projection{};
  };

  void SetVSExpand(VSExpand expand);
  void RefreshVREyeRowCache();
  const VREyeRows& GetVREyeRows(float units_per_meter);

  bool m_projection_changed = false;
  bool m_viewport_changed = false;

  // Cached OpenXR projection rows, one entry per world scale in use (the game's, the HUD's,
  // per-draw overrides). Rebuilt at frame boundaries (XFB copy) while the head-pose lock is in
  // effect (VideoConfig::VRLockHeadPosePerFrame), otherwise whenever OpenXRManager publishes a
  // new pose generation (once per LocateViews) instead of for every draw.
  std::array<VREyeRows, 4> m_vr_eye_rows{};
  u32 m_vr_eye_rows_next = 0;
  u64 m_vr_eye_rows_generation = 0;
  bool m_vr_eye_rows_freelook = false;
  // The Free Look view the rows were built with (when it is active).
  std::array<float, 16> m_vr_eye_rows_freelook_view{};
  bool m_vr_pose_needs_refresh = true;
  // The game camera's pitch is read once per game frame, whatever rebuilds the rows in between.
  bool m_vr_camera_pitch_needs_latch = true;

  // Shared reference depth for the headlocked perspective HUD (-3) path.  Stable body layers choose
  // the next frame's anchor; all coherent draws in a frame reuse one anchor so they share ONE
  // coherent transform and keep their relative scene depth.  Per-draw centring instead collapsed
  // every origin to scale.z - distance and inverted it (because scale.z ~ size_ref/(-refZ)).
  float m_vr_hud_shared_reference_z = 0.0f;
  bool m_vr_hud_shared_reference_valid = false;
  int m_vr_hud_shared_reference_context = 0;
  float m_vr_hud_stable_reference_z = 0.0f;
  bool m_vr_hud_stable_reference_valid = false;
  int m_vr_hud_stable_reference_context = 0;
  float m_vr_hud_frame_anchor_candidate_z = 0.0f;
  bool m_vr_hud_frame_anchor_candidate_valid = false;
  int m_vr_hud_frame_anchor_candidate_context = 0;

  // First valid model-origin W latched for each Physical VR Depth Screen Pane override this frame.
  // Using one reference across its separate draw calls preserves multipart Z composition while
  // the shader's pane remap keeps the original neutral-view X/Y screen positions.
  std::unordered_map<u64, float> m_vr_pane_frame_reference_w;

  // SceneHUDDepth: the 3D view of this frame or of the one before (the game camera's draws), and
  // the frame count (OnEndFrame).
  struct VRSceneCamera
  {
    std::array<float, 4> projection{};
    // The projection's depth terms {p4, p5}, for the Scene handling.
    std::array<float, 2> depth{};
    std::array<float, 4> viewport{};  // centre x, y (scissor offset removed), wd, ht
    // The scale its draws had (an override can give a view its own: Rogue Leader's cockpit).
    float units_per_meter = 1.0f;
    u32 frame = 0;
    bool valid = false;
  };
  VRSceneCamera m_vr_scene_camera;
  u32 m_vr_frame_count = 0;
  // The scene camera a draw headed for the virtual screen is placed over (SceneHUDDepth on, a 3D
  // view in this frame or the one before).
  bool GetVRSceneView(std::array<float, 4>* projection, std::array<float, 4>* viewport,
                      float* units_per_meter) const;
  // The same camera whatever SceneHUDDepth, with its depth terms (the Scene handling).
  bool GetVRSceneCamera(std::array<float, 4>* projection, std::array<float, 2>* depth,
                        std::array<float, 4>* viewport, float* units_per_meter) const;
};
