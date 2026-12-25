// Copyright 2010 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VertexManagerBase.h"

#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <xxhash.h>

#include "Common/ChunkFile.h"
#include "Common/CommonTypes.h"
#include "Common/Contains.h"
#include "Common/EnumMap.h"
#include "Common/Logging/Log.h"
#include "Common/MathUtil.h"
#include "Common/ScopeGuard.h"
#include "Common/SmallVector.h"

#include "Core/Config/GraphicsSettings.h"
#include "Core/DolphinAnalytics.h"
#include "Core/HW/SystemTimers.h"
#include "Core/System.h"

#include "VideoCommon/AbstractGfx.h"
#include "VideoCommon/BPFunctions.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/BoundingBox.h"
#include "VideoCommon/DataReader.h"
#include "VideoCommon/DrawDepth.h"
#include "VideoCommon/ElementsGroupManager.h"
#include "VideoCommon/FramebufferManager.h"
#include "VideoCommon/FreeLookCamera.h"
#include "VideoCommon/GPUDeviceLost.h"
#include "VideoCommon/GeometryShaderManager.h"
#include "VideoCommon/GraphicsModSystem/Runtime/GraphicsModActionData.h"
#include "VideoCommon/GraphicsModSystem/Runtime/GraphicsModManager.h"
#include "VideoCommon/HideObjectEngine.h"
#include "VideoCommon/IndexGenerator.h"
#include "VideoCommon/MetroidElementClassifier.h"
#include "VideoCommon/NativeVertexFormat.h"
#include "VideoCommon/OpcodeDecoding.h"
#include "VideoCommon/PerfQueryBase.h"
#include "VideoCommon/PixelShaderGen.h"
#include "VideoCommon/PixelShaderManager.h"
#include "VideoCommon/ShaderHunter.h"
#include "VideoCommon/Statistics.h"
#include "VideoCommon/TextureCacheBase.h"
#include "VideoCommon/TextureElementManager.h"
#include "VideoCommon/VR/CameraAnchorSource.h"
#include "VideoCommon/VR/CopiedPasses.h"
#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VR/VRFrameRegion.h"
#include "VideoCommon/VertexLoaderManager.h"
#include "VideoCommon/VertexShaderManager.h"
#include "VideoCommon/VideoBackendBase.h"
#include "VideoCommon/VideoCommon.h"
#include "VideoCommon/VideoConfig.h"
#include "VideoCommon/XFMemory.h"
#include "VideoCommon/XFStateManager.h"

#include "Common/Hash.h"
#include "Core/ConfigManager.h"

#ifdef ENABLE_VR
#include "VideoCommon/VR/AgentCapture.h"
#include "VideoCommon/VR/DrawPick.h"
#include "VideoCommon/VR/FrameInterpolation.h"
#include "VideoCommon/VR/ScreenTexGen.h"
#include "VideoCommon/VR/SkyDetection.h"
#include "VideoCommon/VR/SkyHorizon.h"
#endif

std::unique_ptr<VertexManagerBase> g_vertex_manager;

using OpcodeDecoder::Primitive;

namespace
{
struct MetroidLayerBehavior
{
  bool skip = false;
  ShaderHunter::HandlingType handling = ShaderHunter::HandlingType::Skip;
};

struct MetroidHydraHudSettings
{
  bool enabled = false;
  bool perspective_hud = false;
  float scale = 1.0f;
  float width = 1.0f;
  float height = 1.0f;
  float up = 0.0f;
  float right = 0.0f;
};

ShaderHunter::RuntimeElementSignature BuildRuntimeElementSignature(const XFMemory& xf_memory,
                                                                   const BPMemory& bp_memory,
                                                                   u32 projection_load,
                                                                   int efb_copy)
{
  ShaderHunter::RuntimeElementSignature signature;
  signature.valid = true;
  signature.perspective = xf_memory.projection.type == ProjectionType::Perspective;
  signature.projection_load = static_cast<int>(projection_load);
  signature.efb_copy = efb_copy;

  const float* projection = xf_memory.projection.rawProjection.data();
  if (signature.perspective)
  {
    const float hfov = 2.0f * std::atan(1.0f / projection[0]) * 180.0f / 3.14159265f;
    const float vfov = 2.0f * std::atan(1.0f / projection[2]) * 180.0f / 3.14159265f;
    const float far_plane = projection[5] / projection[4];
    const float near_plane = far_plane * projection[4] / (projection[4] - 1.0f);
    signature.perspective_hfov_x100 = static_cast<int>(std::lround(hfov * 100.0f));
    signature.perspective_vfov_x100 = static_cast<int>(std::lround(vfov * 100.0f));
    signature.perspective_near_x1000 = static_cast<int>(std::lround(near_plane * 1000.0f));
    signature.perspective_far_x100 = static_cast<int>(std::lround(far_plane * 100.0f));
  }
  else
  {
    const float left = -(projection[1] + 1.0f) / projection[0];
    const float right = left + 2.0f / projection[0];
    const float bottom = -(projection[3] + 1.0f) / projection[2];
    const float top = bottom + 2.0f / projection[2];
    signature.ortho_left_x100 = static_cast<int>(std::lround(left * 100.0f));
    signature.ortho_right_x100 = static_cast<int>(std::lround(right * 100.0f));
    signature.ortho_top_x100 = static_cast<int>(std::lround(top * 100.0f));
    signature.ortho_bottom_x100 = static_cast<int>(std::lround(bottom * 100.0f));
    // The per-draw ortho layer counter is gone (it only ever advanced under the removed Auto
    // Layer Spread option). Kept at 0 so existing INIs with sig_use_layer=1/sig_layer=0 —
    // i.e. every signature captured with the default settings — keep matching.
    signature.ortho_layer = 0;
  }

  const auto& viewport = xf_memory.viewport;
  signature.viewport_x = static_cast<int>(std::lround(viewport.xOrig));
  signature.viewport_y = static_cast<int>(std::lround(viewport.yOrig));
  signature.viewport_width = static_cast<int>(std::lround(std::abs(viewport.wd)));
  signature.viewport_height = static_cast<int>(std::lround(std::abs(viewport.ht)));
  signature.scissor_left = bp_memory.scissorTL.x;
  signature.scissor_top = bp_memory.scissorTL.y;
  signature.scissor_right = bp_memory.scissorBR.x;
  signature.scissor_bottom = bp_memory.scissorBR.y;
  signature.alpha_test_hex = bp_memory.alpha_test.hex;
  signature.ztest = bp_memory.zmode.test_enable != 0;
  signature.zupdate = bp_memory.zmode.update_enable != 0;
  signature.zfunc = static_cast<int>(bp_memory.zmode.func.Value());
  signature.blend_color_update = bp_memory.blendmode.color_update != 0;
  signature.blend_alpha_update = bp_memory.blendmode.alpha_update != 0;
  return signature;
}

MetroidProjectionMetrics BuildMetroidProjectionMetrics(const XFMemory& xf_memory,
                                                       u32 projection_sequence)
{
  MetroidProjectionMetrics metrics;
  metrics.projection_sequence = projection_sequence;
  metrics.perspective = xf_memory.projection.type == ProjectionType::Perspective;

  const float* projection = xf_memory.projection.rawProjection.data();
  if (metrics.perspective)
  {
    metrics.hfov = 2.0f * std::atan(1.0f / projection[0]) * 180.0f / 3.14159265f;
    metrics.vfov = 2.0f * std::atan(1.0f / projection[2]) * 180.0f / 3.14159265f;
    metrics.zfar = projection[5] / projection[4];
    metrics.znear = metrics.zfar * projection[4] / (projection[4] - 1.0f);
  }
  else
  {
    metrics.left = -(projection[1] + 1.0f) / projection[0];
    metrics.right = metrics.left + 2.0f / projection[0];
    metrics.bottom = -(projection[3] + 1.0f) / projection[2];
    metrics.top = metrics.bottom + 2.0f / projection[2];
    metrics.zfar = projection[5] / projection[4];
    metrics.znear = (1.0f + projection[4] * metrics.zfar) / projection[4];
  }

  return metrics;
}

MetroidElementProfile GetMetroidProfileForGameID(std::string_view game_id)
{
  if (game_id.starts_with("R3I"))
    return MetroidElementProfile::Prime1Wii;
  if (game_id.starts_with("R32"))
    return MetroidElementProfile::Prime2Wii;

  return MetroidElementProfile::None;
}

MetroidElementClassifier& GetMetroidElementClassifier()
{
  static MetroidElementClassifier classifier;
  return classifier;
}

constexpr int METROID_HUD_CONTEXT_DEFAULT = 0;
constexpr int METROID_HUD_CONTEXT_COMBAT = 1;
constexpr int METROID_HUD_CONTEXT_MENU = 2;

bool IsMetroidPrime2Profile(MetroidElementProfile profile)
{
  return profile == MetroidElementProfile::Prime2GC || profile == MetroidElementProfile::Prime2Wii;
}

bool IsMetroidPrime1Profile(MetroidElementProfile profile)
{
  return profile == MetroidElementProfile::Prime1GC || profile == MetroidElementProfile::Prime1Wii;
}

// Hydra's rules number a frame's projection loads, not its draws, and classify each load once.
// Only Prime 2 GC is classified that way so far: the other profiles were tuned against a
// classification per draw (the Prime 1 3D HUD and its scanner mask) and need their own tests.
bool ClassifiesPerProjectionLoad(MetroidElementProfile profile)
{
  return profile == MetroidElementProfile::Prime2GC;
}

MetroidHydraHudSettings GetMetroidHydraHudSettings(MetroidElementProfile profile,
                                                   MetroidElementLayer layer,
                                                   std::string_view game_id)
{
  if (!IsMetroidPrime1Profile(profile))
    return {};

  if (!(game_id.starts_with("GM8") || game_id.starts_with("D93") || game_id.starts_with("R3I")))
    return {};

  switch (layer)
  {
  case MetroidElementLayer::HUD:
  case MetroidElementLayer::UnknownHUD:
  case MetroidElementLayer::MapOrHint:
  case MetroidElementLayer::Map:
    return {
        .enabled = true, .perspective_hud = true, .scale = 30.0f, .width = 0.79f, .height = 0.79f};

  case MetroidElementLayer::XRayHUD:
    // The classifier uses XRayHUD for the compact visor/reticle HUD projection in both X-Ray and
    // Thermal visor modes.  Those draws still contain 3D CMDL reticle pieces (beam/visor boxes),
    // so keep them on the Hydra perspective-HUD path instead of flattening them as a 2D overlay.
    return {
        .enabled = true, .perspective_hud = true, .scale = 30.0f, .width = 0.79f, .height = 0.79f};

  case MetroidElementLayer::DarkVisorHUD:
    return {
        .enabled = true, .perspective_hud = true, .scale = 5.0f, .width = 0.79f, .height = 0.79f};

  case MetroidElementLayer::VisorRadarHint:
    return {
        .enabled = true, .perspective_hud = true, .scale = 32.0f, .width = 0.79f, .height = 0.79f};

  case MetroidElementLayer::RadarDot:
    return {
        .enabled = true, .perspective_hud = true, .scale = 36.0f, .width = 0.79f, .height = 0.79f};

  case MetroidElementLayer::Visor:
    return {.enabled = true, .perspective_hud = true, .scale = 90.0f};

  case MetroidElementLayer::Helmet:
    return {
        .enabled = true, .perspective_hud = true, .scale = 100.0f, .width = 1.7f, .height = 1.7f};

  case MetroidElementLayer::ScanText:
    return {
        .enabled = true, .perspective_hud = true, .scale = 32.0f, .width = 0.8f, .height = 0.8f};

  case MetroidElementLayer::ScanHologram:
    return {
        .enabled = true, .perspective_hud = true, .scale = 40.0f, .width = 1.2f, .height = 1.2f};

  case MetroidElementLayer::ScanReticle:
    return {.enabled = true, .width = 1.0f, .height = 1.0f, .up = 0.14f, .right = 0.01f};

  default:
    return {};
  }
}

bool IsMetroidPerspectiveHudAnchorLayer(MetroidElementLayer layer)
{
  switch (layer)
  {
  case MetroidElementLayer::HUD:
  case MetroidElementLayer::UnknownHUD:
  case MetroidElementLayer::MapOrHint:
  case MetroidElementLayer::Map:
  case MetroidElementLayer::XRayHUD:
  case MetroidElementLayer::DarkVisorHUD:
  case MetroidElementLayer::Helmet:
    return true;

  default:
    return false;
  }
}

bool IsMetroidPrime1CombatContextLayer(MetroidElementLayer layer)
{
  switch (layer)
  {
  case MetroidElementLayer::Gun:
  case MetroidElementLayer::World:
  case MetroidElementLayer::Reticle:
  case MetroidElementLayer::WiiReticle:
  case MetroidElementLayer::XRayWorld:
  case MetroidElementLayer::ThermalGunAndDoor:
    return true;

  default:
    return false;
  }
}

bool IsMetroidPrime1MenuContextLayer(MetroidElementLayer layer)
{
  switch (layer)
  {
  case MetroidElementLayer::Map0:
  case MetroidElementLayer::Map1:
  case MetroidElementLayer::Map2:
  case MetroidElementLayer::Dialog:
  case MetroidElementLayer::MapMap:
  case MetroidElementLayer::MapLegend:
  case MetroidElementLayer::InventorySamus:
  case MetroidElementLayer::InventorySamusOutline:
  case MetroidElementLayer::MapNorth:
    return true;

  default:
    return false;
  }
}

bool IsMetroidPrime1CombatHudAnchorCandidate(MetroidElementLayer layer, float reference_view_z,
                                             int hud_context)
{
  // Normal combat visor draws its 3D HUD body as METROID_SCAN_TEXT instead of one of the
  // explicit HUD anchor layers. Use only the stable body-depth range as a combat-only fallback;
  // this excludes close reticle/minimap pieces (~-5.6), free-aim far draws (~-32), and menu/map
  // ScanText draws that should be anchored by their own UI context.
  return hud_context == METROID_HUD_CONTEXT_COMBAT && layer == MetroidElementLayer::ScanText &&
         std::isfinite(reference_view_z) && reference_view_z >= -22.0f &&
         reference_view_z <= -18.0f;
}

// Hydra's head-locked HUD values for a draw's Metroid layer, as an entry would give them.
std::optional<ShaderHunter::HeadLockedParams>
GetMetroidHudParams(MetroidElementProfile profile, MetroidElementLayer layer,
                    std::string_view game_id, int hud_context, float reference_view_z)
{
  const MetroidHydraHudSettings hydra = GetMetroidHydraHudSettings(profile, layer, game_id);
  if (!hydra.enabled)
    return std::nullopt;

  ShaderHunter::HeadLockedParams hud;
  hud.perspective = hydra.perspective_hud;
  hud.scale = hydra.scale;
  hud.width = hydra.width;
  hud.height = hydra.height;
  hud.right = hydra.right;
  hud.up = hydra.up;
  // Radar/minimap layers self-centre on their own origin depth.
  hud.self_center = MetroidElementLayerToININame(layer).find("RADAR") != std::string_view::npos;
  hud.anchor = hydra.perspective_hud &&
               (IsMetroidPerspectiveHudAnchorLayer(layer) ||
                IsMetroidPrime1CombatHudAnchorCandidate(layer, reference_view_z, hud_context));
  hud.context = hud_context;
  // Prime 1 combat HUD body anchors sit around -20 in normal combat and can move toward -27 for
  // visor-specific HUD projections. Grappling-hook arm/attachment draws are anchors too, but sit
  // around -32 and must not replace the shared combat HUD body depth.
  if (hud_context == METROID_HUD_CONTEXT_COMBAT)
  {
    hud.anchor_z_min = -28.5f;
    hud.anchor_z_max = -18.0f;
  }
  return hud;
}

bool IsMetroidPrime1ScannerPreviewMask(const ShaderHunter::RuntimeElementSignature& signature)
{
  return signature.valid && !signature.perspective && signature.ortho_left_x100 == -32000 &&
         signature.ortho_right_x100 == 32000 && signature.ortho_top_x100 == 22400 &&
         signature.ortho_bottom_x100 == -22400 && signature.ortho_layer == 0 &&
         signature.viewport_x == 662 && signature.viewport_y == 566 &&
         signature.viewport_width == 320 && signature.viewport_height == 224 &&
         signature.scissor_left == 342 && signature.scissor_top == 342 &&
         signature.scissor_right == 981 && signature.scissor_bottom == 789 &&
         signature.alpha_test_hex == 0x007f0000 && signature.ztest && signature.zupdate &&
         signature.zfunc == 3 && signature.blend_color_update && signature.blend_alpha_update;
}

MetroidLayerBehavior GetMetroidLayerBehavior(MetroidElementProfile profile,
                                             MetroidElementLayer layer)
{
  // Hydra's Prime 2 values: the scan visor's highlighter and darkening cover the view and its
  // reticle stays with the head; only the scan box is hidden.
  if (ClassifiesPerProjectionLoad(profile))
  {
    switch (layer)
    {
    case MetroidElementLayer::ScanDarken:
    case MetroidElementLayer::ScanHighlighter:
      return {.handling = ShaderHunter::HandlingType::Fullscreen};
    case MetroidElementLayer::ScanReticle:
      return {.handling = ShaderHunter::HandlingType::HeadLocked};
    default:
      break;
    }
  }

  switch (layer)
  {
  case MetroidElementLayer::EFBCopy:
  case MetroidElementLayer::BlackBars:
  case MetroidElementLayer::ScanVisor:
  case MetroidElementLayer::ScanDarken:
  case MetroidElementLayer::ScanHighlighter:
  case MetroidElementLayer::ScanBox:
  case MetroidElementLayer::ScanCircle:
  case MetroidElementLayer::ScanReticle:
    return {.skip = true};

  case MetroidElementLayer::Helmet:
  case MetroidElementLayer::HUD:
  case MetroidElementLayer::MorphballHUD:
  case MetroidElementLayer::XRayHUD:
  case MetroidElementLayer::DarkVisorHUD:
  case MetroidElementLayer::UnknownHUD:
  case MetroidElementLayer::VisorRadarHint:
  case MetroidElementLayer::RadarDot:
  case MetroidElementLayer::MorphballMapOrHint:
  case MetroidElementLayer::MapOrHint:
  case MetroidElementLayer::MorphballMap:
  case MetroidElementLayer::Map:
  case MetroidElementLayer::Map0:
  case MetroidElementLayer::Map1:
  case MetroidElementLayer::Map2:
  case MetroidElementLayer::Dialog:
  case MetroidElementLayer::MapMap:
  case MetroidElementLayer::MapLegend:
  case MetroidElementLayer::InventorySamus:
  case MetroidElementLayer::InventorySamusOutline:
  case MetroidElementLayer::MapNorth:
  case MetroidElementLayer::ScanText:
  case MetroidElementLayer::ScanHologram:
  case MetroidElementLayer::Visor:
  case MetroidElementLayer::VisorBootup:
  case MetroidElementLayer::UnknownVisor:
    return {.handling = ShaderHunter::HandlingType::HeadLocked};

  default:
    return {};
  }
}

// Row-major 3x3 helpers for the ControllerAnchor rotation path.
std::array<float, 9> Mul3x3(const std::array<float, 9>& a, const std::array<float, 9>& b)
{
  std::array<float, 9> m{};
  for (int r = 0; r < 3; ++r)
  {
    for (int c = 0; c < 3; ++c)
      m[r * 3 + c] = a[r * 3 + 0] * b[0 + c] + a[r * 3 + 1] * b[3 + c] + a[r * 3 + 2] * b[6 + c];
  }
  return m;
}

// Model-axis correction from the per-override Euler angles, applied in the controller's
// local frame: yaw about +Y, then pitch about +X, then roll about +Z. Models differ in
// which way they natively point (a blade along +Y, a barrel along -Z, ...); these dial
// the element onto the controller's aim direction.
std::array<float, 9> ControllerAnchorAxisCorrection(float yaw_deg, float pitch_deg, float roll_deg)
{
  constexpr float DEG_TO_RAD = 0.01745329252f;
  const float cy = std::cos(yaw_deg * DEG_TO_RAD), sy = std::sin(yaw_deg * DEG_TO_RAD);
  const float cx = std::cos(pitch_deg * DEG_TO_RAD), sx = std::sin(pitch_deg * DEG_TO_RAD);
  const float cz = std::cos(roll_deg * DEG_TO_RAD), sz = std::sin(roll_deg * DEG_TO_RAD);
  const std::array<float, 9> rot_y = {cy, 0.0f, sy, 0.0f, 1.0f, 0.0f, -sy, 0.0f, cy};
  const std::array<float, 9> rot_x = {1.0f, 0.0f, 0.0f, 0.0f, cx, -sx, 0.0f, sx, cx};
  const std::array<float, 9> rot_z = {cz, -sz, 0.0f, sz, cz, 0.0f, 0.0f, 0.0f, 1.0f};
  return Mul3x3(Mul3x3(rot_y, rot_x), rot_z);
}
}  // namespace

// GX primitive -> RenderState primitive, no primitive restart
constexpr Common::EnumMap<PrimitiveType, Primitive::GX_DRAW_POINTS> primitive_from_gx{
    PrimitiveType::Triangles,  // GX_DRAW_QUADS
    PrimitiveType::Triangles,  // GX_DRAW_QUADS_2
    PrimitiveType::Triangles,  // GX_DRAW_TRIANGLES
    PrimitiveType::Triangles,  // GX_DRAW_TRIANGLE_STRIP
    PrimitiveType::Triangles,  // GX_DRAW_TRIANGLE_FAN
    PrimitiveType::Lines,      // GX_DRAW_LINES
    PrimitiveType::Lines,      // GX_DRAW_LINE_STRIP
    PrimitiveType::Points,     // GX_DRAW_POINTS
};

// GX primitive -> RenderState primitive, using primitive restart
constexpr Common::EnumMap<PrimitiveType, Primitive::GX_DRAW_POINTS> primitive_from_gx_pr{
    PrimitiveType::TriangleStrip,  // GX_DRAW_QUADS
    PrimitiveType::TriangleStrip,  // GX_DRAW_QUADS_2
    PrimitiveType::TriangleStrip,  // GX_DRAW_TRIANGLES
    PrimitiveType::TriangleStrip,  // GX_DRAW_TRIANGLE_STRIP
    PrimitiveType::TriangleStrip,  // GX_DRAW_TRIANGLE_FAN
    PrimitiveType::Lines,          // GX_DRAW_LINES
    PrimitiveType::Lines,          // GX_DRAW_LINE_STRIP
    PrimitiveType::Points,         // GX_DRAW_POINTS
};

// Due to the BT.601 standard which the GameCube is based on being a compromise
// between PAL and NTSC, neither standard gets square pixels. They are each off
// by ~9% in opposite directions.
// Just in case any game decides to take this into account, we do both these
// tests with a large amount of slop.

static float CalculateProjectionViewportRatio(const Projection::Raw& projection,
                                              const Viewport& viewport)
{
  const float projection_ar = projection[2] / projection[0];
  const float viewport_ar = viewport.wd / viewport.ht;

  return std::abs(projection_ar / viewport_ar);
}

static bool IsAnamorphicProjection(const Projection::Raw& projection, const Viewport& viewport,
                                   const VideoConfig& config)
{
  // If ratio between our projection and viewport aspect ratios is similar to 16:9 / 4:3
  // we have an anamorphic projection. This value can be overridden by a GameINI.
  // Game cheats that change the aspect ratio to natively unsupported ones
  // won't be automatically recognized here.

  return std::abs(CalculateProjectionViewportRatio(projection, viewport) -
                  config.widescreen_heuristic_widescreen_ratio) <
         config.widescreen_heuristic_aspect_ratio_slop;
}

static bool IsNormalProjection(const Projection::Raw& projection, const Viewport& viewport,
                               const VideoConfig& config)
{
  return std::abs(CalculateProjectionViewportRatio(projection, viewport) -
                  config.widescreen_heuristic_standard_ratio) <
         config.widescreen_heuristic_aspect_ratio_slop;
}

VertexManagerBase::VertexManagerBase()
    : m_cpu_vertex_buffer(MAXVBUFFERSIZE), m_cpu_index_buffer(MAXIBUFFERSIZE)
{
}

VertexManagerBase::~VertexManagerBase() = default;

MetroidElementProfile VertexManagerBase::GetCachedMetroidProfile()
{
  if (!m_metroid_profile_resolved)
  {
    std::string game_id = SConfig::GetInstance().GetGameID();
    if (game_id.empty())
      return MetroidElementProfile::None;  // ID not available yet; resolve on a later draw.
    m_metroid_profile = GetMetroidProfileForGameID(game_id);
    m_metroid_game_id = std::move(game_id);
    m_metroid_profile_resolved = true;
  }
  return m_metroid_profile;
}

bool VertexManagerBase::Initialize()
{
  auto& video_events = GetVideoEvents();

  m_frame_end_event =
      video_events.after_frame_event.Register([this](Core::System&) { OnEndFrame(); });
  m_after_present_event = video_events.after_present_event.Register(
      [this](const PresentInfo& pi) { m_ticks_elapsed = pi.emulated_timestamp; });
  m_index_generator.Init();
  m_cpu_cull.Init();
  return true;
}

u32 VertexManagerBase::GetRemainingSize() const
{
  return static_cast<u32>(m_end_buffer_pointer - m_cur_buffer_pointer);
}

void VertexManagerBase::AddIndices(OpcodeDecoder::Primitive primitive, u32 num_vertices)
{
  m_index_generator.AddIndices(primitive, num_vertices);
}

void VertexManagerBase::UpdateVRCullPolicy()
{
  auto& hunter = ShaderHunter::GetInstance();
  auto& elements = ElementsGroupManager::GetInstance();
  auto& texmgr = TextureElementManager::GetInstance();

  // Hunting lists and previews show draws as the game issues them; ControllerAnchor elements
  // are drawn at the controller, so neither the cone nor the game's view describes them. With
  // the Controller Anchor setting off they stay where the game draws them.
  const bool hunting = hunter.IsEnabled() || elements.IsPopupOpen() || texmgr.IsHunterActive();
  const bool controller_anchors =
      g_ActiveConfig.vr_enable_controller_anchor &&
      (hunter.HasControllerAnchorOverrides() || elements.HasControllerAnchorOverrides() ||
       texmgr.HasControllerAnchorOverrides());
  m_vr_cull_allowed = g_ActiveConfig.stereo_mode == StereoMode::OpenXR &&
                      g_ActiveConfig.vr_head_cpu_cull && !hunting && !controller_anchors;
#ifdef ENABLE_VR
  // Frame interpolation draws each frame again from later head poses: what the cone of this
  // frame's pose removed would be missing from them.
  if (VR::FrameInterpolation::IsRecording())
    m_vr_cull_allowed = false;
#endif
  m_vr_cull_cone_only = !hunter.HasOverrides() && !elements.HasOverrides() &&
                        !texmgr.HasOverrides() &&
                        GetCachedMetroidProfile() == MetroidElementProfile::None;

  if (!m_vr_cull_allowed)
  {
    m_vr_cull_stats = {};
    return;
  }
  if (++m_vr_cull_stats.frames < 60)
    return;

  const auto& s = m_vr_cull_stats;
  const double frames = s.frames;
  INFO_LOG_FMT(VIDEO,
               "VR CPU cull: removed {:.0f} draw calls per frame (cone only: {:.0f} of {:.0f} "
               "batches culled, cone and game: {:.0f} of {:.0f}), misrouted cone-only {}",
               s.culled_draws / frames, s.culled[1] / frames, s.tested[1] / frames,
               s.culled[0] / frames, s.tested[0] / frames, s.misrouted);
  m_vr_cull_stats = {};
}

VertexManagerBase::CpuCullPlan VertexManagerBase::GetCpuCullPlan()
{
  if (g_ActiveConfig.stereo_mode != StereoMode::OpenXR)
    return g_ActiveConfig.bCPUCull ? CpuCullPlan::Stock : CpuCullPlan::None;

  // The stock cull tests the game's projection, which covers far less than the headset shows: it
  // would cut head-independent holes into the view. VR only tests against the head cone, which a
  // frame drawn for the flat panel (VR::IsVRNativeFrames) does not follow.
  if (!m_vr_cull_allowed || VR::IsVRNativeFrames())
    return CpuCullPlan::None;
  const auto* const cone =
      Core::System::GetInstance().GetGeometryShaderManager().GetVRCullProjection();
  if (!cone)
    return CpuCullPlan::None;
  m_vr_cull_projection = *cone;
  // The VR projection flips the view position's X and Y with the game projection's signs
  // (GeometryShaderManager: mirror mode, Red Steel 2's Y-down view space): so does the cone.
  if (xfmem.projection.type == ProjectionType::Perspective)
  {
    const float x_sign = xfmem.projection.rawProjection[0] < 0.0f ? -1.0f : 1.0f;
    const float y_sign = xfmem.projection.rawProjection[2] < 0.0f ? -1.0f : 1.0f;
    for (auto& row : m_vr_cull_projection)
    {
      row[0] *= x_sign;
      row[1] *= y_sign;
    }
    // An N64 game's view goes back to its camera first (N64FOV): the cone tests what the eyes see.
    const auto& raw = xfmem.projection.rawProjection;
    if (const auto n64 = VR::CalculateVRN64ViewRemap({raw[0], raw[1], raw[2], raw[3]},
                                                     g_ActiveConfig.vr_n64_fov))
    {
      for (auto& row : m_vr_cull_projection)
        row = VR::ApplyVRN64ViewRemapToRow(row, *n64);
    }
  }

  // Without overrides or a game profile, the only routes for a perspective draw of the main view
  // render it from the head. Anything else may be placed on the virtual screen or head-locked,
  // where the game's own projection decides what is visible.
  if (m_vr_cull_cone_only && xfmem.projection.type == ProjectionType::Perspective)
  {
    const VR::VRViewportClass viewport_class = VR::ClassifyVRViewport(
        xfmem.viewport, VR::GetVRScissor(), bpmem.scissorOffset.x << 1, bpmem.scissorOffset.y << 1);
    if (viewport_class == VR::VRViewportClass::MainScene ||
        viewport_class == VR::VRViewportClass::Letterboxed)
    {
      return CpuCullPlan::ConeOnly;
    }
  }
  return CpuCullPlan::ConeAndGame;
}

bool VertexManagerBase::AreAllVerticesCulled(VertexLoaderBase* loader,
                                             OpcodeDecoder::Primitive primitive, const u8* src,
                                             u32 count, CpuCullPlan plan)
{
  switch (plan)
  {
  case CpuCullPlan::None:
    return false;
  case CpuCullPlan::Stock:
    return m_cpu_cull.AreAllVerticesCulled(loader, primitive, src, count);
  case CpuCullPlan::ConeOnly:
  case CpuCullPlan::ConeAndGame:
    break;
  }

  const bool cone_only = plan == CpuCullPlan::ConeOnly;
  ++m_vr_cull_stats.tested[cone_only];
  if (cone_only)
    m_vr_cone_only_pending = true;

  // Outside the head cone. Frustum planes only: the cone's apex is not an eye, so it cannot
  // decide which faces point away from the viewer.
  bool culled = m_cpu_cull.AreAllVerticesCulled(loader, primitive, src, count,
                                                m_vr_cull_projection.data(), true);
  // ...and, unless the draw is known to be rendered from the head, outside the game's own view.
  if (culled && !cone_only)
    culled = m_cpu_cull.AreAllVerticesCulled(loader, primitive, src, count);

  if (culled)
  {
    ++m_vr_cull_stats.culled[cone_only];
    m_vr_culled_pending = true;
  }
  return culled;
}

DataReader VertexManagerBase::PrepareForAdditionalData(OpcodeDecoder::Primitive primitive,
                                                       u32 count, u32 stride, bool cullall)
{
  // Flush all EFB pokes. Since the buffer is shared, we can't draw pokes+primitives concurrently.
  g_framebuffer_manager->FlushEFBPokes();

  // The SSE vertex loader can write up to 4 bytes past the end
  u32 const needed_vertex_bytes = count * stride + 4;

  // We can't merge different kinds of primitives, so we have to flush here
  PrimitiveType new_primitive_type = g_backend_info.bSupportsPrimitiveRestart ?
                                         primitive_from_gx_pr[primitive] :
                                         primitive_from_gx[primitive];
  if (m_current_primitive_type != new_primitive_type) [[unlikely]]
  {
    Flush();

    // Have to update the rasterization state for point/line cull modes.
    m_current_primitive_type = new_primitive_type;
    SetRasterizationStateChanged();
  }

  u32 remaining_indices = GetRemainingIndices(primitive);
  u32 remaining_index_generator_indices = m_index_generator.GetRemainingIndices(primitive);

  // Check for size in buffer, if the buffer gets full, call Flush()
  if (!m_is_flushed && (count > remaining_index_generator_indices || count > remaining_indices ||
                        needed_vertex_bytes > GetRemainingSize())) [[unlikely]]
  {
    Flush();
  }

  m_cull_all = cullall;

  // need to alloc new buffer
  if (m_is_flushed) [[unlikely]]
  {
    if (cullall)
    {
      // This buffer isn't getting sent to the GPU. Just allocate it on the cpu.
      m_cur_buffer_pointer = m_base_buffer_pointer = m_cpu_vertex_buffer.data();
      m_end_buffer_pointer = m_base_buffer_pointer + m_cpu_vertex_buffer.size();
      m_index_generator.Start(m_cpu_index_buffer.data());
    }
    else
    {
      ResetBuffer(stride);
    }

    remaining_index_generator_indices = m_index_generator.GetRemainingIndices(primitive);
    remaining_indices = GetRemainingIndices(primitive);
    m_is_flushed = false;
  }

  // Now that we've reset the buffer, there should be enough space. It's possible that we still
  // won't have enough space in a few rare cases, such as vertex shader line/point expansion with a
  // ton of lines in one draw command, in which case we will either need to add support for
  // splitting a single draw command into multiple draws or using bigger indices.
  ASSERT_MSG(VIDEO, count <= remaining_index_generator_indices,
             "VertexManager: Too few remaining index values ({} > {}). "
             "32-bit indices or primitive breaking needed.",
             count, remaining_index_generator_indices);
  ASSERT_MSG(VIDEO, count <= remaining_indices,
             "VertexManager: Buffer not large enough for all indices! ({} > {}) "
             "Increase MAXIBUFFERSIZE or we need primitive breaking after all.",
             count, remaining_indices);
  ASSERT_MSG(VIDEO, needed_vertex_bytes <= GetRemainingSize(),
             "VertexManager: Buffer not large enough for all vertices! ({} > {}) "
             "Increase MAXVBUFFERSIZE or we need primitive breaking after all.",
             needed_vertex_bytes, GetRemainingSize());

  return DataReader(m_cur_buffer_pointer, m_end_buffer_pointer);
}

DataReader VertexManagerBase::DisableCullAll(u32 stride)
{
  if (m_cull_all)
  {
    m_cull_all = false;
    ResetBuffer(stride);
  }
  return DataReader(m_cur_buffer_pointer, m_end_buffer_pointer);
}

void VertexManagerBase::FlushData(u32 count, u32 stride)
{
  m_cur_buffer_pointer += count * stride;
}

u32 VertexManagerBase::GetRemainingIndices(OpcodeDecoder::Primitive primitive) const
{
  const u32 index_len = MAXIBUFFERSIZE - m_index_generator.GetIndexLen();

  if (primitive >= Primitive::GX_DRAW_LINES)
  {
    if (g_Config.UseVSForLinePointExpand())
    {
      if (g_backend_info.bSupportsPrimitiveRestart)
      {
        switch (primitive)
        {
        case Primitive::GX_DRAW_LINES:
          return index_len / 5 * 2;
        case Primitive::GX_DRAW_LINE_STRIP:
          return index_len / 5 + 1;
        case Primitive::GX_DRAW_POINTS:
          return index_len / 5;
        default:
          return 0;
        }
      }
      else
      {
        switch (primitive)
        {
        case Primitive::GX_DRAW_LINES:
          return index_len / 6 * 2;
        case Primitive::GX_DRAW_LINE_STRIP:
          return index_len / 6 + 1;
        case Primitive::GX_DRAW_POINTS:
          return index_len / 6;
        default:
          return 0;
        }
      }
    }
    else
    {
      switch (primitive)
      {
      case Primitive::GX_DRAW_LINES:
        return index_len;
      case Primitive::GX_DRAW_LINE_STRIP:
        return index_len / 2 + 1;
      case Primitive::GX_DRAW_POINTS:
        return index_len;
      default:
        return 0;
      }
    }
  }
  else if (g_backend_info.bSupportsPrimitiveRestart)
  {
    switch (primitive)
    {
    case Primitive::GX_DRAW_QUADS:
    case Primitive::GX_DRAW_QUADS_2:
      return index_len / 5 * 4;
    case Primitive::GX_DRAW_TRIANGLES:
      return index_len / 4 * 3;
    case Primitive::GX_DRAW_TRIANGLE_STRIP:
      return index_len / 1 - 1;
    case Primitive::GX_DRAW_TRIANGLE_FAN:
      return index_len / 6 * 4 + 1;
    default:
      return 0;
    }
  }
  else
  {
    switch (primitive)
    {
    case Primitive::GX_DRAW_QUADS:
    case Primitive::GX_DRAW_QUADS_2:
      return index_len / 6 * 4;
    case Primitive::GX_DRAW_TRIANGLES:
      return index_len;
    case Primitive::GX_DRAW_TRIANGLE_STRIP:
      return index_len / 3 + 2;
    case Primitive::GX_DRAW_TRIANGLE_FAN:
      return index_len / 3 + 2;
    default:
      return 0;
    }
  }
}

auto VertexManagerBase::ResetFlushAspectRatioCount() -> FlushStatistics
{
  const auto result = m_flush_statistics;
  m_flush_statistics = {};
  return result;
}

void VertexManagerBase::ResetBuffer(u32 vertex_stride)
{
  m_base_buffer_pointer = m_cpu_vertex_buffer.data();
  m_cur_buffer_pointer = m_cpu_vertex_buffer.data();
  m_end_buffer_pointer = m_base_buffer_pointer + m_cpu_vertex_buffer.size();
  m_index_generator.Start(m_cpu_index_buffer.data());
}

void VertexManagerBase::CommitBuffer(u32 num_vertices, u32 vertex_stride, u32 num_indices,
                                     u32* out_base_vertex, u32* out_base_index)
{
  *out_base_vertex = 0;
  *out_base_index = 0;
}

void VertexManagerBase::DrawCurrentBatch(u32 base_index, u32 num_indices, u32 base_vertex)
{
  // If bounding box is enabled, we need to flush any changes first, then invalidate what we have.
  if (g_bounding_box->IsEnabled() && g_ActiveConfig.bBBoxEnable && g_backend_info.bSupportsBBox)
  {
    g_bounding_box->Flush();
  }

  g_gfx->DrawIndexed(base_index, num_indices, base_vertex);
}

void VertexManagerBase::UploadUniforms()
{
}

void VertexManagerBase::AddInterpolationSource(const VertexLoaderBase* loader, const u8* src,
                                               u32 count)
{
  InterpolationSource& s = m_interpolation_source;
  if (s.vertices == 0)
  {
    s.continued_geometry = m_interpolation_last.geometry;
    s.continued_topology = m_interpolation_last.topology;
  }
  const auto chain = [](u64 hash, u64 part) {
    return XXH3_64bits_withSeed(&part, sizeof(part), hash);
  };
  const u32 vertex_size = loader->m_vertex_size;
  // The vertex format, the arrays indexed attributes read, then the vertices' bytes.
  u64 seed = reinterpret_cast<uintptr_t>(loader) * 0x9E3779B97F4A7C15ull;
  seed =
      XXH3_64bits_withSeed(&g_main_cp_state.array_bases, sizeof(g_main_cp_state.array_bases), seed);
  const u64 bytes = XXH3_64bits_withSeed(src, static_cast<size_t>(count) * vertex_size, seed);
  s.geometry = chain(s.geometry, bytes);
  s.continued_geometry = chain(s.continued_geometry, bytes);
  // A matrix index is the first byte of each vertex (PNMTXIDX): the row of its matrix.
  if (loader->m_native_components & VB_HAS_POSMTXIDX)
  {
    u64 topology = 0xCBF29CE484222325ull;
    for (u32 i = 0; i < count; ++i)
    {
      const u8 row = src[static_cast<size_t>(i) * vertex_size] & 0x3f;
      s.rows_mask |= u64{1} << row;
      topology = (topology ^ row) * 0x100000001B3ull;
    }
    s.topology = chain(s.topology, topology);
    s.continued_topology = chain(s.continued_topology, topology);
  }
  s.vertices += count;
}

void VertexManagerBase::OnRetainedFramesLost()
{
  ClearRetainedFrames();
#ifdef ENABLE_VR
  VR::FrameInterpolation::OnRetentionLost();
#endif
}

void VertexManagerBase::InvalidateConstants()
{
  auto& system = Core::System::GetInstance();
  auto& vertex_shader_manager = system.GetVertexShaderManager();
  auto& geometry_shader_manager = system.GetGeometryShaderManager();
  auto& pixel_shader_manager = system.GetPixelShaderManager();
  vertex_shader_manager.dirty = true;
  geometry_shader_manager.dirty = true;
  pixel_shader_manager.dirty = true;
}

void VertexManagerBase::UploadUtilityUniforms(const void* uniforms, u32 uniforms_size)
{
}

void VertexManagerBase::UploadUtilityVertices(const void* vertices, u32 vertex_stride,
                                              u32 num_vertices, const u16* indices, u32 num_indices,
                                              u32* out_base_vertex, u32* out_base_index)
{
  // The GX vertex list should be flushed before any utility draws occur.
  ASSERT(m_is_flushed);

  // Copy into the buffers usually used for GX drawing.
  ResetBuffer(std::max(vertex_stride, 1u));
  if (vertices)
  {
    const u32 copy_size = vertex_stride * num_vertices;
    ASSERT((m_cur_buffer_pointer + copy_size) <= m_end_buffer_pointer);
    std::memcpy(m_cur_buffer_pointer, vertices, copy_size);
    m_cur_buffer_pointer += copy_size;
  }
  if (indices)
    m_index_generator.AddExternalIndices(indices, num_indices, num_vertices);

  CommitBuffer(num_vertices, vertex_stride, num_indices, out_base_vertex, out_base_index);
}

u32 VertexManagerBase::GetTexelBufferElementSize(TexelBufferFormat buffer_format)
{
  // R8 - 1, R16 - 2, RGBA8 - 4, R32G32 - 8
  return 1u << static_cast<u32>(buffer_format);
}

bool VertexManagerBase::UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format,
                                          u32* out_offset)
{
  return false;
}

bool VertexManagerBase::UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format,
                                          u32* out_offset, const void* palette_data,
                                          u32 palette_size, TexelBufferFormat palette_format,
                                          u32* palette_offset)
{
  return false;
}

#ifdef ENABLE_VR
// Sky as Passthrough: the key of the draw being flushed for its learned verdict
// (VR::SkyDetection::SkyVerdictCache), how it is drawn: its shaders (the CRCs the overrides use,
// cached until the UIDs change), its first texture's address and its index count.
u64 VertexManagerBase::VRSkyDrawKey(u32 index_count, BitSet32 used_textures)
{
  const auto uid_crc = [](CachedShaderIds& ids, const u8* data, size_t size) {
    if (!ids.crc)
      ids.crc = Common::ComputeCRC32(data, static_cast<u32>(size));
    return *ids.crc;
  };
  constexpr u64 FNV_PRIME = 0x100000001B3ull;
  const auto& vs = m_current_pipeline_config.vs_uid;
  const auto& ps = m_current_pipeline_config.ps_uid;
  u64 key = 0xCBF29CE484222325ull;
  key = (key ^ uid_crc(m_vs_override_ids, vs.GetUidDataRaw(), vs.GetUidDataSize())) * FNV_PRIME;
  key = (key ^ uid_crc(m_ps_override_ids, ps.GetUidDataRaw(), ps.GetUidDataSize())) * FNV_PRIME;
  for (const u32 i : used_textures)
  {
    key = (key ^ bpmem.tex.GetUnit(i).texImage3.image_base) * FNV_PRIME;
    break;
  }
  return (key ^ index_count) * FNV_PRIME;
}
#endif

BitSet32 VertexManagerBase::UsedTextures() const
{
  BitSet32 usedtextures;
  for (u32 i = 0; i < bpmem.genMode.numtevstages + 1u; ++i)
    if (bpmem.tevorders[i / 2].getEnable(i & 1))
      usedtextures[bpmem.tevorders[i / 2].getTexMap(i & 1)] = true;

  if (bpmem.genMode.numindstages > 0)
    for (unsigned int i = 0; i < bpmem.genMode.numtevstages + 1u; ++i)
      if (bpmem.tevind[i].IsActive() && bpmem.tevind[i].bt < bpmem.genMode.numindstages)
        usedtextures[bpmem.tevindref.getTexMap(bpmem.tevind[i].bt)] = true;

  return usedtextures;
}

#ifdef ENABLE_VR
// Agent server draw capture (VR::AgentCapture): the draw's state as the agent lists it. The
// projection values are those the "Debug Log Draws" VR_DRAW lines print.
static VR::AgentCapture::DrawRecord* BeginAgentDrawRecord(u32 index, u32 sequence, u64 vs_hash,
                                                          u64 ps_hash, u64 gs_hash, u64 vs_family,
                                                          u64 ps_family, u64 gs_family,
                                                          const std::array<u64, 8>& textures,
                                                          u32 index_count, PrimitiveType primitive)
{
  VR::AgentCapture::DrawRecord* record = VR::AgentCapture::BeginRecord();
  if (!record)
    return nullptr;

  record->index = index;
  record->sequence = sequence;
  const float* p = xfmem.projection.rawProjection.data();
  record->perspective = xfmem.projection.type == ProjectionType::Perspective;
  record->freelook_moved = record->perspective && g_freelook_camera.IsActive() &&
                           (g_freelook_camera.GetView().data != Common::Matrix44::Identity().data ||
                            !(g_freelook_camera.GetFieldOfViewMultiplier() == Common::Vec2{1, 1}));
  if (record->perspective)
  {
    // Same expressions as BuildRuntimeElementSignature, so the agent can derive an Elements
    // override signature that matches bit for bit.
    const float far_z = p[5] / p[4];
    record->projection = {2.0f * std::atan(1.0f / p[0]) * 180.0f / 3.14159265f,
                          2.0f * std::atan(1.0f / p[2]) * 180.0f / 3.14159265f,
                          far_z * p[4] / (p[4] - 1.0f),
                          far_z,
                          0.0f,
                          0.0f};
  }
  else
  {
    const float left = -(p[1] + 1.0f) / p[0];
    const float bottom = -(p[3] + 1.0f) / p[2];
    const float far_z = p[5] / p[4];
    record->projection = {left,   left + 2.0f / p[0],        bottom + 2.0f / p[2],
                          bottom, (1 + p[4] * far_z) / p[4], far_z};
  }
  record->viewport_x = xfmem.viewport.xOrig;
  record->viewport_y = xfmem.viewport.yOrig;
  record->viewport_wd = xfmem.viewport.wd;
  record->viewport_ht = xfmem.viewport.ht;
  record->viewport_far_z = xfmem.viewport.farZ;
  record->viewport_z_range = xfmem.viewport.zRange;
  record->scissor_left = bpmem.scissorTL.x;
  record->scissor_top = bpmem.scissorTL.y;
  record->scissor_right = bpmem.scissorBR.x;
  record->scissor_bottom = bpmem.scissorBR.y;
  record->viewport_class = static_cast<u8>(VR::ClassifyVRViewport(
      xfmem.viewport, VR::GetVRScissor(), bpmem.scissorOffset.x << 1, bpmem.scissorOffset.y << 1));
  record->virtual_screen = g_ActiveConfig.vr_virtual_screen;
  record->panes_on_screen = g_ActiveConfig.vr_panes_on_screen;
  record->detect_render_targets = g_ActiveConfig.vr_detect_render_targets;
  record->frame_region_valid = VR::GetVRFrameRegion().valid;
  record->primitive = static_cast<u8>(primitive);
  record->vs = vs_hash;
  record->ps = ps_hash;
  record->gs = gs_hash;
  record->vs_family = vs_family;
  record->ps_family = ps_family;
  record->gs_family = gs_family;
  record->textures = textures;
  record->index_count = index_count;
  record->color_update = bpmem.blendmode.color_update != 0;
  record->alpha_update = bpmem.blendmode.alpha_update != 0;
  record->ztest = bpmem.zmode.test_enable != 0;
  record->zupdate = bpmem.zmode.update_enable != 0;
  record->zfunc = static_cast<u8>(bpmem.zmode.func.Value());
  record->ztex_op = static_cast<u8>(bpmem.ztex2.op.Value());
  record->blend = bpmem.blendmode.blend_enable || bpmem.blendmode.subtract;
  record->blend_src = static_cast<u8>(bpmem.blendmode.src_factor.Value());
  record->blend_dst = static_cast<u8>(bpmem.blendmode.dst_factor.Value());
  record->blend_subtract = bpmem.blendmode.subtract != 0;
  record->cull_mode = static_cast<u8>(bpmem.genMode.cull_mode.Value());
  record->logic_op = !record->blend && bpmem.blendmode.logic_op_enable;
  record->logic_mode = static_cast<u8>(bpmem.blendmode.logic_mode.Value());
  record->alpha_test = bpmem.alpha_test.hex;
  return record;
}

// Sky as Passthrough is on and passthrough shows: the skybox detection runs for it too.
static bool VRPassthroughSky()
{
  return g_ActiveConfig.vr_passthrough_sky && g_ActiveConfig.VRPassthroughEnabled();
}

static void FinishAgentDrawRecord(VR::AgentCapture::DrawRecord* record, bool agent_preview_skip,
                                  bool background_fill_skip, bool hunter_skip, bool elements_skip,
                                  bool anchor_bone_skip, bool texmgr_skip, bool pink,
                                  const GeometryShaderManager& geometry_shader_manager,
                                  const DrawDepthSource& draw_depth, bool sky, bool sky_in_level,
                                  const VR::SkyDetection::UpAxisEstimator& sky_up_axis)
{
  using VR::AgentCapture::SkipReason;
  record->skip = agent_preview_skip   ? SkipReason::AgentPreview :
                 background_fill_skip ? SkipReason::BackgroundFill :
                 hunter_skip          ? SkipReason::Shader :
                 elements_skip        ? SkipReason::Elements :
                 anchor_bone_skip     ? SkipReason::AnchorBone :
                 texmgr_skip          ? SkipReason::Texture :
                                        SkipReason::None;
  record->pink = pink;
  record->stereo = g_ActiveConfig.stereo_mode == StereoMode::OpenXR;
  record->stereo_override = geometry_shader_manager.vr_stereo_override;
  record->element_depth = geometry_shader_manager.vr_element_depth_override;
  record->units_per_meter = geometry_shader_manager.vr_units_per_meter_override;
  record->scale_units_per_meter = record->units_per_meter > 0.0f ? record->units_per_meter :
                                  VR::g_openxr ? VR::g_openxr->GetEffectiveUnitsPerMeter() :
                                                 -1.0f;
  // A capture is an explicit agent request: reading every captured draw's vertices back is fine.
  // The view-space bounds come first: Get() then derives the depth range from them.
  const DrawViewBounds& bounds = draw_depth.GetViewBounds();
  if (bounds.valid)
  {
    record->view_min = bounds.min;
    record->view_max = bounds.max;
    record->view_centroid = bounds.centroid;
    const VR::AgentCapture::ScreenBox box = VR::AgentCapture::ProjectViewPointsToFrame(
        bounds.points, xfmem.projection.rawProjection, record->perspective, xfmem.viewport.xOrig,
        xfmem.viewport.yOrig, xfmem.viewport.wd, xfmem.viewport.ht, bpmem.scissorOffset.x << 1,
        bpmem.scissorOffset.y << 1, VR::AgentCapture::GetDisplayedFrameRegion());
    if (box.valid)
    {
      record->screen_left = box.left;
      record->screen_top = box.top;
      record->screen_right = box.right;
      record->screen_bottom = box.bottom;
      record->screen_partial = box.partial;
    }
  }
  const DrawDepthRange& depth = draw_depth.Get();
  if (depth.valid)
  {
    record->depth_min = depth.min;
    record->depth_max = depth.max;
    record->depth_sampled = depth.sampled;
  }
  const auto& pnm = Core::System::GetInstance().GetVertexShaderManager().constants.posnormalmatrix;
  record->detect_skybox = g_ActiveConfig.vr_detect_skybox || VRPassthroughSky();
  record->sky = sky;
  record->sky_in_level = sky_in_level;
  record->skybox = geometry_shader_manager.vr_skybox_draw;
  record->sky_passthrough = (sky || sky_in_level || record->sky_dressing) && VRPassthroughSky();
  record->sky_up_axis = static_cast<s8>(sky_up_axis.Axis());
  record->sky_up_flipped = sky_up_axis.Flipped();
  record->sky_whole = g_ActiveConfig.vr_passthrough_whole_sky;
  record->shared_translation = {pnm[0][3], pnm[1][3], pnm[2][3]};
  record->shared_diagonal = {pnm[0][0], pnm[1][1], pnm[2][2]};
  record->per_vertex_matrix = draw_depth.HasPerVertexMatrix();
  if (const float* matrix = draw_depth.FirstVertexMatrix())
  {
    if (record->per_vertex_matrix)
      record->vertex_translation = {matrix[3], matrix[7], matrix[11]};
    const SkyboxOffset offset = GetSkyboxOffset(matrix);
    record->sky_offset_horizontal = offset.horizontal;
    record->sky_offset_vertical = offset.vertical;
  }
  if (record->perspective)
  {
    const DrawDistanceRange& distance = draw_depth.GetDistance();
    if (distance.valid)
      record->min_distance = distance.min;
  }
}

// The skybox detection's verdict for the draw being flushed (IsSkyboxDraw), for Detect Skybox and
// Sky as Passthrough. The vertices are read only for the few draws whose matrix passes
// IsSkyboxCandidate.
static bool DetectVRSkybox(const DrawDepthSource& draw_depth, bool after_sky)
{
  if (!(g_ActiveConfig.vr_detect_skybox || VRPassthroughSky()) ||
      g_ActiveConfig.stereo_mode != StereoMode::OpenXR ||
      xfmem.projection.type != ProjectionType::Perspective)
  {
    return false;
  }
  const float* matrix = draw_depth.FirstVertexMatrix();
  if (matrix == nullptr)
    return false;
  // The near plane, as BeginAgentDrawRecord derives it.
  const float* p = xfmem.projection.rawProjection.data();
  const float near_z = std::fabs(p[5] / (p[4] - 1.0f));
  const float max_offset = g_ActiveConfig.vr_skybox_max_offset;
  if (!IsSkyboxCandidate(matrix, near_z, max_offset))
    return false;
  const DrawDistanceRange& distance = draw_depth.GetDistance();
  return distance.valid && IsSkyboxDraw(matrix, distance.min, near_z, after_sky, max_offset);
}

// Sky as Passthrough: a sky in the level, around the camera and far from it
// (VR::SkyDetection::IsSkyEnclosure) or centred on it (IsCentredSky). Its vertices are read: only
// for the few draws a frame the verdict cache asks for.
static bool DetectVRSkyInLevel(const DrawDepthSource& draw_depth, float near_z, float far_z,
                               float scene_far_z)
{
  const DrawViewBounds& bounds = draw_depth.GetViewBounds();
  if (!bounds.valid)
    return false;
  const float closest = VR::SkyDetection::ClosestDistance(bounds.points);
  if (VR::SkyDetection::IsSkyEnclosure(bounds.min, bounds.max, closest, near_z, far_z, scene_far_z))
  {
    return true;
  }
  const float* matrix = draw_depth.FirstVertexMatrix();
  return matrix != nullptr &&
         VR::SkyDetection::IsCentredSky(matrix, bounds.min, bounds.max, closest, near_z,
                                        g_ActiveConfig.vr_sky_max_relative_offset);
}

// Sky as Passthrough: a draw drawn with the sky, after it and before the level (a cloud card, the
// sun), as far from the camera as a sky in the level (VR::SkyDetection::IsSkyFar) but not around
// it. Twilight Princess draws a cloud card a quarter of its far plane away right after its sky.
static bool DetectVRSkyDressing(const DrawDepthSource& draw_depth, float near_z, float far_z,
                                float scene_far_z)
{
  const DrawViewBounds& bounds = draw_depth.GetViewBounds();
  if (!bounds.valid)
    return false;
  const float closest = VR::SkyDetection::ClosestDistance(bounds.points);
  return VR::SkyDetection::IsSkyFar(closest, near_z, far_z, scene_far_z);
}

// Whether the draw being flushed is rendered in the 3D world around the player, as
// GeometryShaderManager routes it: no override route (screen, screen pane, head-locked,
// fullscreen), not a small 3D pane on the virtual screen, not a render target. Only such a sky is
// a skybox: Sonic Adventure DX's character select draws its sky picture far away at the camera,
// on a screen pane, and it opened a camera window in the menu.
static bool IsVRWorldRoute(const GeometryShaderManager& geometry_shader_manager)
{
  if (!std::isnan(geometry_shader_manager.vr_stereo_override))
    return false;
  if (!g_ActiveConfig.vr_panes_on_screen && !g_ActiveConfig.vr_detect_render_targets)
    return true;
  const VR::VRViewportClass viewport_class = VR::ClassifyVRViewport(
      xfmem.viewport, VR::GetVRScissor(), bpmem.scissorOffset.x << 1, bpmem.scissorOffset.y << 1);
  if (g_ActiveConfig.vr_panes_on_screen && g_ActiveConfig.vr_virtual_screen &&
      VR::GetVRFrameRegion().valid && viewport_class == VR::VRViewportClass::HudElement)
  {
    return false;
  }
  return !(g_ActiveConfig.vr_detect_render_targets &&
           (viewport_class == VR::VRViewportClass::RenderToTexture ||
            viewport_class == VR::VRViewportClass::Offscreen));
}

// The NDC box {left, right, bottom, top} of the orthographic draw being flushed, from its vertices
// (a few for such a draw).
static std::optional<std::array<float, 4>> GetOrthoNdcBox(const DrawDepthSource& draw_depth)
{
  const DrawViewBounds& bounds = draw_depth.GetViewBounds();
  if (!bounds.valid)
    return std::nullopt;
  const float* p = xfmem.projection.rawProjection.data();
  const float x0 = p[0] * bounds.min[0] + p[1];
  const float x1 = p[0] * bounds.max[0] + p[1];
  const float y0 = p[2] * bounds.min[1] + p[3];
  const float y1 = p[2] * bounds.max[1] + p[3];
  return std::array<float, 4>{std::min(x0, x1), std::max(x0, x1), std::min(y0, y1),
                              std::max(y0, y1)};
}

// Whether the orthographic draw being flushed covers the whole displayed frame (VR::CoversVRFrame).
static bool CoversVRFrameOrtho(const DrawDepthSource& draw_depth)
{
  const VR::VRFrameRegion frame = VR::GetVRFrameRegion();
  if (!frame.valid)
    return false;
  const std::optional<std::array<float, 4>> box = GetOrthoNdcBox(draw_depth);
  return box && VR::CoversVRFrame(*box, xfmem.viewport, bpmem.scissorTL.x, bpmem.scissorTL.y,
                                  bpmem.scissorBR.x, bpmem.scissorBR.y, bpmem.scissorOffset.x << 1,
                                  bpmem.scissorOffset.y << 1, frame);
}

// Whether the orthographic draw being flushed covers exactly the EFB rectangle `rect`
// (VR::CoversEfbRect).
static bool CoversEfbRectOrtho(const DrawDepthSource& draw_depth,
                               const MathUtil::Rectangle<int>& rect)
{
  const std::optional<std::array<float, 4>> box = GetOrthoNdcBox(draw_depth);
  return box && VR::CoversEfbRect(*box, xfmem.viewport, bpmem.scissorTL.x, bpmem.scissorTL.y,
                                  bpmem.scissorBR.x, bpmem.scissorBR.y, bpmem.scissorOffset.x << 1,
                                  bpmem.scissorOffset.y << 1, rect);
}

// Whether the perspective quad being flushed faces the camera, at one depth, and covers the whole
// displayed frame: a screen effect drawn in 3D (Wii Sports Resort blends a blurred copy of its
// frame on a quad 1300 units in front of the camera).
static bool CoversVRFramePerspectivePane(const DrawDepthSource& draw_depth)
{
  const VR::VRFrameRegion frame = VR::GetVRFrameRegion();
  if (!frame.valid)
    return false;
  const DrawViewBounds& bounds = draw_depth.GetViewBounds();
  if (!bounds.valid)
    return false;
  const float z = bounds.max[2];
  if (!(z < 0.0f) || bounds.max[2] - bounds.min[2] > -z * 0.001f)
    return false;
  const float* p = xfmem.projection.rawProjection.data();
  const float x0 = (p[0] * bounds.min[0] + p[1] * z) / -z;
  const float x1 = (p[0] * bounds.max[0] + p[1] * z) / -z;
  const float y0 = (p[2] * bounds.min[1] + p[3] * z) / -z;
  const float y1 = (p[2] * bounds.max[1] + p[3] * z) / -z;
  return VR::CoversVRFrame({std::min(x0, x1), std::max(x0, x1), std::min(y0, y1), std::max(y0, y1)},
                           xfmem.viewport, bpmem.scissorTL.x, bpmem.scissorTL.y, bpmem.scissorBR.x,
                           bpmem.scissorBR.y, bpmem.scissorOffset.x << 1,
                           bpmem.scissorOffset.y << 1, frame);
}

// Whether one of the texture maps in the mask holds a layered EFB copy: each eye's layer is what
// that eye saw.
static bool BindsStereoEFBCopy(u32 texmap_mask)
{
  for (u32 map = 0; map < 8; ++map)
  {
    if ((texmap_mask & (1u << map)) == 0)
      continue;
    const RcTcacheEntry entry = g_texture_cache->GetBoundEntry(map);
    if (entry && entry->is_efb_copy && !entry->is_xfb_copy && entry->texture &&
        entry->texture->GetConfig().layers >= 2)
    {
      return true;
    }
  }
  return false;
}

// PerEyeScreenTexCoords: the first texgen of the draw being flushed that is its vertex's place on
// the game's screen (the camera's projection in its matrix: a reflective floor, Super Monkey
// Ball's bonus floors) and reads a layered EFB copy. The shaders then compute it with each eye's
// clip position, so each eye reads its own layer where it sees the vertex.
static std::optional<GeometryShaderManager::VRScreenTexGen>
FindVRScreenTexGen(const VertexShaderConstants& vs_constants)
{
  const u32 num_texgens = xfmem.numTexGen.numTexGens;
  const u32 components = VertexLoaderManager::g_current_components;
  if (num_texgens == 0 || xfmem.projection.type != ProjectionType::Perspective ||
      (components & VB_HAS_POSMTXIDX) != 0)
  {
    return std::nullopt;
  }

  // The texture maps each texture coordinate is read with, by the TEV and indirect stages.
  std::array<u32, 8> texmaps_of_coord{};
  const u32 num_stages = bpmem.genMode.numtevstages + 1;
  for (u32 stage = 0; stage < num_stages; ++stage)
  {
    const auto& order = bpmem.tevorders[stage / 2];
    const int odd = static_cast<int>(stage & 1);
    if (order.getEnable(odd))
      texmaps_of_coord[order.getTexCoord(odd)] |= 1u << order.getTexMap(odd);
  }
  for (u32 stage = 0; stage < bpmem.genMode.numindstages; ++stage)
  {
    texmaps_of_coord[bpmem.tevindref.getTexCoord(static_cast<int>(stage))] |=
        1u << bpmem.tevindref.getTexMap(static_cast<int>(stage));
  }

  VR::ScreenTexGen::Matrix34 position{};
  for (size_t row = 0; row < 3; ++row)
    position[row] = vs_constants.posnormalmatrix[row];

  for (u32 i = 0; i < num_texgens; ++i)
  {
    const TexMtxInfo info = xfmem.texMtxInfo[i];
    if (info.texgentype != TexGenType::Regular || info.sourcerow != SourceRow::Geom ||
        info.projection != TexSize::STQ || info.inputform != TexInputForm::ABC1 ||
        (components & (VB_HAS_TEXMTXIDX0 << i)) != 0 || !BindsStereoEFBCopy(texmaps_of_coord[i]))
    {
      continue;
    }
    VR::ScreenTexGen::Matrix34 tex{};
    for (size_t row = 0; row < 3; ++row)
      tex[row] = vs_constants.texmatrices[3 * i + row];
    if (xfmem.dualTexTrans.enabled)
    {
      // The post matrix, as the vertex shader applies it: result' = P.xyz . result + P.w.
      const PostMtxInfo post = xfmem.postMtxInfo[i];
      if (post.normalize)
        continue;
      VR::ScreenTexGen::Matrix34 combined{};
      for (u32 row = 0; row < 3; ++row)
      {
        const auto& p = vs_constants.posttransformmatrices[(post.index + row) & 0x3f];
        for (size_t col = 0; col < 4; ++col)
        {
          combined[row][col] = p[0] * tex[0][col] + p[1] * tex[1][col] + p[2] * tex[2][col] +
                               (col == 3 ? p[3] : 0.0f);
        }
      }
      tex = combined;
    }
    if (const auto rows =
            VR::ScreenTexGen::FitScreenTexGen(xfmem.projection.rawProjection, position, tex))
    {
      const VR::ScreenTexGen::MirroredAxes mirrored = VR::ScreenTexGen::GetMirroredAxes(*rows);
      return GeometryShaderManager::VRScreenTexGen{
          .texgen = i, .rows = *rows, .mirror_x = mirrored.x, .mirror_y = mirrored.y};
    }
  }
  return std::nullopt;
}
#endif

void VertexManagerBase::Flush()
{
  if (m_is_flushed)
    return;

  m_is_flushed = true;
  m_interpolation_flushed_source = std::exchange(m_interpolation_source, {});
  m_interpolation_flushed_last = std::exchange(m_interpolation_last, {});
  const bool vr_culled = std::exchange(m_vr_culled_pending, false);
  const bool vr_cone_only = std::exchange(m_vr_cone_only_pending, false);
  const bool pink_preview_batch = std::exchange(m_pink_preview_batch, false);
  const bool vr_after_frame_copy = std::exchange(m_vr_after_frame_copy, false);

  // A lost GPU device draws nothing (VideoCommon::ReportGPUDeviceLost).
  if (VideoCommon::IsGPUDeviceLost()) [[unlikely]]
  {
    HideObjectEngine::Engine::GetInstance().DiscardPendingCapturedPrefixes();
    return;
  }

  if (m_draw_counter == 0)
  {
    // This is more or less the start of the Frame
    GetVideoEvents().before_frame_event.Trigger();
  }
  // EFB operations held back until the EFB is used (VR clears, format conversions) run now.
  g_framebuffer_manager->FlushDeferredEFBOps();

  if (xfmem.numTexGen.numTexGens != bpmem.genMode.numtexgens ||
      xfmem.numChan.numColorChans != bpmem.genMode.numcolchans)
  {
    ERROR_LOG_FMT(
        VIDEO,
        "Mismatched configuration between XF and BP stages - {}/{} texgens, {}/{} colors. "
        "Skipping draw. Please report on the issue tracker.",
        xfmem.numTexGen.numTexGens, bpmem.genMode.numtexgens.Value(), xfmem.numChan.numColorChans,
        bpmem.genMode.numcolchans.Value());

    // Analytics reporting so we can discover which games have this problem, that way when we
    // eventually simulate the behavior we have test cases for it.
    if (xfmem.numTexGen.numTexGens != bpmem.genMode.numtexgens)
    {
      DolphinAnalytics::Instance().ReportGameQuirk(GameQuirk::MismatchedGPUTexGensBetweenXFAndBP);
    }
    if (xfmem.numChan.numColorChans != bpmem.genMode.numcolchans)
    {
      DolphinAnalytics::Instance().ReportGameQuirk(GameQuirk::MismatchedGPUColorsBetweenXFAndBP);
    }

    HideObjectEngine::Engine::GetInstance().DiscardPendingCapturedPrefixes();
    return;
  }

#if defined(_DEBUG) || defined(DEBUGFAST)
  PRIM_LOG("frame{}:\n texgen={}, numchan={}, dualtex={}, ztex={}, cole={}, alpe={}, ze={}",
           g_ActiveConfig.iSaveTargetId, xfmem.numTexGen.numTexGens, xfmem.numChan.numColorChans,
           xfmem.dualTexTrans.enabled, bpmem.ztex2.op.Value(), bpmem.blendmode.color_update.Value(),
           bpmem.blendmode.alpha_update.Value(), bpmem.zmode.update_enable.Value());

  for (u32 i = 0; i < xfmem.numChan.numColorChans; ++i)
  {
    LitChannel* ch = &xfmem.color[i];
    PRIM_LOG("colchan{}: matsrc={}, light={:#x}, ambsrc={}, diffunc={}, attfunc={}", i,
             ch->matsource.Value(), ch->GetFullLightMask(), ch->ambsource.Value(),
             ch->diffusefunc.Value(), ch->attnfunc.Value());
    ch = &xfmem.alpha[i];
    PRIM_LOG("alpchan{}: matsrc={}, light={:#x}, ambsrc={}, diffunc={}, attfunc={}", i,
             ch->matsource.Value(), ch->GetFullLightMask(), ch->ambsource.Value(),
             ch->diffusefunc.Value(), ch->attnfunc.Value());
  }

  for (u32 i = 0; i < xfmem.numTexGen.numTexGens; ++i)
  {
    TexMtxInfo tinfo = xfmem.texMtxInfo[i];
    if (tinfo.texgentype != TexGenType::EmbossMap)
      tinfo.hex &= 0x7ff;
    if (tinfo.texgentype != TexGenType::Regular)
      tinfo.projection = TexSize::ST;

    PRIM_LOG("txgen{}: proj={}, input={}, gentype={}, srcrow={}, embsrc={}, emblght={}, "
             "postmtx={}, postnorm={}",
             i, tinfo.projection.Value(), tinfo.inputform.Value(), tinfo.texgentype.Value(),
             tinfo.sourcerow.Value(), tinfo.embosssourceshift.Value(),
             tinfo.embosslightshift.Value(), xfmem.postMtxInfo[i].index.Value(),
             xfmem.postMtxInfo[i].normalize.Value());
  }

  PRIM_LOG("pixel: tev={}, ind={}, texgen={}, dstalpha={}, alphatest={:#x}",
           bpmem.genMode.numtevstages.Value() + 1, bpmem.genMode.numindstages.Value(),
           bpmem.genMode.numtexgens.Value(), bpmem.dstalpha.enable.Value(),
           (bpmem.alpha_test.hex >> 16) & 0xff);
#endif

  // Track some stats used elsewhere by the anamorphic widescreen heuristic.
  auto& system = Core::System::GetInstance();
  if (!system.IsWii())
  {
    const bool is_perspective = xfmem.projection.type == ProjectionType::Perspective;

    auto& counts =
        is_perspective ? m_flush_statistics.perspective : m_flush_statistics.orthographic;

    const auto& projection = xfmem.projection.rawProjection;
    // TODO: Potentially the viewport size could be used as weight for the flush count average.
    // This way a small minimap would have less effect than a fullscreen projection.
    const auto& viewport = xfmem.viewport;

    // FYI: This average is based on flushes.
    // It doesn't look at vertex counts like the heuristic does.
    counts.average_ratio.Push(CalculateProjectionViewportRatio(projection, viewport));

    if (IsAnamorphicProjection(projection, viewport, g_ActiveConfig))
    {
      ++counts.anamorphic_flush_count;
      counts.anamorphic_vertex_count += m_index_generator.GetIndexLen();
    }
    else if (IsNormalProjection(projection, viewport, g_ActiveConfig))
    {
      ++counts.normal_flush_count;
      counts.normal_vertex_count += m_index_generator.GetIndexLen();
    }
    else
    {
      ++counts.other_flush_count;
      counts.other_vertex_count += m_index_generator.GetIndexLen();
    }
  }

  auto& pixel_shader_manager = system.GetPixelShaderManager();
  auto& geometry_shader_manager = system.GetGeometryShaderManager();
  auto& vertex_shader_manager = system.GetVertexShaderManager();
  auto& xf_state_manager = system.GetXFStateManager();
  bool committed_hide_object_capture = false;

  // VR passthrough: coverage defaults to fully opaque each draw; a matching
  // Passthrough override below replaces it with the element's opacity for this draw.
  pixel_shader_manager.SetVRPassthroughAlpha(1.0f);
  pixel_shader_manager.ClearVRSkyHorizon();
  pixel_shader_manager.SetVRCoverageTint(false);
#ifdef ENABLE_VR
  m_vr_sky_horizon_pending = false;
#endif

  if (g_ActiveConfig.bGraphicMods)
  {
    const double seconds_elapsed =
        static_cast<double>(m_ticks_elapsed) / system.GetSystemTimers().GetTicksPerSecond();
    pixel_shader_manager.constants.time_ms = seconds_elapsed * 1000;
  }

  CalculateNormals(VertexLoaderManager::GetCurrentVertexFormat());
  // Calculate ZSlope for zfreeze
  const auto used_textures = UsedTextures();
  std::vector<std::string> texture_names;
  Common::SmallVector<u32, 8> texture_units;
  std::array<SamplerState, 8> samplers;
  if (!m_cull_all)
  {
    if (!g_ActiveConfig.bGraphicMods)
    {
      for (const u32 i : used_textures)
      {
        const auto cache_entry = g_texture_cache->Load(i);
        if (!cache_entry)
          continue;
        const float custom_tex_scale = cache_entry->GetWidth() / float(cache_entry->native_width);
        samplers[i] = TextureCacheBase::GetSamplerState(
            i, custom_tex_scale, cache_entry->is_custom_tex, cache_entry->has_arbitrary_mips);
      }
    }
    else
    {
      for (const u32 i : used_textures)
      {
        const auto cache_entry = g_texture_cache->Load(i);
        if (cache_entry)
        {
          if (!Common::Contains(texture_names, cache_entry->GetTextureInfoName()))
          {
            texture_names.push_back(cache_entry->GetTextureInfoName());
            texture_units.push_back(i);
          }

          const float custom_tex_scale = cache_entry->GetWidth() / float(cache_entry->native_width);
          samplers[i] = TextureCacheBase::GetSamplerState(
              i, custom_tex_scale, cache_entry->is_custom_tex, cache_entry->has_arbitrary_mips);
        }
      }
    }
  }
  // A projection load is counted by the first draw that uses it, culled or not, where Hydra's
  // SetConstants counted it. (XFStateManager's flag cannot tell: CPU culling consumes it.)
  if (std::exchange(m_projection_load_pending, false))
  {
    ++m_frame_projection_loads;
    m_metroid_load_layer.reset();
  }
  vertex_shader_manager.SetConstants(texture_names, xf_state_manager);
  if (!bpmem.genMode.zfreeze)
  {
    // Must be done after VertexShaderManager::SetConstants()
    CalculateZSlope(VertexLoaderManager::GetCurrentVertexFormat());
  }
  else if (m_zslope.dirty && !m_cull_all)  // or apply any dirty ZSlopes
  {
    pixel_shader_manager.SetZSlope(m_zslope.dfdx, m_zslope.dfdy, m_zslope.f0);
    m_zslope.dirty = false;
  }

  if (!m_cull_all)
  {
    bool skip = false;
    for (const std::string& texture_name : texture_names)
    {
      GraphicsModActionData::DrawStarted draw_started{texture_units, &skip};
      for (const auto& action : g_graphics_mod_manager->GetDrawStartedActions(texture_name))
        action->OnDrawStarted(&draw_started);
    }

    // Now the vertices can be flushed to the GPU. Everything following the CommitBuffer() call
    // must be careful to not upload any utility vertices, as the binding will be lost otherwise.
    const u32 num_indices = m_index_generator.GetIndexLen();
    if (num_indices == 0)
    {
      HideObjectEngine::Engine::GetInstance().DiscardPendingCapturedPrefixes();
      return;
    }

    // Record actual perspective draws, rather than viewport state changes, so the dominant
    // composed-scene extent can drive the final VR XFB presentation resample. This never
    // changes the EFB viewport seen by the game or by EFB effect readbacks.
    if (g_ActiveConfig.stereo_mode == StereoMode::OpenXR && g_ActiveConfig.vr_remove_bars &&
        g_ActiveConfig.vr_frame_size_from_xfb &&
        xfmem.projection.type == ProjectionType::Perspective)
    {
      const int scissor_width =
          static_cast<int>(bpmem.scissorBR.x) - static_cast<int>(bpmem.scissorTL.x) + 1;
      const int scissor_height =
          static_cast<int>(bpmem.scissorBR.y) - static_cast<int>(bpmem.scissorTL.y) + 1;
      const int viewport_width = static_cast<int>(std::lround(2.0f * std::fabs(xfmem.viewport.wd)));
      const int viewport_height =
          static_cast<int>(std::lround(2.0f * std::fabs(xfmem.viewport.ht)));
      const bool scissor_describes_scene =
          scissor_width >= viewport_width * 9 / 10 && scissor_height >= viewport_height / 2;
      if (scissor_describes_scene)
      {
        VR::ObserveVRPerspectiveViewport(xfmem.viewport, VR::GetVRScissor(),
                                         bpmem.scissorOffset.x << 1, bpmem.scissorOffset.y << 1);
      }
    }

    // Texture loading can cause palettes to be applied (-> uniforms -> draws).
    // Palette application does not use vertices, only a full-screen quad, so this is okay.
    // Same with GPU texture decoding, which uses compute shaders.
    g_texture_cache->BindTextures(used_textures, samplers);
#ifdef ENABLE_VR
    if (VR::FrameInterpolation::IsRecording()) [[unlikely]]
    {
      m_interpolation_texture_mask = used_textures.m_val;
      m_interpolation_per_eye_mask = 0;
      m_interpolation_samplers = samplers;
      m_interpolation_overlay = false;
    }
#endif

    if (!skip)
    {
      UpdatePipelineConfig();
      UpdatePipelineObject();
      bool shader_hunter_force_pink = false;
      bool manual_screen_pane = false;
      bool full_view_draw = false;
      // A draw of a pass the game copies onto its scene, drawn natively (VR::CopiedPasses).
      bool copied_pass_draw = false;
      // The VR routes of the overrides below (and their viewport changes) need a running session;
      // without one GeometryShaderManager keeps the game's projection, and the viewport must stay.
#ifdef ENABLE_VR
      const bool vr_session_running = VR::g_openxr && VR::g_openxr->IsSessionRunning();
#else
      constexpr bool vr_session_running = false;
#endif
      auto screen_pane_depth = ElementsGroupManager::ScreenPaneDepthMode::Game;
      u64 screen_pane_group = 0;
      float screen_pane_reference_depth = -1.0f;
      float screen_pane_depth_strength = 1.0f;
#ifdef ENABLE_VR
      // Agent server: this draw's capture record, and why the agent's preview / the background
      // fill rule dropped it.
      VR::AgentCapture::DrawRecord* agent_record = nullptr;
      bool agent_preview_skip = false;
      bool background_fill_skip = false;
#endif
      if (m_current_pipeline_object)
      {
        // Shader Hunter: register shader hashes and check for skip.
        // Also check persistent overrides (always active, even when hunting is disabled).
        bool hunter_skip = false;
        bool elements_skip = false;
        bool texmgr_skip = false;
        // Skinned to the bone a VR patch's Camera Anchor puts the view in (also sets texmgr_skip).
        bool anchor_bone_skip = false;
        // The camera depth and distance of this draw's vertices, read only when an override with
        // min_depth / max_depth, Detect Skybox or the agent capture asks for it. This batch's
        // vertices are the GetNumVerts() * stride bytes before m_cur_buffer_pointer
        // (m_base_buffer_pointer is the start of the whole stream buffer on most backends). xfmem
        // and the matrix index are this batch's: changing them flushes.
        DrawDepthSource draw_depth;
        if (const NativeVertexFormat* format = VertexLoaderManager::GetCurrentVertexFormat())
        {
          const u32 stride = format->GetVertexStride();
          const u32 num_vertices = m_index_generator.GetNumVerts();
          draw_depth = DrawDepthSource(m_cur_buffer_pointer - num_vertices * stride, num_vertices,
                                       stride, &format->GetVertexDeclaration(), xfmem.posMatrices,
                                       g_main_cp_state.matrix_index_a.PosNormalMtxIdx);
        }
        auto& hunter = ShaderHunter::GetInstance();
        auto& elements = ElementsGroupManager::GetInstance();
        auto& texmgr = TextureElementManager::GetInstance();
        const bool hunter_enabled = hunter.IsEnabled();
        const bool hunter_debug_logging = hunter.IsDebugLogging();
        const bool hunter_has_overrides = hunter.HasOverrides();
        const bool elements_popup_open = elements.IsPopupOpen();
        const bool elements_has_overrides = elements.HasOverrides();
        const bool metroid_profile_active =
            GetCachedMetroidProfile() != MetroidElementProfile::None;
        const bool elements_runtime_active =
            elements_popup_open || elements_has_overrides || metroid_profile_active;
        const bool hunter_needs_families = hunter.NeedsShaderFamilySignatures();
        const bool hunter_needs_textures = hunter.NeedsTextureHashes();
        const bool texmgr_has_overrides = texmgr.HasOverrides();
        const bool texmgr_hunter_active = texmgr.IsHunterActive();
        const bool texmgr_active = texmgr_has_overrides || texmgr_hunter_active;
#ifdef ENABLE_VR
        const bool agent_capturing = VR::AgentCapture::IsCapturing();
        const bool agent_preview_active = VR::AgentCapture::HasPreview();
        const bool anchor_bone_hide = g_ActiveConfig.stereo_mode == StereoMode::OpenXR &&
                                      VR::g_openxr && VR::g_openxr->HasCameraAnchorBoneHide() &&
                                      xfmem.projection.type == ProjectionType::Perspective;
        // The anchor's region leaves some shader families alone (hide_keep): the draw's are needed.
        const bool anchor_hide_keeps =
            anchor_bone_hide && VR::g_openxr->GetCameraAnchorHide().hide_keep[0] != 0;
#else
        constexpr bool agent_capturing = false;
        constexpr bool agent_preview_active = false;
        constexpr bool anchor_bone_hide = false;
        constexpr bool anchor_hide_keeps = false;
#endif
        // In flat 2D "cinema" mode the game renders mono exactly like a normal flat game. The
        // Shader/Elements/Textures overrides (and the hunter) only skip or reproject draws for
        // stereo VR, so running them here would corrupt the flat image and waste work — skip the
        // whole override/hunter pass when the panel path is active.
        const bool vr_flat_mode = g_ActiveConfig.vr_flat_screen;
        // A frame the headset shows on the flat panel (VR::IsVRNativeFrames) is drawn as the
        // console draws it, as in flat mode, but its overrides still run (their skips, the agent's
        // capture): GeometryShaderManager draws every route natively, and the VR changes below stay
        // off.
        const bool vr_native_frame = vr_flat_mode || VR::IsVRNativeFrames();
        if (!vr_flat_mode && (hunter_enabled || hunter_has_overrides || hunter_debug_logging ||
                              elements_runtime_active || texmgr_active || agent_capturing ||
                              agent_preview_active || pink_preview_batch || anchor_bone_hide))
        {
          const auto& vs = m_current_pipeline_config.vs_uid;
          const auto& ps = m_current_pipeline_config.ps_uid;
          const auto& gs = m_current_pipeline_config.gs_uid;
          // CRC32s (and below, family signatures) of the current UIDs, cached until the UID
          // changes in UpdatePipelineConfig.
          const auto uid_crc = [](CachedShaderIds& ids, const u8* data, size_t size) {
            if (!ids.crc)
              ids.crc = Common::ComputeCRC32(data, static_cast<u32>(size));
            return *ids.crc;
          };
          const u64 vs_hash = uid_crc(m_vs_override_ids, vs.GetUidDataRaw(), vs.GetUidDataSize());
          const u64 ps_hash = uid_crc(m_ps_override_ids, ps.GetUidDataRaw(), ps.GetUidDataSize());
          const u64 gs_hash = uid_crc(m_gs_override_ids, gs.GetUidDataRaw(), gs.GetUidDataSize());

          hunter.SetCurrentDrawDepth(&draw_depth);
          Common::ScopeGuard clear_hunter_depth([&hunter] { hunter.SetCurrentDrawDepth(nullptr); });

          std::array<u64, 8> tex_hashes{};
          std::array<std::string, 8> tex_names{};
          const bool needs_texture_hashes = hunter_enabled || hunter_needs_textures ||
                                            elements_runtime_active || texmgr_active ||
                                            agent_capturing || agent_preview_active;
          const bool needs_texture_names =
              hunter_enabled || elements_popup_open || texmgr_hunter_active;
          if (needs_texture_hashes || needs_texture_names)
          {
            for (u32 i = 0; i < 8; i++)
            {
              if (needs_texture_hashes)
                tex_hashes[i] = g_texture_cache->GetBoundTextureHash(i);
              if (needs_texture_names)
                tex_names[i] = g_texture_cache->GetBoundTextureName(i);
            }
          }

          if (hunter_enabled || hunter_needs_textures)
            hunter.SetCurrentDrawTextures(tex_hashes, tex_names);

          // Texture overrides match the textures the draw samples. A texture unit that no TEV
          // stage reads keeps an earlier draw's binding: Sonic Adventure 2's full-screen mask
          // quad, drawn after the HUD's animal icons, kept their texture once a level had been
          // played, and their skip removed it (the fill drawn after it then covered the loading
          // card). Elements signatures keep every bound texture, as they were saved.
          std::array<u64, 8> sampled_tex_hashes{};
          for (const u32 i : used_textures)
            sampled_tex_hashes[i] = tex_hashes[i];

          if (texmgr_hunter_active)
          {
            std::array<std::string, 8> sampled_tex_names{};
            for (const u32 i : used_textures)
              sampled_tex_names[i] = tex_names[i];
            texmgr.CaptureDrawTextures(sampled_tex_hashes, sampled_tex_names);
          }

          u64 vs_family = 0;
          u64 ps_family = 0;
          u64 gs_family = 0;
          const bool hunter_or_elements_need_families =
              hunter_enabled || hunter_needs_families || elements_runtime_active;
          if (hunter_or_elements_need_families || agent_capturing || agent_preview_active ||
              anchor_hide_keeps)
          {
            const auto uid_family = [](CachedShaderIds& ids, ShaderHunter::ShaderType type,
                                       const u8* data, size_t size) {
              if (!ids.family)
                ids.family = ShaderHunter::ComputeFamilySignature(type, data, size);
              return *ids.family;
            };
            vs_family = uid_family(m_vs_override_ids, ShaderHunter::ShaderType::Vertex,
                                   vs.GetUidDataRaw(), vs.GetUidDataSize());
            ps_family = uid_family(m_ps_override_ids, ShaderHunter::ShaderType::Pixel,
                                   ps.GetUidDataRaw(), ps.GetUidDataSize());
            gs_family = uid_family(m_gs_override_ids, ShaderHunter::ShaderType::Geometry,
                                   gs.GetUidDataRaw(), gs.GetUidDataSize());
            if (hunter_or_elements_need_families)
            {
              hunter.RegisterDrawShaders(
                  {vs_hash, vs_family, vs.GetUidDataRaw(), vs.GetUidDataSize()},
                  {ps_hash, ps_family, ps.GetUidDataRaw(), ps.GetUidDataSize()},
                  {gs_hash, gs_family, gs.GetUidDataRaw(), gs.GetUidDataSize()});
              hunter.SetCurrentDrawShaderFamilies(vs_family, ps_family, gs_family);
            }
          }

          // The projection load this draw uses (counted above, zero-based in the frame).
          const u32 projection_load =
              m_frame_projection_loads > 0 ? m_frame_projection_loads - 1 : 0;
          ShaderHunter::RuntimeElementSignature draw_signature{};
          if (hunter_enabled || elements_runtime_active)
          {
            // Whether a bound texture was copied from the EFB (the textures are bound above): 2
            // when one is at most half the EFB in each direction (a blur or bloom buffer), else 1.
            int efb_copy = 0;
            for (const u32 i : used_textures)
            {
              u32 copy_width = 0;
              u32 copy_height = 0;
              if (g_texture_cache->IsBoundEfbCopy(i, &copy_width, &copy_height))
              {
                efb_copy = 1;
                if (copy_width <= EFB_WIDTH / 2 && copy_height <= EFB_HEIGHT / 2)
                {
                  efb_copy = 2;
                  break;
                }
              }
            }
            draw_signature = BuildRuntimeElementSignature(xfmem, bpmem, projection_load, efb_copy);
            if (hunter_enabled)
              hunter.SetCurrentDrawSignature(draw_signature);
          }

          if (hunter_enabled)
          {
            hunter.RegisterDrawCombination(vs_hash, ps_hash, gs_hash);
            hunter_skip = hunter.ShouldSkipDraw(vs_hash, ps_hash, gs_hash);
            shader_hunter_force_pink = hunter.ShouldHighlightSelectedDraw();
          }

#ifdef ENABLE_VR
          if (agent_capturing) [[unlikely]]
          {
            agent_record = BeginAgentDrawRecord(
                m_draw_counter, m_draw_counter + m_vr_culled_flushes + 1, vs_hash, ps_hash, gs_hash,
                vs_family, ps_family, gs_family, tex_hashes, m_index_generator.GetIndexLen(),
                m_current_primitive_type);
            if (agent_record)
            {
              agent_record->signature = draw_signature;
              agent_record->projection_load = static_cast<s32>(projection_load);
              agent_record->sampled_textures = static_cast<u8>(used_textures.m_val & 0xff);
              for (u32 i = 0; i < 8; i++)
              {
                const auto source =
                    tex_hashes[i] != 0 ? g_texture_cache->GetBoundTextureSource(i) : std::nullopt;
                if (!source)
                  continue;
                agent_record->texture_sources[i] = {.address = source->address,
                                                    .width = static_cast<u16>(source->width),
                                                    .height = static_cast<u16>(source->height),
                                                    .format = static_cast<u8>(source->format),
                                                    .efb_copy = source->efb_copy};
              }
            }
          }
#endif

          std::optional<ElementsGroupManager::DrawRecord> element_draw;
          MetroidElementLayer metroid_layer = MetroidElementLayer::Unknown;
          MetroidElementProfile metroid_profile = MetroidElementProfile::None;
          MetroidProjectionMetrics metroid_metrics{};
          bool uses_mp2_dark_copy = false;
          bool uses_mp2_dark_highlight_copy = false;
          if (elements_runtime_active)
          {
            element_draw.emplace(ElementsGroupManager::DrawRecord{
                .draw_index = -1,
                .draw_sequence = m_draw_counter + m_vr_culled_flushes + 1,
                .vs_hash = vs_hash,
                .ps_hash = ps_hash,
                .gs_hash = gs_hash,
                .vs_family = vs_family,
                .ps_family = ps_family,
                .gs_family = gs_family,
                .signature = draw_signature,
                .textures = tex_hashes,
                .texture_names = tex_names,
                .depth = &draw_depth});

            if (metroid_profile_active)
            {
              metroid_profile = GetCachedMetroidProfile();
              if (ClassifiesPerProjectionLoad(metroid_profile))
              {
                // Hydra classified a projection when a draw first used it, with the number of
                // loads before it in the frame, and kept the layer for the draws that followed.
                metroid_metrics = BuildMetroidProjectionMetrics(xfmem, projection_load);
                if (!m_metroid_load_layer)
                {
                  m_metroid_load_layer =
                      GetMetroidElementClassifier().Classify(metroid_profile, metroid_metrics);
                }
                metroid_layer = *m_metroid_load_layer;
              }
              else
              {
                metroid_metrics =
                    BuildMetroidProjectionMetrics(xfmem, m_draw_counter + m_vr_culled_flushes);
                metroid_layer =
                    GetMetroidElementClassifier().Classify(metroid_profile, metroid_metrics);
              }
#ifdef ENABLE_VR
              if (agent_record) [[unlikely]]
                agent_record->metroid_layer = MetroidElementLayerToININame(metroid_layer);
#endif
              if (IsMetroidPrime1Profile(metroid_profile) &&
                  IsMetroidPrime1ScannerPreviewMask(draw_signature))
              {
                metroid_layer = MetroidElementLayer::ScanDarken;
              }
              element_draw->profile_id = metroid_profile;
              element_draw->profile_layer = metroid_layer;
              element_draw->profile_layer_name =
                  std::string(MetroidElementLayerToDisplayName(metroid_layer));

              if (IsMetroidPrime1Profile(metroid_profile))
              {
                if (IsMetroidPrime1MenuContextLayer(metroid_layer))
                {
                  m_metroid_prime1_menu_context_seen = true;
                  m_metroid_prime1_combat_context_seen = false;
                }
                else if (!m_metroid_prime1_menu_context_seen &&
                         IsMetroidPrime1CombatContextLayer(metroid_layer))
                {
                  m_metroid_prime1_combat_context_seen = true;
                }
              }

              // Trilogy resolves to TrilogyAuto (never a Prime2 profile), but its MP2 content
              // still copies the 408x286 dark-visor highlight source. That shape is
              // MP2-specific, so scan for it under TrilogyAuto too. The 640x448 full-view dark
              // copy stays Prime2-profile-only — under Trilogy that shape collides with MP1
              // thermal sources.
              const bool trilogy_auto_profile =
                  metroid_profile == MetroidElementProfile::TrilogyAuto;
              if (IsMetroidPrime2Profile(metroid_profile) || trilogy_auto_profile)
              {
                for (const u32 i : used_textures)
                {
                  if (!trilogy_auto_profile && g_texture_cache->IsBoundMetroidPrime2DarkTexture(i))
                    uses_mp2_dark_copy = true;
                  if (g_texture_cache->IsBoundMetroidPrime2DarkHighlightTexture(i))
                    uses_mp2_dark_highlight_copy = true;
                  if (uses_mp2_dark_copy && uses_mp2_dark_highlight_copy)
                    break;
                }
              }
            }

            HideObjectEngine::Engine::GetInstance().CommitCapturedPrefixesForDraw(
                element_draw->draw_sequence);
            committed_hide_object_capture = true;

            const auto preview_action = elements.RegisterDraw(*element_draw);
            elements_skip = preview_action == ElementsGroupManager::PreviewAction::Skip;
            if (preview_action == ElementsGroupManager::PreviewAction::Pink)
              shader_hunter_force_pink = true;
          }

          // Register flag shaders (must be before skip/handling checks)
          if (hunter_has_overrides)
            hunter.RegisterFlags(vs_hash, ps_hash, gs_hash);
          if (elements_runtime_active)
            elements.RegisterFlagsForDraw(*element_draw);
          if (texmgr_has_overrides)
            texmgr.RegisterFlagsForTextures(sampled_tex_hashes, &draw_depth);

          // All Elements override decisions for this draw, under one lock. Resolved eagerly; each
          // result below is still only consumed under the conditions it always was.
          ElementsGroupManager::DrawResolution element_overrides;
          if (elements_has_overrides)
            element_overrides = elements.ResolveOverrides(*element_draw);

          if (!hunter_skip && !elements_skip && elements_has_overrides)
            elements_skip = element_overrides.skip;

          if (!hunter_skip && !elements_skip && metroid_profile_active)
            elements_skip = GetMetroidLayerBehavior(metroid_profile, metroid_layer).skip;

          if (!hunter_skip && !elements_skip && hunter_has_overrides)
            hunter_skip = hunter.ShouldSkipByOverride(vs_hash, ps_hash, gs_hash);

          // Texture Element Override skip: match purely on sampled texture hash (fallback).
          if (!hunter_skip && !elements_skip && texmgr_has_overrides)
            texmgr_skip = texmgr.ShouldSkipByTexture(sampled_tex_hashes, &draw_depth);

#ifdef ENABLE_VR
          // A VR patch's Camera Anchor hides the head the view is in: the draws centred in its
          // region around the head bone (in the game's view; the region also covers the field
          // the anchor may lag behind). One vertex first, a few more only for draws near it.
          const auto anchor_keeps_draw = [&] {
            for (const u64 family : VR::g_openxr->GetCameraAnchorHide().hide_keep)
            {
              if (family != 0 &&
                  (family == vs_family || family == ps_family || family == gs_family))
                return true;
            }
            return false;
          };
          if (anchor_bone_hide && !hunter_skip && !elements_skip && !texmgr_skip &&
              !(anchor_hide_keeps && anchor_keeps_draw()))
          {
            const VR::CameraAnchorMath::Anchor& hide = VR::g_openxr->GetCameraAnchorHide();
            const DrawViewCentre& vertex = draw_depth.GetOneVertex();
            const float reach = hide.hide_radius * 2.0f;
            const float dx = vertex.centre[0] - hide.hide_center[0];
            const float dy = vertex.centre[1] - hide.hide_center[1];
            const float dz = vertex.centre[2] - hide.hide_center[2];
            if (vertex.valid && dx * dx + dy * dy + dz * dz <= reach * reach)
            {
              const DrawViewCentre& centre = draw_depth.GetFewCentre();
              if (centre.valid && VR::CameraAnchorMath::IsInHideRegion(hide, centre.centre))
              {
                anchor_bone_skip = true;
                texmgr_skip = true;
              }
            }
          }
#endif

          // Live preview while the Texture Hunter browser is open: skip or pink-highlight draws
          // binding a checked texture (Skip/Pink chosen in the browser's Preview mode toggle).
          if (texmgr_hunter_active && texmgr.HasPreviewMatch(sampled_tex_hashes))
          {
            if (texmgr.IsPreviewPink())
              shader_hunter_force_pink = true;
            else
              texmgr_skip = true;
          }

#ifdef ENABLE_VR
          // The agent server's preview (set_preview): pink, skip or isolate draws by shader,
          // texture or draw index, without saving anything.
          if (agent_preview_active) [[unlikely]]
          {
            switch (VR::AgentCapture::MatchPreview(m_draw_counter, vs_hash, ps_hash, gs_hash,
                                                   vs_family, ps_family, gs_family, tex_hashes))
            {
            case VR::AgentCapture::PreviewAction::Pink:
              shader_hunter_force_pink = true;
              break;
            case VR::AgentCapture::PreviewAction::Skip:
              agent_preview_skip = true;
              texmgr_skip = true;
              break;
            case VR::AgentCapture::PreviewAction::None:
              break;
            }
          }
#endif

          // Check for screen/fullscreen handling overrides (VR stereo mode override)
          if (!hunter_skip && !elements_skip && !texmgr_skip)
          {
            auto handling = ShaderHunter::HandlingType::Skip;
            // Which system chose the handling (VR::AgentCapture::HandlingSource), for the agent
            // server's draw capture.
            [[maybe_unused]] u8 handling_source = 0;
            bool preserve_stereo_efb = false;
            bool mono_efb_copy = false;
            float element_depth = -1.0f;
            float units_per_meter = -1.0f;
            float passthrough_opacity = 0.0f;
            ElementsGroupManager::CameraAnchorParams anchor_params;
            ElementsGroupManager::ControllerAnchorParams controller_anchor_params;
            std::optional<ShaderHunter::HeadLockedParams> headlocked_params;

            if (elements_has_overrides)
            {
              handling = element_overrides.handling;
              preserve_stereo_efb = element_overrides.preserve_stereo_efb;
              mono_efb_copy = element_overrides.mono_efb_copy;
            }
            if (handling != ShaderHunter::HandlingType::Skip)
            {
              handling_source = 1;
              // ResolveOverrides filled the parameter matching this handling.
              if (handling == ShaderHunter::HandlingType::ScreenPane)
              {
                screen_pane_depth = element_overrides.screen_pane_depth;
                screen_pane_group = element_overrides.screen_pane_group;
                screen_pane_reference_depth = element_overrides.screen_pane_reference_depth;
                screen_pane_depth_strength = element_overrides.screen_pane_depth_strength;
              }
              element_depth = element_overrides.element_depth;
              units_per_meter = element_overrides.units_per_meter;
              passthrough_opacity = element_overrides.passthrough_opacity;
              anchor_params = element_overrides.camera_anchor;
              controller_anchor_params = element_overrides.controller_anchor;
              headlocked_params = element_overrides.headlocked;
            }
            else if (hunter_has_overrides)
            {
              handling = hunter.GetOverrideHandling(vs_hash, ps_hash, gs_hash);
              handling_source = 2;
              if (handling == ShaderHunter::HandlingType::Screen ||
                  handling == ShaderHunter::HandlingType::HeadLocked)
              {
                element_depth = hunter.GetOverrideElementDepth(vs_hash, ps_hash, gs_hash);
              }
              else if (handling == ShaderHunter::HandlingType::UnitsPerMeter)
              {
                units_per_meter = hunter.GetOverrideUnitsPerMeter(vs_hash, ps_hash, gs_hash);
              }
              else if (handling == ShaderHunter::HandlingType::Passthrough)
              {
                passthrough_opacity =
                    hunter.GetOverridePassthroughOpacity(vs_hash, ps_hash, gs_hash);
              }
              else if (handling == ShaderHunter::HandlingType::CameraAnchor)
              {
                hunter.GetOverrideCameraAnchor(vs_hash, ps_hash, gs_hash, &anchor_params);
              }
              else if (handling == ShaderHunter::HandlingType::ControllerAnchor)
              {
                hunter.GetOverrideControllerAnchor(vs_hash, ps_hash, gs_hash,
                                                   &controller_anchor_params);
              }
            }
            // Texture Element Override (fallback): match purely on sampled texture hash, applied
            // only when neither Elements nor Shader overrides produced a handling for this draw.
            if (handling == ShaderHunter::HandlingType::Skip && texmgr_has_overrides)
            {
              handling = texmgr.GetHandlingForTextures(
                  sampled_tex_hashes, &draw_depth, &element_depth, &units_per_meter,
                  &passthrough_opacity, &anchor_params, &controller_anchor_params);
              handling_source = 3;
            }
            if (handling == ShaderHunter::HandlingType::Skip && metroid_profile_active)
            {
              handling = GetMetroidLayerBehavior(metroid_profile, metroid_layer).handling;
              handling_source = 4;
            }
            if (handling == ShaderHunter::HandlingType::Skip && uses_mp2_dark_copy)
            {
              handling = ShaderHunter::HandlingType::Fullscreen;
              handling_source = 4;
            }
            if (handling == ShaderHunter::HandlingType::Skip && uses_mp2_dark_highlight_copy &&
                !metroid_metrics.perspective)
            {
              handling = ShaderHunter::HandlingType::Fullscreen;
              handling_source = 4;
            }
            // The scene's projection, which TextureCacheBase needs to aim GazeRamCopies and
            // PerEyeScreenCopies.
            if (handling == ShaderHunter::HandlingType::Skip &&
                (g_ActiveConfig.vr_gaze_ram_copies != Config::GFX_VR_GAZE_RAM_COPIES_OFF ||
                 g_ActiveConfig.vr_per_eye_screen_copies) &&
                xfmem.projection.type == ProjectionType::Perspective)
            {
              m_vr_scene_projection = xfmem.projection.rawProjection;
            }

#ifdef ENABLE_VR
            if (agent_record) [[unlikely]]
            {
              // Skip here means no handling: skipped draws never reach this block.
              const bool has_handling = handling != ShaderHunter::HandlingType::Skip;
              agent_record->handling =
                  has_handling ? static_cast<u8>(handling) : VR::AgentCapture::NO_HANDLING;
              agent_record->handling_source =
                  has_handling ? static_cast<VR::AgentCapture::HandlingSource>(handling_source) :
                                 VR::AgentCapture::HandlingSource::None;
            }
#endif

            // Frame interpolation on a monitor: what the overrides put on a screen or head-locked
            // is 2D content whatever its projection (Sonic Heroes draws its HUD in perspective).
            m_interpolation_overlay = handling == ShaderHunter::HandlingType::Screen ||
                                      handling == ShaderHunter::HandlingType::ScreenPane ||
                                      handling == ShaderHunter::HandlingType::Fullscreen ||
                                      handling == ShaderHunter::HandlingType::HeadLocked;
            if (handling == ShaderHunter::HandlingType::Fullscreen && preserve_stereo_efb)
            {
              for (const u32 i : used_textures)
                g_texture_cache->ApplyVRPreserveStereoEFBFix(i);
            }
            // A frozen screen shown as a flat picture (a pause menu's background): one eye's.
            if (mono_efb_copy)
            {
              for (const u32 i : used_textures)
                g_texture_cache->ApplyVRMonoEFBCopy(i);
            }

            if (handling == ShaderHunter::HandlingType::Screen)
            {
              geometry_shader_manager.vr_stereo_override = -1.0f;
              if (element_depth >= 0.0f)
                geometry_shader_manager.vr_element_depth_override = element_depth;
            }
            else if (handling == ShaderHunter::HandlingType::ScreenPane)
            {
              const VR::VRFrameRegion frame = VR::GetVRFrameRegion();
              manual_screen_pane =
                  g_ActiveConfig.stereo_mode == StereoMode::OpenXR && vr_session_running &&
                  frame.valid && xfmem.projection.type == ProjectionType::Perspective;
              if (manual_screen_pane)
              {
                switch (screen_pane_depth)
                {
                case ElementsGroupManager::ScreenPaneDepthMode::VR:
                  geometry_shader_manager.vr_stereo_override =
                      GeometryShaderManager::VR_STEREO_SCREEN_PANE_3D_VR_DEPTH;
                  break;
                case ElementsGroupManager::ScreenPaneDepthMode::Flat:
                  // Use the normal world-fixed 2D screen route. The pane remap below keeps the
                  // original viewport position, while the per-draw flag forces zero visual Z.
                  geometry_shader_manager.vr_stereo_override = -1.0f;
                  geometry_shader_manager.vr_flat_screen_pane_override = true;
                  break;
                case ElementsGroupManager::ScreenPaneDepthMode::Game:
                default:
                  geometry_shader_manager.vr_stereo_override =
                      GeometryShaderManager::VR_STEREO_SCREEN_PANE_3D;
                  break;
                }
                geometry_shader_manager.vr_pane_screen_override = true;
                geometry_shader_manager.vr_pane_group_override =
                    screen_pane_depth == ElementsGroupManager::ScreenPaneDepthMode::VR ?
                        screen_pane_group :
                        0;
                geometry_shader_manager.vr_pane_reference_w_override = screen_pane_reference_depth;
                geometry_shader_manager.vr_pane_depth_strength = screen_pane_depth_strength;
              }
            }
            else if (handling == ShaderHunter::HandlingType::Scene)
            {
              // An orthographic draw that tests depth goes back in the 3D scene at its depth. One
              // that does not test depth has no place there (a background drawn first, whatever
              // depth it carries) and stays on the virtual screen.
              if (xfmem.projection.type != ProjectionType::Perspective && bpmem.zmode.test_enable)
              {
                geometry_shader_manager.vr_stereo_override =
                    GeometryShaderManager::VR_STEREO_SCENE_DEPTH;
              }
            }
            else if (handling == ShaderHunter::HandlingType::Fullscreen)
            {
              geometry_shader_manager.vr_stereo_override = 0.0f;
              full_view_draw = true;
            }
            else if (handling == ShaderHunter::HandlingType::FullscreenMono)
            {
              geometry_shader_manager.vr_stereo_override = 0.0f;
              full_view_draw = true;
            }
            else if (handling == ShaderHunter::HandlingType::HeadLocked)
            {
              // The entry's head-locked HUD parameters, else Hydra's values for the draw's
              // Metroid layer (until the Metroid profiles carry them in their entries).
              if (!headlocked_params && metroid_profile_active)
              {
                int metroid_hud_context = METROID_HUD_CONTEXT_DEFAULT;
                if (IsMetroidPrime1Profile(metroid_profile))
                {
                  if (m_metroid_prime1_menu_context_seen)
                    metroid_hud_context = METROID_HUD_CONTEXT_MENU;
                  else if (m_metroid_prime1_combat_context_seen)
                    metroid_hud_context = METROID_HUD_CONTEXT_COMBAT;
                }
                headlocked_params = GetMetroidHudParams(
                    metroid_profile, metroid_layer, m_metroid_game_id, metroid_hud_context,
                    vertex_shader_manager.constants.posnormalmatrix[2][3]);
              }
              const ShaderHunter::HeadLockedParams hud =
                  headlocked_params.value_or(ShaderHunter::HeadLockedParams{});
              geometry_shader_manager.vr_stereo_override =
                  hud.perspective && xfmem.projection.type == ProjectionType::Perspective ? -3.0f :
                                                                                            -2.0f;
              // The 3D HUD's reference depth (consumed and reset by
              // GeometryShaderManager::SetConstants).
              geometry_shader_manager.vr_hud_self_center = hud.self_center;
              geometry_shader_manager.vr_hud_anchor_candidate = hud.anchor;
              geometry_shader_manager.vr_hud_anchor_z_min = hud.anchor_z_min;
              geometry_shader_manager.vr_hud_anchor_z_max = hud.anchor_z_max;
              geometry_shader_manager.vr_hud_reference_context = hud.context;
              if (element_depth >= 0.0f)
                geometry_shader_manager.vr_element_depth_override = element_depth;
              if (hud.scale > 0.0f)
              {
                geometry_shader_manager.vr_units_per_meter_override =
                    g_ActiveConfig.vr_units_per_meter * hud.scale;
              }
              geometry_shader_manager.vr_headlocked_projection_scale_x = hud.width;
              geometry_shader_manager.vr_headlocked_projection_scale_y = hud.height;
              geometry_shader_manager.vr_headlocked_projection_offset_x = hud.right;
              geometry_shader_manager.vr_headlocked_projection_offset_y = hud.up;
#ifdef ENABLE_VR
              if (agent_record) [[unlikely]]
                agent_record->headlocked = headlocked_params;
#endif
            }
            else if (handling == ShaderHunter::HandlingType::UnitsPerMeter)
            {
              if (units_per_meter > 0.0f)
                geometry_shader_manager.vr_units_per_meter_override = units_per_meter;
            }
            else if (handling == ShaderHunter::HandlingType::Passthrough)
            {
              // PS-side only: the draw keeps its normal projection; its pixels write the
              // override's opacity into the coverage target, becoming a camera window.
              pixel_shader_manager.SetVRPassthroughAlpha(
                  std::clamp(passthrough_opacity, 0.0f, 1.0f));
            }
            else if (handling == ShaderHunter::HandlingType::CameraAnchor)
            {
              // The element's object-space origin in game view space (game units): the
              // translation column of the current position matrix. Captured as this frame's
              // pending anchor; OpenXRManager latches it at frame end so all draws of the
              // NEXT frame render from it (never mid-frame). The draw itself renders
              // normally unless the override hides it. Gating capture (not application) on
              // the toggle means disabling glides the camera back to the default position.
#ifdef ENABLE_VR
              if (g_ActiveConfig.stereo_mode == StereoMode::OpenXR && !vr_native_frame &&
                  g_ActiveConfig.vr_enable_camera_anchor && VR::g_openxr &&
                  VR::g_openxr->IsSessionRunning())
              {
                const auto& pnm = vertex_shader_manager.constants.posnormalmatrix;
                // Convert the meter offsets with the scale actually in effect (which the
                // anchor itself may be driving), so they stay the requested real-world size
                // while an anchor scale glides in.
                const float upm = VR::g_openxr->GetEffectiveUnitsPerMeter();
                // Offset is {right, up, forward} in meters; view space is +X right, +Y up,
                // -Z forward (same convention as the Camera Forward/Height settings).
                const float ax = pnm[0][3] + anchor_params.offset[0] * upm;
                const float ay = pnm[1][3] + anchor_params.offset[1] * upm;
                const float az = pnm[2][3] - anchor_params.offset[2] * upm;
                // Rig rotation (columns = rig axes in view space). The element's object axes
                // in view space are the columns of the matrix's 3x3 block; the yaw offset
                // corrects models whose forward axis is not object +Z. Scale is removed by
                // the orthonormalization in CommitCameraAnchorFrame.
                constexpr float DEG_TO_RAD = 0.01745329252f;
                std::array<float, 9> anchor_rot = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f,
                                                   0.0f, 0.0f, 0.0f, 1.0f};
                if (anchor_params.rotation == ShaderHunter::AnchorRotationMode::Full)
                {
                  const float yaw = anchor_params.yaw_offset_deg * DEG_TO_RAD;
                  const float cy = std::cos(yaw);
                  const float sy = std::sin(yaw);
                  // A = M_element * RotY(yaw): the correction spins the rig about the
                  // element's own up axis before mapping into view space.
                  for (int r = 0; r < 3; ++r)
                  {
                    anchor_rot[r * 3 + 0] = pnm[r][0] * cy - pnm[r][2] * sy;
                    anchor_rot[r * 3 + 1] = pnm[r][1];
                    anchor_rot[r * 3 + 2] = pnm[r][0] * sy + pnm[r][2] * cy;
                  }
                }
                else if (anchor_params.rotation == ShaderHunter::AnchorRotationMode::YawOnly)
                {
                  // Heading of the element's object +Z axis in the view's horizontal plane;
                  // pitch/roll are dropped so the horizon stays level (comfort).
                  const float vx = pnm[0][2];
                  const float vz = pnm[2][2];
                  float yaw = (vx * vx + vz * vz > 1e-8f) ? std::atan2(vx, vz) : 0.0f;
                  yaw += anchor_params.yaw_offset_deg * DEG_TO_RAD;
                  const float cy = std::cos(yaw);
                  const float sy = std::sin(yaw);
                  anchor_rot = {cy, 0.0f, sy, 0.0f, 1.0f, 0.0f, -sy, 0.0f, cy};
                }
                VR::g_openxr->SetPendingCameraAnchor(ax, ay, az, anchor_rot,
                                                     anchor_params.units_per_meter);
                if (hunter_debug_logging)
                {
                  INFO_LOG_FMT(VIDEO,
                               "VR_ANCHOR: draw#{} pos=({:.2f},{:.2f},{:.2f}) offset_m=({:.2f},"
                               "{:.2f},{:.2f}) rot={} yaw_off={:.0f} upm={:.2f}(eff {:.2f}) "
                               "hide={}",
                               m_draw_counter, pnm[0][3], pnm[1][3], pnm[2][3],
                               anchor_params.offset[0], anchor_params.offset[1],
                               anchor_params.offset[2], static_cast<int>(anchor_params.rotation),
                               anchor_params.yaw_offset_deg, anchor_params.units_per_meter, upm,
                               anchor_params.hide);
                }
                if (anchor_params.hide)
                  elements_skip = true;
              }
#endif  // ENABLE_VR
            }
            else if (handling == ShaderHunter::HandlingType::ControllerAnchor)
            {
              // The element is repositioned to a VR controller: the position matrix
              // translation is replaced with the controller's aim pose mapped into game
              // view space (same space/units as the projection's eye offsets), plus the
              // override's meter offsets. With rotation follow the 3x3 (and normal rows)
              // are rebuilt from the controller orientation too; otherwise orientation
              // stays game-driven. Scale is always preserved. SetPosNormalChanged makes
              // the next flush reload the real matrix from XF memory so the write lives
              // for exactly one draw. Draws with per-vertex position-matrix indices
              // (posmtx) ignore posnormalmatrix entirely — the log flags those so a
              // non-moving element is diagnosable immediately.
#ifdef ENABLE_VR
              if (g_ActiveConfig.stereo_mode == StereoMode::OpenXR && !vr_native_frame &&
                  g_ActiveConfig.vr_enable_controller_anchor && VR::g_openxr &&
                  VR::g_openxr->IsSessionRunning())
              {
                // Same scale the camera is using this frame (a Camera Anchor may be driving
                // it), or the hands would land at the wrong distance in the anchored view.
                const float upm = VR::g_openxr->GetEffectiveUnitsPerMeter();
                std::array<float, 3> hand_pos{};
                std::array<float, 9> hand_rot{};
                if (VR::g_openxr->GetControllerAnchorViewPose(controller_anchor_params.hand, upm,
                                                              &hand_pos, &hand_rot))
                {
                  auto& pnm = vertex_shader_manager.constants.posnormalmatrix;
                  const float old_x = pnm[0][3], old_y = pnm[1][3], old_z = pnm[2][3];
                  const float off_x = controller_anchor_params.offset[0] * upm;
                  const float off_y = controller_anchor_params.offset[1] * upm;
                  const float off_z = -controller_anchor_params.offset[2] * upm;
                  float dx = off_x, dy = off_y, dz = off_z;
                  if (controller_anchor_params.rotation)
                  {
                    // Offsets ride the controller frame so the element stays rigidly
                    // attached (a view-space offset would drift around the grip as the
                    // hand turns).
                    dx = hand_rot[0] * off_x + hand_rot[1] * off_y + hand_rot[2] * off_z;
                    dy = hand_rot[3] * off_x + hand_rot[4] * off_y + hand_rot[5] * off_z;
                    dz = hand_rot[6] * off_x + hand_rot[7] * off_y + hand_rot[8] * off_z;
                  }
                  pnm[0][3] = hand_pos[0] + dx;
                  pnm[1][3] = hand_pos[1] + dy;
                  pnm[2][3] = hand_pos[2] + dz;
                  if (controller_anchor_params.rotation)
                  {
                    // 3x3 = (A*C)*X: controller orientation in view space times the
                    // model-axis correction. The game matrix's per-axis scale (column
                    // norms) is preserved so the model keeps its size; the normal rows
                    // get the pure rotation (the correct inverse-transpose for a rigid
                    // transform, and stale game normals would light the element wrong
                    // as it turns).
                    const std::array<float, 9> m =
                        Mul3x3(hand_rot,
                               ControllerAnchorAxisCorrection(controller_anchor_params.yaw_deg,
                                                              controller_anchor_params.pitch_deg,
                                                              controller_anchor_params.roll_deg));
                    for (int c = 0; c < 3; ++c)
                    {
                      const float len = std::sqrt(pnm[0][c] * pnm[0][c] + pnm[1][c] * pnm[1][c] +
                                                  pnm[2][c] * pnm[2][c]);
                      const float s = len > 1e-6f ? len : 1.0f;
                      pnm[0][c] = m[0 + c] * s;
                      pnm[1][c] = m[3 + c] * s;
                      pnm[2][c] = m[6 + c] * s;
                      pnm[3][c] = m[0 + c];
                      pnm[4][c] = m[3 + c];
                      pnm[5][c] = m[6 + c];
                    }
                  }
                  vertex_shader_manager.dirty = true;
                  xf_state_manager.SetPosNormalChanged();
                  if (hunter_debug_logging)
                  {
                    const NativeVertexFormat* fmt = VertexLoaderManager::GetCurrentVertexFormat();
                    const bool posmtx = fmt && fmt->GetVertexDeclaration().posmtx.enable;
                    INFO_LOG_FMT(VIDEO,
                                 "VR_HANDANCHOR: draw#{} hand={} posmtx={} rot={} "
                                 "old=({:.2f},{:.2f},{:.2f}) new=({:.2f},{:.2f},{:.2f})",
                                 m_draw_counter, controller_anchor_params.hand == 0 ? "L" : "R",
                                 posmtx ? 1 : 0, controller_anchor_params.rotation ? 1 : 0, old_x,
                                 old_y, old_z, pnm[0][3], pnm[1][3], pnm[2][3]);
                  }
                }
                else if (hunter_debug_logging)
                {
                  INFO_LOG_FMT(VIDEO, "VR_HANDANCHOR: draw#{} hand={} pose unavailable",
                               m_draw_counter, controller_anchor_params.hand == 0 ? "L" : "R");
                }
              }
#endif  // ENABLE_VR
            }
            else
            {
              // No override matched — log for debugging if relevant
              hunter.DebugLogUnmatched(vs_hash, ps_hash, gs_hash);
            }
          }

          // ClearEFB is an independent flag, checked regardless of handling type (so an element
          // can be e.g. Skip+ClearEFB or Screen+ClearEFB); ResolveOverrides armed it above.

          // VR Draw Debug Logging: log every draw call's projection, viewport, scissor, and
          // shader hashes so we can identify how specific visual elements (e.g. cinematic bars)
          // are drawn.
          if (hunter.IsDebugLogging()) [[unlikely]]
          {
            const auto& proj = xfmem.projection;
            const auto& vp = xfmem.viewport;
            const auto& scTL = bpmem.scissorTL;
            const auto& scBR = bpmem.scissorBR;
            const u32 nidx = m_index_generator.GetIndexLen();
            const bool z_test = bpmem.zmode.test_enable != 0;
            const bool color_update = bpmem.blendmode.color_update != 0;
            const bool alpha_update = bpmem.blendmode.alpha_update != 0;
            const bool z_update = bpmem.zmode.update_enable != 0;
            if (proj.type == ProjectionType::Orthographic)
            {
              const float* p = proj.rawProjection.data();
              const float left = -(p[1] + 1) / p[0];
              const float right = left + 2 / p[0];
              const float bottom = -(p[3] + 1) / p[2];
              const float top = bottom + 2 / p[2];
              const float zfar = p[5] / p[4];
              const float znear = (1 + p[4] * zfar) / p[4];
              INFO_LOG_FMT(VIDEO,
                           "VR_DRAW #{}: ORTHO l={:.1f} r={:.1f} t={:.1f} b={:.1f} n={:.1f} "
                           "f={:.1f} | VP({:.0f},{:.0f} {:.0f}x{:.0f}) | SC({},{} {},{})"
                           " | VS={:08x} PS={:08x} GS={:08x} | idx={} col={} alpha={} zt={} "
                           "z={} zf={} | skip={}",
                           m_draw_counter, left, right, top, bottom, znear, zfar, vp.xOrig,
                           vp.yOrig, vp.wd, vp.ht, scTL.x, scTL.y, scBR.x, scBR.y, vs_hash, ps_hash,
                           gs_hash, nidx, color_update, alpha_update, z_test, z_update,
                           bpmem.zmode.func, hunter_skip);
            }
            else
            {
              const float* p = proj.rawProjection.data();
              const float hfov = 2 * std::atan(1.0f / p[0]) * 180.0f / 3.14159265f;
              const float vfov = 2 * std::atan(1.0f / p[2]) * 180.0f / 3.14159265f;
              const float f = p[5] / p[4];
              const float n = f * p[4] / (p[4] - 1);
              INFO_LOG_FMT(VIDEO,
                           "VR_DRAW #{}: PERSP hfov={:.2f} vfov={:.2f} n={:.2f} f={:.2f}"
                           " | VP({:.0f},{:.0f} {:.0f}x{:.0f}) | SC({},{} {},{})"
                           " | VS={:08x} PS={:08x} GS={:08x} | idx={} col={} alpha={} zt={} "
                           "z={} zf={} | skip={}",
                           m_draw_counter, hfov, vfov, n, f, vp.xOrig, vp.yOrig, vp.wd, vp.ht,
                           scTL.x, scTL.y, scBR.x, scBR.y, vs_hash, ps_hash, gs_hash, nidx,
                           color_update, alpha_update, z_test, z_update, bpmem.zmode.func,
                           hunter_skip);
            }
          }
        }

        // Background fill: an opaque untextured quad drawn last, depth-tested against the scene
        // without writing depth, so on a flat screen it only colours the empty background (PSO
        // does this every frame). Reprojected in stereo it lands in front of the scene and
        // becomes an opaque panel, so drop it; the VR eye buffers are already cleared.
        if (g_ActiveConfig.vr_skip_background_fill &&
            g_ActiveConfig.stereo_mode == StereoMode::OpenXR && !vr_native_frame && !hunter_skip &&
            !elements_skip && !texmgr_skip && used_textures.Count() == 0 &&
            !bpmem.blendmode.blend_enable && !bpmem.blendmode.subtract && bpmem.zmode.test_enable &&
            bpmem.zmode.func != CompareMode::Always && !bpmem.zmode.update_enable &&
            (m_current_primitive_type == PrimitiveType::Triangles ||
             m_current_primitive_type == PrimitiveType::TriangleStrip) &&
            m_index_generator.GetIndexLen() <= 8 && m_index_generator.GetTriangleCount() == 2)
        {
          hunter_skip = true;
#ifdef ENABLE_VR
          background_fill_skip = true;
#endif
          if (hunter_debug_logging) [[unlikely]]
            INFO_LOG_FMT(VIDEO, "VR_DRAW #{}: skipped as background fill", m_draw_counter);
        }

        // Passes the game renders only to copy them onto its scene (VR::CopiedPasses: shadow maps,
        // a mirror's reflection), with DetectRenderTargets: followed with or without a session,
        // and drawn natively in stereo, as the game drew them. Drawn with the head's pose, they
        // baked the head into the texture, and the shadows and reflections moved with it.
        if (g_ActiveConfig.vr_detect_render_targets && !hunter_skip && !elements_skip &&
            !texmgr_skip)
        {
          const u64 pass_key = VR::CopiedPasses::GetCurrentDrawKey();
          const bool pass_perspective = xfmem.projection.type == ProjectionType::Perspective;
          VR::CopiedPasses::OnDraw(pass_key);
          for (const u32 i : used_textures)
          {
            const RcTcacheEntry entry = g_texture_cache->GetBoundEntry(i);
            if (entry && entry->IsEfbCopy())
              VR::CopiedPasses::OnSampleCopy(pass_key, pass_perspective, entry->addr);
          }
          if (g_ActiveConfig.stereo_mode == StereoMode::OpenXR && !vr_native_frame &&
              std::isnan(geometry_shader_manager.vr_stereo_override) &&
              VR::CopiedPasses::IsCopiedPassKey(pass_key))
          {
            geometry_shader_manager.vr_stereo_override = 0.0f;
            copied_pass_draw = true;
#ifdef ENABLE_VR
            if (agent_record) [[unlikely]]
              agent_record->copied_pass = true;
#endif
          }
        }

        // A draw rendered natively in a render target (DetectRenderTargets, GeometryShaderManager):
        // the next EFB copy of a 3D one is a picture from the game's camera, the next copy of 2D
        // ones that sample no eye's view a picture the game composed, and one inside the
        // displayed frame leaves its pixels in the eyes' EFB until the game clears the frame.
        if (g_ActiveConfig.stereo_mode == StereoMode::OpenXR && !vr_native_frame &&
            g_ActiveConfig.vr_detect_render_targets && !hunter_skip && !elements_skip &&
            !texmgr_skip &&
            (std::isnan(geometry_shader_manager.vr_stereo_override) || copied_pass_draw))
        {
          const VR::VRViewportClass viewport_class =
              VR::ClassifyVRViewport(xfmem.viewport, VR::GetVRScissor(), bpmem.scissorOffset.x << 1,
                                     bpmem.scissorOffset.y << 1);
          if (viewport_class == VR::VRViewportClass::RenderToTexture ||
              viewport_class == VR::VRViewportClass::Offscreen)
          {
            if (xfmem.projection.type == ProjectionType::Perspective)
            {
              g_texture_cache->NoteVRRenderTarget3DDraw();
            }
            else
            {
              bool eye_view = false;
              for (const u32 i : used_textures)
                eye_view = eye_view || g_texture_cache->IsBoundEyeViewCopy(i);
              g_texture_cache->NoteVRRenderTarget2DDraw(eye_view);
            }
            if (viewport_class == VR::VRViewportClass::RenderToTexture)
              m_vr_native_target_frame = g_texture_cache->GetXFBCopyCount();
          }
        }

        // The game's clear of its frame drawn as a quad, after a render target drawn natively
        // inside the displayed frame: an untextured, opaque 2D draw over the whole frame that
        // writes color and depth at the far plane whatever was there. On the virtual screen it
        // cleared only the screen's rectangle, and the render target's depth stayed in the
        // eyes' EFB: the world drawn next showed its shape cut out (ATV Quad Power Racing 2
        // renders its player's ATV in the frame's top-left corner, copies it, and clears the
        // frame with a quad). Draw it in both eye layers. Without such a render target it stays
        // on the screen, where its color is the screen's background.
        if (g_ActiveConfig.stereo_mode == StereoMode::OpenXR && !vr_native_frame &&
            g_ActiveConfig.vr_virtual_screen && !hunter_skip && !elements_skip && !texmgr_skip &&
            std::isnan(geometry_shader_manager.vr_stereo_override) &&
            m_vr_native_target_frame == g_texture_cache->GetXFBCopyCount() &&
            xfmem.projection.type != ProjectionType::Perspective && used_textures.Count() == 0 &&
            (bpmem.blendmode.color_update || bpmem.blendmode.alpha_update) &&
            !bpmem.blendmode.blend_enable && !bpmem.blendmode.subtract &&
            !bpmem.blendmode.logic_op_enable && bpmem.zmode.test_enable &&
            bpmem.zmode.func == CompareMode::Always && bpmem.zmode.update_enable)
        {
          const float* p = xfmem.projection.rawProjection.data();
          const float zfar = p[4] != 0.0f ? p[5] / p[4] : 0.0f;
          const DrawDepthRange& depth = draw_depth.GetFew();
          if (zfar > 0.0f && depth.valid && depth.min >= zfar * 0.999f &&
              CoversVRFrameOrtho(draw_depth))
          {
            geometry_shader_manager.vr_stereo_override = 0.0f;
          }
        }

        // Auto-detect EFB-copy effects: bloom, motion blur, and post-processing draw as ortho
        // quads sampling textures the game just copied out of the EFB, so the virtual-screen
        // path would capture them and smear a whole-scene effect across the 2D screen. When
        // such a draw has no explicit override, render it natively into both eye layers
        // instead (same as a manual Fullscreen override). Downscaled copies are effect
        // buffers by construction; full-resolution copies qualify only when blended over the
        // scene, so opaque frozen-frame quads (pause-menu backgrounds) stay on the screen.
        // An opaque copy drawn back over the rectangle it was taken from, in the frame it was
        // taken in, puts back what was there: natively it is the same picture, while on the
        // screen it shrank each eye's whole view into the screen (Wii Sports' Mii select screen
        // takes its panel with a clear and draws it back, for its Miis' depth).
        // A picture of a 3D render target pasted in a window that does not cover the frame is 2D
        // content, a portrait or a preview, and stays on the screen (ATV Quad Power Racing 2
        // renders its rider and machine in a corner of the EFB, copies them small, and blends
        // them into its menu's window). A picture composed in 2D in a render target, from textures
        // that hold no eye's view, is 2D content wherever it is pasted (ATV composes its loading
        // screens in a 512x512 viewport, taller than its frame, and blends them over the frame).
        if (g_ActiveConfig.stereo_mode == StereoMode::OpenXR && !vr_native_frame &&
            g_ActiveConfig.vr_virtual_screen && g_ActiveConfig.vr_auto_native_efb_effects &&
            !hunter_skip && !elements_skip && !texmgr_skip &&
            std::isnan(geometry_shader_manager.vr_stereo_override) &&
            xfmem.projection.type != ProjectionType::Perspective)
        {
          const bool blend_active = bpmem.blendmode.blend_enable || bpmem.blendmode.subtract;
          for (const u32 i : used_textures)
          {
            u32 copy_width = 0;
            u32 copy_height = 0;
            if (!g_texture_cache->IsBoundEfbCopy(i, &copy_width, &copy_height))
              continue;
            if ((g_texture_cache->IsBoundCopyOf3DRenderTarget(i) &&
                 !CoversVRFrameOrtho(draw_depth)) ||
                g_texture_cache->IsBoundCopyOf2DPicture(i))
            {
              break;
            }
            const bool downscaled = copy_width * 2 <= EFB_WIDTH && copy_height * 2 <= EFB_HEIGHT;
            const auto drawn_back = [&] {
              const std::optional<MathUtil::Rectangle<int>> taken =
                  g_texture_cache->GetBoundEfbCopyOfThisFrame(i);
              return taken && CoversEfbRectOrtho(draw_depth, *taken);
            };
            if (downscaled || blend_active || drawn_back())
            {
              geometry_shader_manager.vr_stereo_override = 0.0f;
              break;
            }
          }
        }

        // Depth resets: an ortho quad that writes only depth, at the far plane and whatever was
        // there, puts the depth back to far for the 3D drawn next (Red Steel draws its skybox
        // first with depth writes, then resets the depth so the world draws over it, and again
        // before the player's arm). Wii Sports' Boxing takes the depth from a Z texture instead,
        // before the 3D of its "VS" screen. On the virtual screen it would reset only the
        // screen's rectangle, at the screen's depth, and the sky would hide the world around it:
        // draw it in both eye layers. A reset in a small pane is for the 3D pane drawn next, which
        // goes on the virtual screen (GeometryShaderManager), and stays there with it: ATV Quad
        // Power Racing 2 resets each record card's box before the card, and in the eye layers the
        // reset cleared their top-left corner while the cards lost to the menu's depth.
        if (g_ActiveConfig.stereo_mode == StereoMode::OpenXR && !vr_native_frame &&
            g_ActiveConfig.vr_virtual_screen && !hunter_skip && !elements_skip && !texmgr_skip &&
            std::isnan(geometry_shader_manager.vr_stereo_override) &&
            xfmem.projection.type != ProjectionType::Perspective && !bpmem.blendmode.color_update &&
            !bpmem.blendmode.alpha_update && bpmem.zmode.update_enable &&
            bpmem.zmode.func == CompareMode::Always &&
            !(g_ActiveConfig.vr_panes_on_screen && VR::GetVRFrameRegion().valid &&
              VR::ClassifyVRViewport(xfmem.viewport, VR::GetVRScissor(), bpmem.scissorOffset.x << 1,
                                     bpmem.scissorOffset.y << 1) ==
                  VR::VRViewportClass::HudElement))
        {
          const float* p = xfmem.projection.rawProjection.data();
          const float zfar = p[4] != 0.0f ? p[5] / p[4] : 0.0f;
          const DrawDepthRange& depth = draw_depth.GetFew();
          if (bpmem.ztex2.op == ZTexOp::Replace ||
              (zfar > 0.0f && depth.valid && depth.min >= zfar * 0.999f))
          {
            geometry_shader_manager.vr_stereo_override = 0.0f;
          }
        }

        // Destination alpha: an ortho draw over the whole frame that writes alpha and no colour
        // (an alpha clear, a mask from an EFB copy, a reset of depth and alpha) leaves the alpha
        // the draws after it blend with. On the virtual screen it set that alpha only inside the
        // screen's rectangle, and the shading made with it changed at the rectangle's edges
        // (Scarface: The World Is Yours' shadows and lighting): draw it in both eye layers.
        if (g_ActiveConfig.stereo_mode == StereoMode::OpenXR && !vr_native_frame &&
            g_ActiveConfig.vr_virtual_screen && !hunter_skip && !elements_skip && !texmgr_skip &&
            std::isnan(geometry_shader_manager.vr_stereo_override) &&
            xfmem.projection.type != ProjectionType::Perspective && !bpmem.blendmode.color_update &&
            bpmem.blendmode.alpha_update)
        {
          if (CoversVRFrameOrtho(draw_depth))
            geometry_shader_manager.vr_stereo_override = 0.0f;
        }

        // A logic op that reads the EFB (And, Or, Xor...), by an ortho draw over the whole frame,
        // changes the frame's pixels in place: the game masks or sets bits of its frame for the
        // effects it makes from copies of it. On the virtual screen it changed them only inside
        // the screen's rectangle, and those effects were lost or cut at its edges (Resident Evil
        // Code: Veronica X's light cones and blob shadows): draw it in both eye layers.
        if (g_ActiveConfig.stereo_mode == StereoMode::OpenXR && !vr_native_frame &&
            g_ActiveConfig.vr_virtual_screen && !hunter_skip && !elements_skip && !texmgr_skip &&
            std::isnan(geometry_shader_manager.vr_stereo_override) &&
            xfmem.projection.type != ProjectionType::Perspective &&
            (bpmem.blendmode.color_update || bpmem.blendmode.alpha_update) &&
            !bpmem.blendmode.blend_enable && bpmem.blendmode.logic_op_enable)
        {
          if (VR::LogicOpReadsEfb(bpmem.blendmode.logic_mode) && CoversVRFrameOrtho(draw_depth))
            geometry_shader_manager.vr_stereo_override = 0.0f;
        }

        // Exact virtual-screen depth: swap in the depth-exporting PS variant for draws that land
        // on the VR virtual screen (Screen/HeadLocked overrides and natural ortho draws). The PS
        // then writes the game's flat-screen depth from the flat-interpolated VS capture,
        // restoring GX's deterministic equal-depth semantics (fixes menu z-fighting). This runs
        // AFTER the hunter hashes were computed, so signature hashes stay stable regardless of
        // the toggle. The -3.0 Metroid perspective-HUD path keeps its own depth handling.
        if (g_ActiveConfig.stereo_mode == StereoMode::OpenXR &&
            g_ActiveConfig.vr_exact_screen_depth)
        {
          const float stereo_ovr = geometry_shader_manager.vr_stereo_override;
          const bool forced_screen =
              !std::isnan(stereo_ovr) && (stereo_ovr == -1.0f || stereo_ovr == -2.0f);
          const bool natural_ortho = std::isnan(stereo_ovr) &&
                                     xfmem.projection.type != ProjectionType::Perspective &&
                                     g_ActiveConfig.vr_virtual_screen;
          // Sub-screen 3D panes auto-routed to the virtual screen (see GeometryShaderManager)
          // land there too and need the same exact-depth PS export.
          const bool auto_pane =
              std::isnan(stereo_ovr) && g_ActiveConfig.vr_panes_on_screen &&
              g_ActiveConfig.vr_virtual_screen &&
              xfmem.projection.type == ProjectionType::Perspective &&
              VR::ClassifyVRViewport(xfmem.viewport, VR::GetVRScissor(), bpmem.scissorOffset.x << 1,
                                     bpmem.scissorOffset.y << 1) == VR::VRViewportClass::HudElement;
          if (forced_screen || natural_ortho || auto_pane)
          {
            auto* const ps_uid_data = m_current_pipeline_config.ps_uid.GetUidData();
            auto* const uber_ps_uid_data = m_current_uber_pipeline_config.ps_uid.GetUidData();
            if (!ps_uid_data->vr_screen_exact_depth || !uber_ps_uid_data->vr_screen_exact_depth)
            {
              ps_uid_data->vr_screen_exact_depth = 1;
              uber_ps_uid_data->vr_screen_exact_depth = 1;
              m_ps_override_ids = {};
              m_pipeline_config_changed = true;
              UpdatePipelineObject();
            }
          }
        }

#ifdef ENABLE_VR
        // Passthrough: draws that redraw the frame's own image, or render beside it, leave the
        // coverage as it was, so the sky's passthrough window and the unrendered areas stay the
        // camera feed:
        // - a 2D draw of an EFB copy: the glow and bloom of Wind Waker, Mario Kart: Double
        //   Dash!! and Super Mario Galaxy blended over the frame, Twilight Princess and
        //   SpongeBob's Boating Bash drawing their frame again from a copy, and the reduced
        //   copies of those effects, which Twilight Princess draws in the frame's top-left
        //   quarter and copies out. Or a quad drawn in perspective that faces the camera and
        //   covers the frame (Wii Sports Resort's haze);
        // - a draw into a render target in a corner of the EFB (the same, with a viewport of its
        //   own);
        // - an untextured, opaque 2D draw over the whole frame right after a copy of the whole
        //   frame to a texture: it readies the EFB for effects, as the clear of such a copy does
        //   (FramebufferManager::ClearEFB), and the game draws its frame back from the copy
        //   later. Super Mario Galaxy fills its frame so before the bloom of its space levels.
        if (g_framebuffer_manager->HasEFBCoverage())
        {
          auto* const ps_uid_data = m_current_pipeline_config.ps_uid.GetUidData();
          auto* const uber_ps_uid_data = m_current_uber_pipeline_config.ps_uid.GetUidData();
          if (ps_uid_data->vr_coverage_mode != VRPassthroughCoverageShaderMode::None ||
              uber_ps_uid_data->vr_coverage_mode != VRPassthroughCoverageShaderMode::None)
          {
            const VR::VRViewportClass viewport_class =
                VR::ClassifyVRViewport(xfmem.viewport, VR::GetVRScissor(),
                                       bpmem.scissorOffset.x << 1, bpmem.scissorOffset.y << 1);
            bool keep_coverage = viewport_class == VR::VRViewportClass::RenderToTexture ||
                                 viewport_class == VR::VRViewportClass::Offscreen ||
                                 copied_pass_draw;
            const bool perspective = xfmem.projection.type == ProjectionType::Perspective;
            if (!keep_coverage && vr_after_frame_copy && !perspective &&
                used_textures.Count() == 0 && bpmem.blendmode.color_update &&
                !bpmem.blendmode.blend_enable && !bpmem.blendmode.subtract &&
                CoversVRFrameOrtho(draw_depth))
            {
              keep_coverage = true;
            }
            if (!keep_coverage && (!perspective || (m_index_generator.GetIndexLen() <= 8 &&
                                                    m_index_generator.GetTriangleCount() == 2)))
            {
              for (const u32 i : used_textures)
              {
                u32 copy_width = 0;
                u32 copy_height = 0;
                if (g_texture_cache->IsBoundEfbCopy(i, &copy_width, &copy_height))
                {
                  keep_coverage = !perspective || CoversVRFramePerspectivePane(draw_depth);
                  break;
                }
              }
            }
            if (keep_coverage)
            {
              ps_uid_data->vr_coverage_mode = VRPassthroughCoverageShaderMode::None;
              uber_ps_uid_data->vr_coverage_mode = VRPassthroughCoverageShaderMode::None;
              m_ps_override_ids = {};
              m_pipeline_config_changed = true;
              UpdatePipelineObject();
            }
            // Sky as Passthrough: a 2D draw blended by its alpha over the whole frame (a tint, a
            // fade) covers the camera feed only where it is nearly opaque (vr_coverage_tint).
            else if (!perspective && VRPassthroughSky() &&
                     RenderState::GetVRCoverageBlendState(m_current_pipeline_config.blending_state)
                         .blend_enable &&
                     CoversVRFrameOrtho(draw_depth))
            {
              pixel_shader_manager.SetVRCoverageTint(true);
              if (agent_record) [[unlikely]]
                agent_record->coverage_tint = true;
            }
          }
        }

        {
          const u32 load = m_frame_projection_loads > 0 ? m_frame_projection_loads - 1 : 0;
          m_vr_sky_draw = DetectVRSkybox(draw_depth, m_vr_sky_projection_load == load) &&
                          IsVRWorldRoute(geometry_shader_manager);
          if (m_vr_sky_draw)
            m_vr_sky_projection_load = load;
          // Sky as Passthrough also finds a sky in the level, among the scene's 3D draws: their
          // verdicts are learned a few draws a frame, by a key of how they are drawn.
          m_vr_sky_in_level = false;
          m_vr_sky_dressing = false;
          bool scene_draw_writes_depth = false;
          if (VRPassthroughSky() && g_ActiveConfig.stereo_mode == StereoMode::OpenXR &&
              xfmem.projection.type == ProjectionType::Perspective)
          {
            const VR::VRViewportClass viewport_class =
                VR::ClassifyVRViewport(xfmem.viewport, VR::GetVRScissor(),
                                       bpmem.scissorOffset.x << 1, bpmem.scissorOffset.y << 1);
            if ((viewport_class == VR::VRViewportClass::MainScene ||
                 viewport_class == VR::VRViewportClass::Letterboxed ||
                 viewport_class == VR::VRViewportClass::DisplacedScene) &&
                (m_vr_sky_draw || IsVRWorldRoute(geometry_shader_manager)))
            {
              const float* p = xfmem.projection.rawProjection.data();
              const float near_z = std::fabs(p[5] / (p[4] - 1.0f));
              const float far_z = p[4] != 0.0f ? std::fabs(p[5] / p[4]) : 0.0f;
              m_vr_scene_far.AddWorldDraw(far_z);
              if (!m_vr_sky_draw)
              {
                const u64 key = VRSkyDrawKey(m_index_generator.GetIndexLen(), used_textures);
                switch (m_vr_sky_verdicts.Lookup(key))
                {
                case VR::SkyDetection::SkyVerdictCache::Verdict::Sky:
                  m_vr_sky_in_level = true;
                  break;
                case VR::SkyDetection::SkyVerdictCache::Verdict::NotSky:
                  break;
                case VR::SkyDetection::SkyVerdictCache::Verdict::Test:
                  m_vr_sky_in_level =
                      DetectVRSkyInLevel(draw_depth, near_z, far_z, m_vr_scene_far.Get());
                  m_vr_sky_verdicts.Store(key, m_vr_sky_in_level);
                  break;
                }
              }
              // The frame's background: the draws before the first one of the 3D world that
              // writes depth. After a sky there, a far draw that writes no depth is drawn with it.
              scene_draw_writes_depth = bpmem.zmode.test_enable && bpmem.zmode.update_enable;
              if (!m_vr_sky_draw && !m_vr_sky_in_level && m_vr_sky_dressing_open &&
                  !scene_draw_writes_depth && m_vr_sky_dressing_tests < VR_SKY_DRESSING_TESTS)
              {
                ++m_vr_sky_dressing_tests;
                m_vr_sky_dressing =
                    DetectVRSkyDressing(draw_depth, near_z, far_z, m_vr_scene_far.Get());
              }
            }
          }
          // Detect Skybox renders the sky at the camera with head rotation only; Sky as
          // Passthrough makes the pixels of either sky a camera window (the Passthrough
          // handling's opacity 0).
          geometry_shader_manager.vr_skybox_draw = m_vr_sky_draw && g_ActiveConfig.vr_detect_skybox;
          m_vr_sky_horizon_pending = false;
          if ((m_vr_sky_draw || m_vr_sky_in_level || m_vr_sky_dressing) && VRPassthroughSky())
          {
            pixel_shader_manager.SetVRPassthroughAlpha(0.0f);
            // Only above the horizon: the sky model's up axis (VR::SkyDetection::UpAxisEstimator,
            // a column of its matrix, in the game's view space); RenderDrawCall turns it into each
            // eye's horizon line. A draw drawn with the sky has the sky's horizon, and a game in
            // space (PassthroughWholeSky) has none: all its sky is above.
            if (m_vr_sky_dressing || g_ActiveConfig.vr_passthrough_whole_sky)
            {
              m_vr_sky_horizon_pending = true;
            }
            else if (const float* matrix = draw_depth.FirstVertexMatrix())
            {
              if (!m_vr_sky_up_observed)
              {
                m_vr_sky_up_axis.Observe(matrix);
                m_vr_sky_up_observed = true;
              }
              m_vr_sky_up = m_vr_sky_up_axis.Up(matrix);
              m_vr_sky_horizon_pending = true;
            }
          }
          if ((m_vr_sky_draw || m_vr_sky_in_level) && m_vr_sky_horizon_pending)
            m_vr_sky_dressing_open = m_vr_sky_background;
          else if (scene_draw_writes_depth && !m_vr_sky_dressing)
            m_vr_sky_background = m_vr_sky_dressing_open = false;
        }
        // A game's PassthroughGlows: a camera window is drawn black and an additive draw raises
        // the coverage by the light it adds (VRCoverageGlow), on the few draws it concerns, so the
        // others keep their pipeline.
        if (g_ActiveConfig.vr_passthrough_glows)
        {
          const VRCoverageGlow glow = SelectVRCoverageGlow(pixel_shader_manager);
          if (agent_record) [[unlikely]]
            agent_record->coverage_glow = static_cast<u8>(glow);
        }
        if (agent_record) [[unlikely]]
        {
          agent_record->sky_dressing = m_vr_sky_dressing;
          FinishAgentDrawRecord(agent_record, agent_preview_skip, background_fill_skip, hunter_skip,
                                elements_skip, anchor_bone_skip, texmgr_skip,
                                shader_hunter_force_pink, geometry_shader_manager, draw_depth,
                                m_vr_sky_draw, m_vr_sky_in_level, m_vr_sky_up_axis);
        }
#endif

        // A picked hide code's preview matched this draw's vertex data.
        shader_hunter_force_pink = shader_hunter_force_pink || pink_preview_batch;
        if (!hunter_skip && !elements_skip && !texmgr_skip)
        {
          if (shader_hunter_force_pink && !m_pink_pixel_shader)
          {
            // Simple PS that outputs solid magenta, like 3DMigoto's hunting mode.
            // No #version or #defines — the backend prepends its own SHADER_HEADER
            // (with #version 450, type aliases, etc.) before SPIRV compilation.
            // Outputs both ocol0 and ocol1 (dual-source blending index 1) so shaders
            // using SRC1_ALPHA blend modes still render visibly.
            constexpr std::string_view pink_source =
                "FRAGMENT_OUTPUT_LOCATION_INDEXED(0, 0) out float4 ocol0;\n"
                "FRAGMENT_OUTPUT_LOCATION_INDEXED(0, 1) out float4 ocol1;\n"
                "void main() {\n"
                "  ocol0 = float4(1.0, 0.0, 1.0, 1.0);\n"
                "  ocol1 = float4(0.0, 0.0, 0.0, 1.0);\n"
                "}\n";
            m_pink_pixel_shader = g_gfx->CreateShaderFromSource(ShaderStage::Pixel, pink_source,
                                                                nullptr, "Pink Highlight");
            if (!m_pink_pixel_shader)
              WARN_LOG_FMT(VIDEO, "Failed to compile pink highlight pixel shader");
          }
          m_force_pink_ps = shader_hunter_force_pink;

          const bool pane_raster_overridden =
              manual_screen_pane && !vr_native_frame &&
              BPFunctions::SetVRPaneScreenViewport(g_framebuffer_manager.get());
          // A full-view 2D effect in a letterboxed band whose scene VR shows over the whole frame
          // (Metroid Prime's morph ball under water): over the whole frame too.
          const bool band_raster_overridden =
              !pane_raster_overridden && full_view_draw && !vr_native_frame &&
              vr_session_running &&
              xfmem.projection.type == ProjectionType::Orthographic &&
              BPFunctions::SetVRFullViewBandViewport(g_framebuffer_manager.get());
#ifdef ENABLE_VR
          // A block of the scene the game copied and draws back in place, distorted (indirect
          // texturing: the warp around Metroid Prime's charged shots): the block taken where each
          // eye sees it (PerEyeScreenCopies), drawn there in each eye, moved as far as its copy.
          if (geometry_shader_manager.vr_stereo_override == 0.0f &&
              g_ActiveConfig.vr_per_eye_screen_copies && bpmem.genMode.numindstages > 0 &&
              xfmem.viewport.wd != 0.0f && xfmem.viewport.ht != 0.0f)
          {
            for (const u32 i : used_textures)
            {
              const auto offsets = g_texture_cache->ApplyVRPerEyeCopy(i);
              if (!offsets)
                continue;
              m_interpolation_per_eye_mask |= 1u << i;
              geometry_shader_manager.vr_stereo_override =
                  GeometryShaderManager::VR_STEREO_FULLSCREEN_PER_EYE;
              for (size_t eye = 0; eye < 2; ++eye)
              {
                geometry_shader_manager.vr_fullscreen_eye_offsets[eye] = {
                    (*offsets)[eye][0] / xfmem.viewport.wd, (*offsets)[eye][1] / xfmem.viewport.ht};
              }
              if (agent_record) [[unlikely]]
                agent_record->stereo_override = geometry_shader_manager.vr_stereo_override;
              break;
            }
          }
          // A reflective floor: texture coordinates that are the vertex's place on the game's
          // screen, read from a screen copy each eye rendered; computed with each eye's projection
          // (kept by GeometryShaderManager on the perspective route only).
          if (g_ActiveConfig.vr_per_eye_screen_tex_coords &&
              g_ActiveConfig.stereo_mode == StereoMode::OpenXR && !vr_native_frame &&
              xfmem.projection.type == ProjectionType::Perspective)
          {
            geometry_shader_manager.vr_screen_texgen =
                FindVRScreenTexGen(vertex_shader_manager.constants);
            if (agent_record && geometry_shader_manager.vr_screen_texgen) [[unlikely]]
            {
              agent_record->screen_texgen =
                  static_cast<s32>(geometry_shader_manager.vr_screen_texgen->texgen);
            }
          }
#endif
          // An orthographic draw in a pane of the frame that goes to the virtual screen (Wii Sports
          // Resort's golf course map, 145x250): placed on the screen as if its viewport were the
          // frame, then squeezed into the pane's rectangle of the eye images by that viewport, it
          // landed far from its frame. Put the pane in its place on the screen and clip it there.
          bool ortho_pane_raster_overridden = false;
#ifdef ENABLE_VR
          if (!pane_raster_overridden && !band_raster_overridden &&
              g_ActiveConfig.stereo_mode == StereoMode::OpenXR && !vr_native_frame &&
              g_ActiveConfig.vr_virtual_screen &&
              xfmem.projection.type == ProjectionType::Orthographic &&
              (std::isnan(geometry_shader_manager.vr_stereo_override) ||
               geometry_shader_manager.vr_stereo_override == -1.0f))
          {
            const int x_off = bpmem.scissorOffset.x << 1;
            const int y_off = bpmem.scissorOffset.y << 1;
            const VR::VRFrameRegion frame = VR::GetVRFrameRegion();
            if (frame.valid && VR::ClassifyVRViewport(xfmem.viewport, VR::GetVRScissor(), x_off,
                                                      y_off) == VR::VRViewportClass::HudElement)
            {
              const auto eye_rect =
                  geometry_shader_manager.GetVRScreenRectInEyes(VR::CalculateVRPaneRect(
                      xfmem.viewport, bpmem.scissorTL.x, bpmem.scissorTL.y, bpmem.scissorBR.x,
                      bpmem.scissorBR.y, x_off, y_off, frame));
              if (eye_rect &&
                  BPFunctions::SetVRScreenRectViewport(g_framebuffer_manager.get(), *eye_rect))
              {
                geometry_shader_manager.vr_ortho_pane = true;
                ortho_pane_raster_overridden = true;
              }
            }
          }
#endif
          geometry_shader_manager.vr_hud_draw_depth = &draw_depth;
          RenderDrawCall(pixel_shader_manager, geometry_shader_manager, m_current_primitive_type,
                         m_current_pipeline_object);
          geometry_shader_manager.vr_hud_draw_depth = nullptr;
#ifdef ENABLE_VR
          if (agent_record) [[unlikely]]
            agent_record->scene_screen = geometry_shader_manager.vr_last_draw_scene_screen;
#endif
          // A cone-only batch must have been rendered from the head (immersive route); anything
          // else means the cone may have removed visible geometry.
          if (vr_cone_only)
          {
            const float route = geometry_shader_manager.constants.stereoparams[3];
            if (route < 0.5f || route > 1.5f)
              ++m_vr_cull_stats.misrouted;
          }
          if (pane_raster_overridden || band_raster_overridden || ortho_pane_raster_overridden)
          {
            BPFunctions::SetScissorAndViewport(g_framebuffer_manager.get(), bpmem.scissorTL,
                                               bpmem.scissorBR, bpmem.scissorOffset,
                                               xfmem.viewport);
          }
          m_force_pink_ps = false;
        }
      }
    }

    if (!committed_hide_object_capture)
      HideObjectEngine::Engine::GetInstance().DiscardPendingCapturedPrefixes();

    // Even if we skip the draw, emulated state should still be impacted
    OnDraw();

    // The EFB cache is now potentially stale.
    g_framebuffer_manager->FlagPeekCacheAsOutOfDate();
  }
  else
  {
    HideObjectEngine::Engine::GetInstance().DiscardPendingCapturedPrefixes();
    if (vr_culled)
    {
      ++m_vr_culled_flushes;
      ++m_vr_cull_stats.culled_draws;
    }
  }

  if (xfmem.numTexGen.numTexGens != bpmem.genMode.numtexgens)
  {
    ERROR_LOG_FMT(VIDEO,
                  "xf.numtexgens ({}) does not match bp.numtexgens ({}). Error in command stream.",
                  xfmem.numTexGen.numTexGens, bpmem.genMode.numtexgens.Value());
  }
}

void VertexManagerBase::DoState(PointerWrap& p)
{
  if (p.IsReadMode())
  {
    // Flush old vertex data before loading state.
    Flush();
#ifdef ENABLE_VR
    // The frames recorded before the load are not the game's any more.
    VR::FrameInterpolation::DropFrames("savestate loaded");
#endif
  }

  p.Do(m_zslope);
  p.Do(VertexLoaderManager::normal_cache);
  p.Do(VertexLoaderManager::tangent_cache);
  p.Do(VertexLoaderManager::binormal_cache);
}

void VertexManagerBase::CalculateZSlope(NativeVertexFormat* format)
{
  float out[12];
  float viewOffset[2] = {xfmem.viewport.xOrig - bpmem.scissorOffset.x * 2,
                         xfmem.viewport.yOrig - bpmem.scissorOffset.y * 2};

  if (m_current_primitive_type != PrimitiveType::Triangles &&
      m_current_primitive_type != PrimitiveType::TriangleStrip)
  {
    return;
  }

  // Global matrix ID.
  u32 mtxIdx = g_main_cp_state.matrix_index_a.PosNormalMtxIdx;
  const PortableVertexDeclaration vert_decl = format->GetVertexDeclaration();

  // Make sure the buffer contains at least 3 vertices.
  if ((m_cur_buffer_pointer - m_base_buffer_pointer) < (vert_decl.stride * 3))
    return;

  // Lookup vertices of the last rendered triangle and software-transform them
  // This allows us to determine the depth slope, which will be used if z-freeze
  // is enabled in the following flush.
  auto& system = Core::System::GetInstance();
  auto& vertex_shader_manager = system.GetVertexShaderManager();
  for (unsigned int i = 0; i < 3; ++i)
  {
    // If this vertex format has per-vertex position matrix IDs, look it up.
    if (vert_decl.posmtx.enable)
      mtxIdx = VertexLoaderManager::position_matrix_index_cache[2 - i];

    if (vert_decl.position.components == 2)
      VertexLoaderManager::position_cache[2 - i][2] = 0;

    vertex_shader_manager.TransformToClipSpace(&VertexLoaderManager::position_cache[2 - i][0],
                                               &out[i * 4], mtxIdx);

    // Transform to Screenspace
    float inv_w = 1.0f / out[3 + i * 4];

    out[0 + i * 4] = out[0 + i * 4] * inv_w * xfmem.viewport.wd + viewOffset[0];
    out[1 + i * 4] = out[1 + i * 4] * inv_w * xfmem.viewport.ht + viewOffset[1];
    out[2 + i * 4] = out[2 + i * 4] * inv_w * xfmem.viewport.zRange + xfmem.viewport.farZ;
  }

  float dx31 = out[8] - out[0];
  float dx12 = out[0] - out[4];
  float dy12 = out[1] - out[5];
  float dy31 = out[9] - out[1];

  float DF31 = out[10] - out[2];
  float DF21 = out[6] - out[2];
  float a = DF31 * -dy12 - DF21 * dy31;
  float b = dx31 * DF21 + dx12 * DF31;
  float c = -dx12 * dy31 - dx31 * -dy12;

  // Sometimes we process de-generate triangles. Stop any divide by zeros
  if (c == 0)
    return;

  m_zslope.dfdx = -a / c;
  m_zslope.dfdy = -b / c;
  m_zslope.f0 = out[2] - (out[0] * m_zslope.dfdx + out[1] * m_zslope.dfdy);
  m_zslope.dirty = true;
}

void VertexManagerBase::CalculateNormals(NativeVertexFormat* format)
{
  const PortableVertexDeclaration vert_decl = format->GetVertexDeclaration();

  // Only update the binormal/tangent vertex shader constants if the vertex format lacks binormals
  // (VertexLoaderManager::binormal_cache gets updated by the vertex loader when binormals are
  // present, though)
  if (vert_decl.normals[1].enable)
    return;

  VertexLoaderManager::tangent_cache[3] = 0;
  VertexLoaderManager::binormal_cache[3] = 0;

  auto& system = Core::System::GetInstance();
  auto& vertex_shader_manager = system.GetVertexShaderManager();
  if (vertex_shader_manager.constants.cached_tangent != VertexLoaderManager::tangent_cache)
  {
    vertex_shader_manager.constants.cached_tangent = VertexLoaderManager::tangent_cache;
    vertex_shader_manager.dirty = true;
  }
  if (vertex_shader_manager.constants.cached_binormal != VertexLoaderManager::binormal_cache)
  {
    vertex_shader_manager.constants.cached_binormal = VertexLoaderManager::binormal_cache;
    vertex_shader_manager.dirty = true;
  }

  if (vert_decl.normals[0].enable)
    return;

  VertexLoaderManager::normal_cache[3] = 0;
  if (vertex_shader_manager.constants.cached_normal != VertexLoaderManager::normal_cache)
  {
    vertex_shader_manager.constants.cached_normal = VertexLoaderManager::normal_cache;
    vertex_shader_manager.dirty = true;
  }
}

void VertexManagerBase::UpdatePipelineConfig()
{
  NativeVertexFormat* vertex_format = VertexLoaderManager::GetCurrentVertexFormat();
  if (vertex_format != m_current_pipeline_config.vertex_format)
  {
    m_current_pipeline_config.vertex_format = vertex_format;
    m_current_uber_pipeline_config.vertex_format =
        VertexLoaderManager::GetUberVertexFormat(vertex_format->GetVertexDeclaration());
    m_pipeline_config_changed = true;
  }

  VertexShaderUid vs_uid = GetVertexShaderUid();
  if (vs_uid != m_current_pipeline_config.vs_uid)
  {
    m_current_pipeline_config.vs_uid = vs_uid;
    m_vs_override_ids = {};
    m_current_uber_pipeline_config.vs_uid = UberShader::GetVertexShaderUid();
    m_pipeline_config_changed = true;
  }

  PixelShaderUid ps_uid = GetPixelShaderUid();
  if (ps_uid != m_current_pipeline_config.ps_uid)
  {
    m_current_pipeline_config.ps_uid = ps_uid;
    m_ps_override_ids = {};
    m_current_uber_pipeline_config.ps_uid = UberShader::GetPixelShaderUid();
    m_pipeline_config_changed = true;
  }

  GeometryShaderUid gs_uid = GetGeometryShaderUid(GetCurrentPrimitiveType());
  if (gs_uid != m_current_pipeline_config.gs_uid)
  {
    m_current_pipeline_config.gs_uid = gs_uid;
    m_gs_override_ids = {};
    m_current_uber_pipeline_config.gs_uid = gs_uid;
    m_pipeline_config_changed = true;
  }

  if (m_rasterization_state_changed)
  {
    m_rasterization_state_changed = false;

    RasterizationState new_rs = {};
    new_rs.Generate(bpmem, m_current_primitive_type);
    if (new_rs != m_current_pipeline_config.rasterization_state)
    {
      m_current_pipeline_config.rasterization_state = new_rs;
      m_current_uber_pipeline_config.rasterization_state = new_rs;
      m_pipeline_config_changed = true;
    }
  }

  if (m_depth_state_changed)
  {
    m_depth_state_changed = false;

    DepthState new_ds = {};
    new_ds.Generate(bpmem);
    if (new_ds != m_current_pipeline_config.depth_state)
    {
      m_current_pipeline_config.depth_state = new_ds;
      m_current_uber_pipeline_config.depth_state = new_ds;
      m_pipeline_config_changed = true;
    }
  }

  if (m_blending_state_changed)
  {
    m_blending_state_changed = false;

    BlendingState new_bs = {};
    new_bs.Generate(bpmem);
    if (new_bs != m_current_pipeline_config.blending_state)
    {
      m_current_pipeline_config.blending_state = new_bs;
      m_current_uber_pipeline_config.blending_state = new_bs;
      m_pipeline_config_changed = true;
    }
  }
}

#ifdef ENABLE_VR
VRCoverageGlow
VertexManagerBase::SelectVRCoverageGlow(const PixelShaderManager& pixel_shader_manager)
{
  // The MRT coverage only (the prepass writes its coverage apart). UpdatePipelineConfig makes the
  // PS uid again for every draw: a draw without a glow gets back its uid without one.
  pixel_shader_uid_data* const ps_uid_data = m_current_pipeline_config.ps_uid.GetUidData();
  if (ps_uid_data->vr_coverage_mode != VRPassthroughCoverageShaderMode::MRT ||
      ps_uid_data->uint_output)
  {
    return VRCoverageGlow::None;
  }
  const BlendingState& blend = m_current_pipeline_config.blending_state;
  VRCoverageGlow glow = VRCoverageGlow::None;
  if (blend.color_update && blend.blend_enable && !blend.subtract &&
      blend.dst_factor == DstBlendFactor::One &&
      (blend.src_factor == SrcBlendFactor::One || blend.src_factor == SrcBlendFactor::SrcAlpha))
  {
    glow = blend.src_factor == SrcBlendFactor::One ? VRCoverageGlow::AddOne :
                                                     VRCoverageGlow::AddSrcAlpha;
  }
  else if (pixel_shader_manager.GetVRPassthroughAlpha() == 0.0f)
  {
    // A sky, a draw drawn with it or a Passthrough override: a camera window.
    glow = VRCoverageGlow::BlackWindow;
  }
  if (glow != VRCoverageGlow::None && ps_uid_data->vr_coverage_glow != glow)
  {
    ps_uid_data->vr_coverage_glow = glow;
    m_ps_override_ids = {};
    m_pipeline_config_changed = true;
    UpdatePipelineObject();
  }
  return glow;
}
#endif

void VertexManagerBase::UpdatePipelineObject()
{
  if (!m_pipeline_config_changed)
    return;

  m_current_pipeline_object = nullptr;
  m_current_pipeline_is_uber = false;
  m_pipeline_config_changed = false;

  switch (g_ActiveConfig.iShaderCompilationMode)
  {
  case ShaderCompilationMode::Synchronous:
  {
    // Ubershaders disabled? Block and compile the specialized shader.
    m_current_pipeline_object = g_shader_cache->GetPipelineForUid(m_current_pipeline_config);
  }
  break;

  case ShaderCompilationMode::SynchronousUberShaders:
  {
    // Exclusive ubershader mode, always use ubershaders.
    m_current_pipeline_is_uber = true;
    m_current_pipeline_object =
        g_shader_cache->GetUberPipelineForUid(m_current_uber_pipeline_config);
  }
  break;

  case ShaderCompilationMode::AsynchronousUberShaders:
  case ShaderCompilationMode::AsynchronousSkipRendering:
  {
    // Can we background compile shaders? If so, get the pipeline asynchronously.
    auto res = g_shader_cache->GetPipelineForUidAsync(m_current_pipeline_config);
    if (res)
    {
      // Specialized shaders are ready, prefer these.
      m_current_pipeline_object = *res;
      return;
    }

    if (g_ActiveConfig.iShaderCompilationMode == ShaderCompilationMode::AsynchronousUberShaders)
    {
      // Specialized shaders not ready, use the ubershaders.
      m_current_pipeline_is_uber = true;
      m_current_pipeline_object =
          g_shader_cache->GetUberPipelineForUid(m_current_uber_pipeline_config);
    }
    else
    {
      // Ensure we try again next draw. Otherwise, if no registers change between frames, the
      // object will never be drawn, even when the shader is ready.
      m_pipeline_config_changed = true;
    }
  }
  break;
  }
}

void VertexManagerBase::OnConfigChange()
{
  // Reload index generator function tables in case VS expand config changed
  m_index_generator.Init();
}

void VertexManagerBase::OnDraw()
{
  m_draw_counter++;

  // If the last efb copy was too close to the one before it, don't forget about it until the next
  // efb copy happens (which might not be for a long time)
  u32 diff = m_draw_counter - m_last_efb_copy_draw_counter;
  if (m_unflushed_efb_copy && diff > MINIMUM_DRAW_CALLS_PER_COMMAND_BUFFER_FOR_READBACK)
  {
    g_gfx->Flush();
    m_unflushed_efb_copy = false;
    m_last_efb_copy_draw_counter = m_draw_counter;
  }

  // If we didn't have any CPU access last frame, do nothing.
  if (m_scheduled_command_buffer_kicks.empty() || !m_allow_background_execution)
    return;

  // Check if this draw is scheduled to kick a command buffer.
  // The draw counters will always be sorted so a binary search is possible here.
  if (std::ranges::binary_search(m_scheduled_command_buffer_kicks, m_draw_counter))
  {
    // Kick a command buffer on the background thread.
    g_gfx->Flush();
    m_unflushed_efb_copy = false;
    m_last_efb_copy_draw_counter = m_draw_counter;
  }
}

void VertexManagerBase::OnCPUEFBAccess()
{
  // Check this isn't another access without any draws in between.
  if (!m_cpu_accesses_this_frame.empty() && m_cpu_accesses_this_frame.back() == m_draw_counter)
    return;

  // Store the current draw counter for scheduling in OnEndFrame.
  m_cpu_accesses_this_frame.emplace_back(m_draw_counter);
}

void VertexManagerBase::OnEFBCopyToRAM()
{
  // If we're not deferring, try to preempt it next frame.
  if (!g_ActiveConfig.bDeferEFBCopies)
  {
    OnCPUEFBAccess();
    return;
  }

  // Otherwise, only execute if we have at least 10 objects between us and the last copy.
  const u32 diff = m_draw_counter - m_last_efb_copy_draw_counter;
  m_last_efb_copy_draw_counter = m_draw_counter;
  if (diff < MINIMUM_DRAW_CALLS_PER_COMMAND_BUFFER_FOR_READBACK)
  {
    m_unflushed_efb_copy = true;
    return;
  }

  m_unflushed_efb_copy = false;
  g_gfx->Flush();
}

void VertexManagerBase::OnVRTextureCopy(const MathUtil::Rectangle<int>& src_rect)
{
  const VR::VRFrameRegion frame = VR::GetVRFrameRegion();
  m_vr_after_frame_copy = frame.valid && src_rect.left <= frame.left && src_rect.top <= frame.top &&
                          src_rect.right >= frame.left + frame.width &&
                          src_rect.bottom >= frame.top + frame.height;
}

void VertexManagerBase::OnEndFrame()
{
  auto& hunter = ShaderHunter::GetInstance();
  // Lazy-load shader overrides and hide object codes when game ID becomes available or changes
  const std::string game_id = SConfig::GetInstance().GetGameID();
  if (!game_id.empty())
  {
    hunter.LoadOverridesIfNeeded(game_id);
    ElementsGroupManager::GetInstance().LoadOverridesIfNeeded(game_id);
    TextureElementManager::GetInstance().LoadOverridesIfNeeded(game_id);
    HideObjectEngine::Engine::GetInstance().LoadCodesIfNeeded(game_id);
  }
  hunter.OnFrameEnd();
  VR::CopiedPasses::OnFrameEnd();
#ifdef ENABLE_VR
  // Publishes the agent server's draw capture of the frame that just ended (or starts one).
  VR::AgentCapture::OnEndFrame(m_vr_culled_flushes, g_ActiveConfig.vr_flat_screen);
  // A pick for the hunters resolves once its capture is published.
  VR::DrawPick::OnEndFrame();
#endif
  ElementsGroupManager::GetInstance().OnFrameEnd();
  Core::System::GetInstance().GetGeometryShaderManager().OnEndFrame();
#ifdef ENABLE_VR
  if (VR::g_openxr)
    VR::g_openxr->CommitCameraAnchorFrame();
  // A VR patch hides the character's head only while an anchor holds the camera.
  VR::CameraAnchorSource::SetEngaged(VR::g_openxr && VR::g_openxr->IsSessionRunning() &&
                                     VR::g_openxr->IsCameraAnchorEngaged());
#endif
  TextureElementManager::GetInstance().OnFrameEnd();
  HideObjectEngine::Engine::GetInstance().OnFrameEnd();
  GetMetroidElementClassifier().ResetFrame();
  m_metroid_prime1_combat_context_seen = false;
  m_metroid_prime1_menu_context_seen = false;
  UpdateVRCullPolicy();
  m_draw_counter = 0;
  m_vr_culled_flushes = 0;
  m_frame_projection_loads = 0;
  m_vr_sky_projection_load.reset();
  m_vr_scene_far.EndFrame();
  m_vr_sky_verdicts.BeginFrame();
  m_vr_sky_up_observed = false;
  m_vr_sky_background = true;
  m_vr_sky_dressing_open = false;
  m_vr_sky_dressing_tests = 0;
  m_last_efb_copy_draw_counter = 0;
  m_scheduled_command_buffer_kicks.clear();

  // If we have no CPU access at all, leave everything in the one command buffer for maximum
  // parallelism between CPU/GPU, at the cost of slightly higher latency.
  if (m_cpu_accesses_this_frame.empty())
    return;

  // In order to reduce CPU readback latency, we want to kick a command buffer roughly halfway
  // between the draw counters that invoked the readback, or every 250 draws, whichever is
  // smaller.
  if (g_ActiveConfig.iCommandBufferExecuteInterval > 0)
  {
    u32 last_draw_counter = 0;
    u32 interval = static_cast<u32>(g_ActiveConfig.iCommandBufferExecuteInterval);
    for (u32 draw_counter : m_cpu_accesses_this_frame)
    {
      // We don't want to waste executing command buffers for only a few draws, so set a minimum.
      // Leave last_draw_counter as-is, so we get the correct number of draws between submissions.
      u32 draw_count = draw_counter - last_draw_counter;
      if (draw_count < MINIMUM_DRAW_CALLS_PER_COMMAND_BUFFER_FOR_READBACK)
        continue;

      if (draw_count <= interval)
      {
        u32 mid_point = draw_count / 2;
        m_scheduled_command_buffer_kicks.emplace_back(last_draw_counter + mid_point);
      }
      else
      {
        u32 counter = interval;
        while (counter < draw_count)
        {
          m_scheduled_command_buffer_kicks.emplace_back(last_draw_counter + counter);
          counter += interval;
        }
      }

      last_draw_counter = draw_counter;
    }
  }

  m_cpu_accesses_this_frame.clear();

  // We invalidate the pipeline object at the start of the frame.
  // This is for the rare case where only a single pipeline configuration is used,
  // and hybrid ubershaders have compiled the specialized shader, but without any
  // state changes the specialized shader will not take over.
  InvalidatePipelineObject();
}

void VertexManagerBase::RenderDrawCall(PixelShaderManager& pixel_shader_manager,
                                       GeometryShaderManager& geometry_shader_manager,
                                       PrimitiveType primitive_type,
                                       const AbstractPipeline* current_pipeline)
{
#ifdef ENABLE_VR
  // Draw-ID pass (VR::AgentCapture): this frame's draws write their index into the ID texture
  // through the uber pipeline variant, with their own depth state, and leave the EFB colour.
  const bool draw_id_frame = g_framebuffer_manager->IsDrawIdFrame();
  if (draw_id_frame) [[unlikely]]
    pixel_shader_manager.SetVRDrawId(m_draw_counter);
#else
  constexpr bool draw_id_frame = false;
#endif

  // Now we can upload uniforms, as nothing else will override them.
  geometry_shader_manager.SetConstants(primitive_type);
#ifdef ENABLE_VR
  // Sky as Passthrough: the horizon of the eye rows this draw renders with.
  if (m_vr_sky_horizon_pending)
  {
    const GeometryShaderConstants& gs = geometry_shader_manager.constants;
    if (g_ActiveConfig.vr_passthrough_whole_sky)
    {
      pixel_shader_manager.SetVRSkyHorizon(VR::SkyHorizon::WHOLE_SKY_LINES);
    }
    else if (const auto lines = VR::SkyHorizon::ComputeLines(
                 gs.eye_projection, gs.eye_z_row, gs.pixel_center_correction, m_vr_sky_up,
                 pixel_shader_manager.GetVRViewport()))
    {
      pixel_shader_manager.SetVRSkyHorizon(*lines);
    }
  }
#endif
  pixel_shader_manager.SetConstants();
  UploadUniforms();

#ifdef ENABLE_VR
  // This batch's vertices, for VR frame interpolation (in the backend's mapped stream buffer).
  const u8* const batch_vertices =
      m_cur_buffer_pointer - m_index_generator.GetNumVerts() *
                                 VertexLoaderManager::GetCurrentVertexFormat()->GetVertexStride();
#endif
  u32 base_vertex, base_index;
  CommitBuffer(m_index_generator.GetNumVerts(),
               VertexLoaderManager::GetCurrentVertexFormat()->GetVertexStride(),
               m_index_generator.GetIndexLen(), &base_vertex, &base_index);

  if (g_backend_info.api_type != APIType::D3D && g_ActiveConfig.UseVSForLinePointExpand() &&
      (primitive_type == PrimitiveType::Points || primitive_type == PrimitiveType::Lines))
  {
    // VS point/line expansion puts the vertex id at gl_VertexID << 2
    // That means the base vertex has to be adjusted to match
    // (The shader adds this after shifting right on D3D, so no need to do this)
    base_vertex <<= 2;
  }

  const VRPassthroughCoverageShaderMode coverage_mode =
      m_current_pipeline_is_uber ?
          m_current_uber_pipeline_config.ps_uid.GetUidData()->vr_coverage_mode :
          m_current_pipeline_config.ps_uid.GetUidData()->vr_coverage_mode;

  if (coverage_mode == VRPassthroughCoverageShaderMode::Prepass && !draw_id_frame)
  {
    const AbstractPipeline* const coverage_pipeline =
        m_current_pipeline_is_uber ?
            g_shader_cache->GetCoverageUberPipelineForUid(m_current_uber_pipeline_config) :
            g_shader_cache->GetCoveragePipelineForUid(m_current_pipeline_config);
    if (coverage_pipeline)
    {
      g_framebuffer_manager->BindEFBCoverageFramebuffer();
      g_gfx->SetPipeline(coverage_pipeline);
      DrawCurrentBatch(base_index, m_index_generator.GetIndexLen(), base_vertex);
    }
  }

#ifdef ENABLE_VR
  if (draw_id_frame && g_framebuffer_manager->BindEFBDrawIdFramebuffer()) [[unlikely]]
  {
    // Without the ID pipeline the draw's own one still writes the frame's depth: a wrong index
    // beats a hole in the depth buffer.
    const AbstractPipeline* const id_pipeline =
        g_shader_cache->GetDrawIdUberPipelineForUid(m_current_uber_pipeline_config);
    g_gfx->SetPipeline(id_pipeline ? id_pipeline : current_pipeline);
  }
  else
#endif
  {
    // All EFB draws share the with-coverage framebuffer whenever the coverage attachment
    // exists — non-MRT pipelines are built against the same attachment layout with a
    // write-masked attachment 1 (see GetGXPipelineConfig), so the render pass never has
    // to restart between draws (a per-switch GMEM store/load on tiler GPUs).
    // A prepass draw targets the EFB without it (ShaderCache::GetGXPipelineConfig).
    if (g_framebuffer_manager->HasEFBCoverage() &&
        coverage_mode != VRPassthroughCoverageShaderMode::Prepass)
    {
      g_framebuffer_manager->BindEFBFramebufferWithCoverage();
    }
    else
    {
      g_framebuffer_manager->BindEFBFramebuffer();
    }
    g_gfx->SetPipeline(current_pipeline);

    // Shader Hunter pink highlight: override PS after pipeline is set (like 3DMigoto).
    if (m_force_pink_ps && m_pink_pixel_shader)
      g_gfx->SetForcePixelShader(m_pink_pixel_shader.get());
  }

  if (PerfQueryBase::ShouldEmulate())
    g_perf_query->EnableQuery(bpmem.zcontrol.early_ztest ? PQG_ZCOMP_ZCOMPLOC : PQG_ZCOMP);

#ifdef ENABLE_VR
  // VR frame interpolation: the draw as it is issued, for the replays of this frame.
  if (VR::FrameInterpolation::IsRecording()) [[unlikely]]
  {
    using VR::FrameInterpolation::UnsafeReason;
    const bool bounding_box =
        g_bounding_box->IsEnabled() && g_ActiveConfig.bBBoxEnable && g_backend_info.bSupportsBBox;
    if (coverage_mode == VRPassthroughCoverageShaderMode::Prepass)
      VR::FrameInterpolation::MarkFrameUnsafe(UnsafeReason::CoveragePrepass);
    else if (bounding_box)
      VR::FrameInterpolation::MarkFrameUnsafe(UnsafeReason::BoundingBox);
    // The draw-ID frame of an agent capture is recorded with the draws' own pipelines: its replays
    // draw it as the game would have, and its diagnostics describe the draws its map shows.
    else if (m_force_pink_ps)
      VR::FrameInterpolation::MarkFrameUnsafe(UnsafeReason::DebugDraw);
    else
    {
      // The draw's identity across frames (Aurora's): its pipeline and shape, the viewport it is
      // drawn in, its textures, its mesh and the matrix indices of its vertices.
      const InterpolationSource& source = m_interpolation_flushed_source;
      const InterpolationLastDraw& last = m_interpolation_flushed_last;
      const u32 num_indices = m_index_generator.GetIndexLen();
      // Which lights reach a draw is not part of it: a light that comes and goes (Rogue Leader's
      // laser bolts light the ships they pass) would leave the draws it lights without a pair.
      VideoCommon::GXPipelineUid identity_config = m_current_pipeline_config;
      identity_config.vs_uid.GetUidData()->lighting.light_mask = 0;
      identity_config.ps_uid.GetUidData()->lighting.light_mask = 0;
      u64 state_id = XXH3_64bits_withSeed(&identity_config, sizeof(identity_config),
                                          static_cast<u64>(primitive_type));
      state_id = XXH3_64bits_withSeed(&xfmem.viewport, sizeof(xfmem.viewport), state_id);
      // The state without the pixel shader, the blending and the depth state: a mesh whose
      // material changes (Need for Speed Carbon's car changes its TEV stages between frames, and
      // the game moves its vertex arrays every frame, so no other identity holds).
      u64 form_state = XXH3_64bits_withSeed(&identity_config.vs_uid, sizeof(identity_config.vs_uid),
                                            static_cast<u64>(primitive_type));
      form_state =
          XXH3_64bits_withSeed(&identity_config.gs_uid, sizeof(identity_config.gs_uid), form_state);
      form_state = XXH3_64bits_withSeed(&identity_config.vertex_format,
                                        sizeof(identity_config.vertex_format), form_state);
      form_state = XXH3_64bits_withSeed(&identity_config.rasterization_state,
                                        sizeof(identity_config.rasterization_state), form_state);
      form_state = XXH3_64bits_withSeed(&xfmem.viewport, sizeof(xfmem.viewport), form_state);
      u64 texture_id = 0x51ED270B27u;
      for (u32 stage = 0; stage < 8; ++stage)
      {
        if ((m_interpolation_texture_mask & (1u << stage)) == 0)
          continue;
        const RcTcacheEntry entry = g_texture_cache->GetBoundEntry(stage);
        if (!entry)
          continue;
        // EFB copies are new entries every frame: their place and size identify them.
        const std::array<u64, 4> key = {
            (static_cast<u64>(stage) << 40) | entry->addr,
            (static_cast<u64>(entry->native_width) << 32) | entry->native_height,
            static_cast<u64>(entry->format.texfmt) | (entry->is_efb_copy ? 1ull << 32 : 0),
            entry->is_efb_copy ? 0 : entry->hash};
        texture_id = XXH3_64bits_withSeed(key.data(), sizeof(key), texture_id);
        texture_id = XXH3_64bits_withSeed(&m_interpolation_samplers[stage], sizeof(SamplerState),
                                          texture_id);
      }
      const auto combine = [](u64 a, u64 b) { return XXH3_64bits_withSeed(&b, sizeof(b), a); };
      const auto identity = [&](u64 geometry, u64 topology, u64 rows_mask, u32 indices,
                                u32 vertices) {
        // Its size: the vertices loaded, culled or not, else its indices. CPU culling drops the
        // strips that face away, so the index count of a mesh drawn in strips follows the view:
        // Kirby Air Ride's riders, skinned meshes, were left without a partner most frames.
        const u64 size = vertices != 0 ? static_cast<u64>(vertices) << 32 : indices;
        const u64 pipeline_id = combine(state_id, size);
        VR::FrameInterpolation::DrawIdentity id;
        id.stable = combine(combine(pipeline_id, texture_id), topology);
        id.combined = combine(id.stable, geometry);
        id.geometry = vertices != 0 ? combine(combine(pipeline_id, geometry), topology) : 0;
        id.rows_mask = rows_mask;
        id.family = combine(state_id, texture_id);
        id.shape = vertices != 0 ? combine(combine(state_id, vertices), topology) : 0;
        id.mesh = vertices != 0 ?
                      combine(combine(combine(0x4D455348u, geometry), vertices), topology) :
                      0;
        id.form = combine(combine(combine(form_state, texture_id), size), topology);
        return id;
      };
      // A batch Dolphin cut without a state change: the draw recorded before it goes on.
      const bool may_continue = last.valid && last.state == state_id && last.texture == texture_id;
      const InterpolationLastDraw continued_draw = {
          .valid = true,
          .state = state_id,
          .texture = texture_id,
          .geometry = source.continued_geometry,
          .topology = source.continued_topology,
          .rows_mask = last.rows_mask | source.rows_mask,
          .vertices = last.vertices + source.vertices,
          .indices = last.indices + num_indices,
      };
      const VR::FrameInterpolation::DrawIdentity continued =
          identity(continued_draw.geometry, continued_draw.topology, continued_draw.rows_mask,
                   continued_draw.indices, continued_draw.vertices);
      const VR::FrameInterpolation::RecordedDraw recorded = VR::FrameInterpolation::RecordDraw({
          .pipeline = current_pipeline,
          .base_vertex = base_vertex,
          .base_index = base_index,
          .num_indices = num_indices,
          .vertex_stride = VertexLoaderManager::GetCurrentVertexFormat()->GetVertexStride(),
          .texture_mask = m_interpolation_texture_mask,
          .per_eye_texture_mask = m_interpolation_per_eye_mask,
          .overlay = m_interpolation_overlay,
          .samplers = &m_interpolation_samplers,
          .identity = identity(source.geometry, source.topology, source.rows_mask, num_indices,
                               source.vertices),
          .continued = may_continue ? &continued : nullptr,
          .vertices = batch_vertices,
          .vertex_count = m_index_generator.GetNumVerts(),
          .vertex_declaration =
              &VertexLoaderManager::GetCurrentVertexFormat()->GetVertexDeclaration(),
          .draw_index = m_draw_counter,
          .lines_or_points =
              primitive_type == PrimitiveType::Lines || primitive_type == PrimitiveType::Points,
      });
      if (recorded == VR::FrameInterpolation::RecordedDraw::Continued)
      {
        m_interpolation_last = continued_draw;
      }
      else if (recorded == VR::FrameInterpolation::RecordedDraw::New)
      {
        m_interpolation_last = {.valid = true,
                                .state = state_id,
                                .texture = texture_id,
                                .geometry = source.geometry,
                                .topology = source.topology,
                                .rows_mask = source.rows_mask,
                                .vertices = source.vertices,
                                .indices = num_indices};
      }
    }
  }
#endif

  DrawCurrentBatch(base_index, m_index_generator.GetIndexLen(), base_vertex);

  // Track the total emulated state draws
  INCSTAT(g_stats.this_frame.num_draw_calls);

  if (PerfQueryBase::ShouldEmulate())
    g_perf_query->DisableQuery(bpmem.zcontrol.early_ztest ? PQG_ZCOMP_ZCOMPLOC : PQG_ZCOMP);
}
