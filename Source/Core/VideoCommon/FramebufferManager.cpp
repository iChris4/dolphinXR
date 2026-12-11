// Copyright 2010 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/FramebufferManager.h"

#include <algorithm>
#include <cstring>
#include <fmt/format.h>
#include <memory>
#include <string>
#include <utility>

#include "Common/ChunkFile.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"
#include "Common/Timer.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/System.h"
#include "VideoCommon/AbstractFramebuffer.h"
#include "VideoCommon/AbstractGfx.h"
#include "VideoCommon/AbstractPipeline.h"
#include "VideoCommon/AbstractShader.h"
#include "VideoCommon/AbstractStagingTexture.h"
#include "VideoCommon/AbstractTexture.h"
#include "VideoCommon/BPFunctions.h"
#include "VideoCommon/DriverDetails.h"
#include "VideoCommon/FramebufferShaderGen.h"
#include "VideoCommon/GPUWaitStats.h"
#include "VideoCommon/PixelShaderManager.h"
#include "VideoCommon/Present.h"
#include "VideoCommon/VertexManagerBase.h"
#include "VideoCommon/VideoCommon.h"
#include "VideoCommon/VideoConfig.h"
#ifdef ENABLE_VR
#include "VideoCommon/VR/FrameInterpolation.h"
#endif

// Maximum number of pixels poked in one batch * 6
constexpr size_t MAX_POKE_VERTICES = 32768;

// Non-blocking EFB access: the oldest snapshot a peek may be answered from. Far above its normal
// age (a frame or two); it only matters when no readback completes at all, e.g. a game polling
// the EFB while nothing submits the copy, where waiting is what lets the answer change.
constexpr u64 MAX_EFB_SNAPSHOT_AGE_US = 100'000;

std::unique_ptr<FramebufferManager> g_framebuffer_manager;

FramebufferManager::FramebufferManager() : m_prev_efb_format(PixelFormat::INVALID_FMT)
{
  VideoCommon::GPUWaitStats::Reset();
}

FramebufferManager::~FramebufferManager()
{
  DestroyClearPipelines();
  DestroyPokePipelines();
  DestroyConversionPipelines();
  DestroyReadbackPipelines();
  DestroyReadbackFramebuffer();
  DestroyEFBFramebuffer();
}

bool FramebufferManager::Initialize(int efb_scale)
{
  if (!CreateEFBFramebuffer(efb_scale))
  {
    PanicAlertFmt("Failed to create EFB framebuffer");
    return false;
  }

  m_efb_cache_tile_size = static_cast<u32>(std::max(g_ActiveConfig.iEFBAccessTileSize, 0));
  if (!CreateReadbackFramebuffer())
  {
    PanicAlertFmt("Failed to create EFB readback framebuffer");
    return false;
  }

  if (!CompileReadbackPipelines())
  {
    PanicAlertFmt("Failed to compile EFB readback pipelines");
    return false;
  }

  if (!CompileConversionPipelines())
  {
    PanicAlertFmt("Failed to compile EFB conversion pipelines");
    return false;
  }

  if (!CompileClearPipelines())
  {
    PanicAlertFmt("Failed to compile EFB clear pipelines");
    return false;
  }

  if (!CompilePokePipelines())
  {
    PanicAlertFmt("Failed to compile EFB poke pipelines");
    return false;
  }

  m_end_of_frame_event =
      GetVideoEvents().after_frame_event.Register([this](Core::System&) { EndOfFrame(); });
  // Fires from VertexManagerBase::Flush at the first draw batch after an XFB copy —
  // the earliest point where the finished frame's EFB contents are provably dead.
  m_before_frame_event =
      GetVideoEvents().before_frame_event.Register([this] { FlushPendingVRClearEFB(); });

  return true;
}

void FramebufferManager::FlushPendingVRClearEFB()
{
  if (!m_vr_efb_clear_pending)
    return;
  m_vr_efb_clear_pending = false;
  if (!WillRunVRClearEFB())
  {
    FlushDeferredEFBOps();
    return;
  }
  // The VR clear below overwrites every EFB attachment, so the game clears and format conversions
  // held back since the XFB copy would only be overwritten.
  for (const DeferredEFBOp& op : m_deferred_efb_ops)
    m_reinterprets_dropped += op.reinterpret ? 1 : 0;
  m_deferred_efb_ops.clear();
  ClearEFBForOpenXR();
}

// Same policy gates as the old per-present call site in Presenter.
bool FramebufferManager::WillRunVRClearEFB() const
{
  return g_ActiveConfig.stereo_mode == StereoMode::OpenXR && !g_ActiveConfig.vr_dont_clear_screen;
}

void FramebufferManager::FlushDeferredEFBOps()
{
  if (m_deferred_efb_ops.empty())
    return;
  std::vector<DeferredEFBOp> ops;
  ops.swap(m_deferred_efb_ops);
  for (const DeferredEFBOp& op : ops)
  {
    if (op.reinterpret)
      ReinterpretPixelDataNow(op.convtype);
    else
      ClearEFBNow(op.clear);
  }
}

void FramebufferManager::RecreateEFBFramebuffer(int efb_scale)
{
  FlushDeferredEFBOps();
  FlushEFBPokes();
  InvalidatePeekCache(true);
#ifdef ENABLE_VR
  // Retained frames were drawn at the old size (their viewports are in its pixels).
  VR::FrameInterpolation::DropFrames("EFB recreated");
#endif

  DestroyReadbackFramebuffer();
  DestroyEFBFramebuffer();
  if (!CreateEFBFramebuffer(efb_scale) || !CreateReadbackFramebuffer())
    PanicAlertFmt("Failed to recreate EFB framebuffer");
}

void FramebufferManager::RecompileShaders()
{
  DestroyPokePipelines();
  DestroyClearPipelines();
  DestroyConversionPipelines();
  DestroyReadbackPipelines();
  if (!CompileReadbackPipelines() || !CompileConversionPipelines() || !CompileClearPipelines() ||
      !CompilePokePipelines())
  {
    PanicAlertFmt("Failed to recompile EFB pipelines");
  }
}

AbstractTextureFormat FramebufferManager::GetEFBColorFormat()
{
  // The EFB can be set to different pixel formats by the game through the
  // BPMEM_ZCOMPARE register (which should probably have a different name).
  // They are:
  // - 24-bit RGB (8-bit components) with 24-bit Z
  // - 24-bit RGBA (6-bit components) with 24-bit Z
  // - Multisampled 16-bit RGB (5-6-5 format) with 16-bit Z
  // We only use one EFB format here: 32-bit ARGB with 32-bit Z.
  // Multisampling depends on user settings.
  // The distinction becomes important for certain operations, i.e. the
  // alpha channel should be ignored if the EFB does not have one.
  return AbstractTextureFormat::RGBA8;
}

AbstractTextureFormat FramebufferManager::GetEFBDepthFormat()
{
  // 32-bit depth clears are broken in the Adreno Vulkan driver, and have no effect.
  // To work around this, we use a D24_S8 buffer instead, which results in a loss of accuracy.
  // We still resolve this to a R32F texture, as there is no 24-bit format.
  if (DriverDetails::HasBug(DriverDetails::BUG_BROKEN_D32F_CLEAR))
    return AbstractTextureFormat::D24_S8;
  else
    return AbstractTextureFormat::D32F;
}

AbstractTextureFormat FramebufferManager::GetEFBDepthCopyFormat()
{
  return AbstractTextureFormat::R32F;
}

static u32 CalculateEFBLayers()
{
  return (g_ActiveConfig.stereo_mode != StereoMode::Off) ? 2 : 1;
}

TextureConfig FramebufferManager::GetEFBColorTextureConfig(u32 width, u32 height)
{
  return TextureConfig(width, height, 1, CalculateEFBLayers(), g_ActiveConfig.iMultisamples,
                       GetEFBColorFormat(), AbstractTextureFlag_RenderTarget,
                       AbstractTextureType::Texture_2DArray);
}

TextureConfig FramebufferManager::GetEFBDepthTextureConfig(u32 width, u32 height)
{
  return TextureConfig(width, height, 1, CalculateEFBLayers(), g_ActiveConfig.iMultisamples,
                       GetEFBDepthFormat(), AbstractTextureFlag_RenderTarget,
                       AbstractTextureType::Texture_2DArray);
}

FramebufferState FramebufferManager::GetEFBFramebufferState(bool with_coverage) const
{
  FramebufferState ret = {};
  ret.color_texture_format = m_efb_color_texture->GetFormat();
  ret.depth_texture_format = m_efb_depth_texture->GetFormat();
  ret.per_sample_shading = IsEFBMultisampled() && g_ActiveConfig.bSSAA;
  ret.samples = m_efb_color_texture->GetSamples();
  // EFB multiview: when stereo is rendered via VK_KHR_multiview, pipelines targeting
  // the EFB must use a multiview-compatible render pass. The actual capability check
  // happens backend-side; this flag merely propagates intent through pipeline config.
  ret.multiview = (m_efb_color_texture->GetLayers() == 2 && ret.samples == 1 &&
                   g_ActiveConfig.UseStereoMultiview()) ?
                      1u :
                      0u;
  // EFB foveation (Vulkan VR): pipelines must target the fragment-density-map render
  // pass the backend gave the EFB framebuffer. Latched, so always consistent with it.
  ret.fragment_density_map = IsEFBFoveated() ? 1u : 0u;
  if (with_coverage && HasEFBCoverage())
  {
    ret.additional_color_attachment_count = 1;
    ret.additional_color_texture_format = AbstractTextureFormat::R8;
  }
  return ret;
}

FramebufferState FramebufferManager::GetEFBCoverageFramebufferState() const
{
  FramebufferState ret = GetEFBFramebufferState(false);
  ret.color_texture_format = AbstractTextureFormat::R8;
  ret.additional_color_attachment_count = 0;
  ret.additional_color_texture_format = AbstractTextureFormat::Undefined;
  return ret;
}

MathUtil::Rectangle<int>
FramebufferManager::ConvertEFBRectangle(const MathUtil::Rectangle<int>& rc) const
{
  MathUtil::Rectangle<int> result;
  result.left = EFBToScaledX(rc.left);
  result.top = EFBToScaledY(rc.top);
  result.right = EFBToScaledX(rc.right);
  result.bottom = EFBToScaledY(rc.bottom);
  return result;
}

unsigned int FramebufferManager::GetEFBScale() const
{
  return m_efb_scale;
}

int FramebufferManager::EFBToScaledX(int x) const
{
  return x * static_cast<int>(m_efb_scale);
}

int FramebufferManager::EFBToScaledY(int y) const
{
  return y * static_cast<int>(m_efb_scale);
}

float FramebufferManager::EFBToScaledXf(float x) const
{
  return x * ((float)GetEFBWidth() / (float)EFB_WIDTH);
}

float FramebufferManager::EFBToScaledYf(float y) const
{
  return y * ((float)GetEFBHeight() / (float)EFB_HEIGHT);
}

std::tuple<u32, u32> FramebufferManager::CalculateTargetSize(int efb_scale)
{
  if (efb_scale == EFB_SCALE_AUTO_INTEGRAL)
    m_efb_scale = g_presenter->AutoIntegralScale();
  else
    m_efb_scale = efb_scale;

  const u32 max_size = g_backend_info.MaxTextureSize;
  if (max_size < EFB_WIDTH * m_efb_scale)
    m_efb_scale = max_size / EFB_WIDTH;

  u32 new_efb_width = std::max(EFB_WIDTH * static_cast<int>(m_efb_scale), 1u);
  u32 new_efb_height = std::max(EFB_HEIGHT * static_cast<int>(m_efb_scale), 1u);

  return std::make_tuple(new_efb_width, new_efb_height);
}

bool FramebufferManager::CreateEFBFramebuffer(int efb_scale)
{
  auto [width, height] = CalculateTargetSize(efb_scale);

  // Latch the EFB foveation decision once per session: cached GX pipelines embed the
  // render pass layout, so this must stay stable across EFB recreations (IR changes).
  // Only the density map *contents* (FoveationLevel) may change between recreations.
  // Opt-in via FoveateEFB: the density map forces Adreno into binned rendering, so
  // games that split the EFB pass with frequent EFB copies lose more to per-split GMEM
  // load/store than foveation saves in fragment work.
  if (!m_efb_foveated.has_value())
  {
    const bool multiview_efb =
        CalculateEFBLayers() == 2 && g_ActiveConfig.iMultisamples == 1 &&
        g_ActiveConfig.stereo_mode == StereoMode::OpenXR &&
        g_ActiveConfig.vr_use_vulkan_multiview && g_backend_info.bSupportsMultiview;
    m_efb_foveated = multiview_efb && g_backend_info.bSupportsVRFoveatedEFB &&
                     g_ActiveConfig.vr_foveation_level > 0 && g_ActiveConfig.vr_efb_foveation;
    if (g_ActiveConfig.stereo_mode == StereoMode::OpenXR &&
        g_ActiveConfig.vr_foveation_level > 0)
    {
      INFO_LOG_FMT(
          VIDEO,
          "EFB foveated rendering: {} (opt_in={} multiview_efb={} backend_support={} level={})",
          *m_efb_foveated ? "ENABLED" : "disabled", g_ActiveConfig.vr_efb_foveation,
          multiview_efb, g_backend_info.bSupportsVRFoveatedEFB,
          g_ActiveConfig.vr_foveation_level);
    }
  }

  const TextureConfig efb_color_texture_config = GetEFBColorTextureConfig(width, height);
  const TextureConfig efb_depth_texture_config = GetEFBDepthTextureConfig(width, height);

  // We need a second texture to swap with for changing pixel formats
  m_efb_color_texture = g_gfx->CreateTexture(efb_color_texture_config, "EFB color texture");
  m_efb_depth_texture = g_gfx->CreateTexture(efb_depth_texture_config, "EFB depth texture");
  m_efb_convert_color_texture =
      g_gfx->CreateTexture(efb_color_texture_config, "EFB convert color texture");
  if (!m_efb_color_texture || !m_efb_depth_texture || !m_efb_convert_color_texture)
    return false;

  m_efb_framebuffer =
      g_gfx->CreateFramebuffer(m_efb_color_texture.get(), m_efb_depth_texture.get());
  m_efb_convert_framebuffer =
      g_gfx->CreateFramebuffer(m_efb_convert_color_texture.get(), m_efb_depth_texture.get());
  if (!m_efb_framebuffer || !m_efb_convert_framebuffer)
    return false;

  INFO_LOG_FMT(VIDEO, "EFB created: {}x{}, {} layer(s), stereo_mode={}, multiview={}", width,
               height, efb_color_texture_config.layers,
               static_cast<int>(g_ActiveConfig.stereo_mode),
               GetEFBFramebufferState().multiview != 0);
  INFO_LOG_FMT(VIDEO,
               "VR passthrough at EFB creation: enabled={} (config={} stereo_openxr={} "
               "coverage_support={} sample_counts={:#x} msaa={})",
               g_ActiveConfig.VRPassthroughEnabled(), g_ActiveConfig.vr_passthrough,
               g_ActiveConfig.stereo_mode == StereoMode::OpenXR,
               g_backend_info.bSupportsVRPassthroughCoverage,
               g_backend_info.vr_passthrough_coverage_sample_counts, g_ActiveConfig.iMultisamples);
  if (g_ActiveConfig.VRPassthroughEnabled())
  {
    const TextureConfig coverage_config(
        width, height, 1, efb_color_texture_config.layers, efb_color_texture_config.samples,
        AbstractTextureFormat::R8, AbstractTextureFlag_RenderTarget,
        AbstractTextureType::Texture_2DArray);
    m_efb_coverage_texture =
        g_gfx->CreateTexture(coverage_config, "EFB passthrough coverage texture");
    if (!m_efb_coverage_texture)
      return false;

    m_efb_framebuffer_with_coverage = g_gfx->CreateFramebuffer(
        m_efb_color_texture.get(), m_efb_depth_texture.get(), {m_efb_coverage_texture.get()});
    m_efb_convert_framebuffer_with_coverage = g_gfx->CreateFramebuffer(
        m_efb_convert_color_texture.get(), m_efb_depth_texture.get(),
        {m_efb_coverage_texture.get()});
    m_efb_coverage_framebuffer =
        g_gfx->CreateFramebuffer(m_efb_coverage_texture.get(), m_efb_depth_texture.get());
    if (!m_efb_framebuffer_with_coverage || !m_efb_convert_framebuffer_with_coverage ||
        !m_efb_coverage_framebuffer)
    {
      return false;
    }
  }

  // Create resolved textures if MSAA is on
  if (g_ActiveConfig.MultisamplingEnabled())
  {
    u32 flags = 0;
    if (!g_backend_info.bSupportsPartialMultisampleResolve)
      flags |= AbstractTextureFlag_RenderTarget;
    m_efb_resolve_color_texture = g_gfx->CreateTexture(
        TextureConfig(efb_color_texture_config.width, efb_color_texture_config.height, 1,
                      efb_color_texture_config.layers, 1, efb_color_texture_config.format, flags,
                      AbstractTextureType::Texture_2DArray),
        "EFB color resolve texture");
    if (!m_efb_resolve_color_texture)
      return false;

    if (HasEFBCoverage())
    {
      m_efb_resolve_coverage_texture = g_gfx->CreateTexture(
          TextureConfig(efb_color_texture_config.width, efb_color_texture_config.height, 1,
                        efb_color_texture_config.layers, 1, AbstractTextureFormat::R8,
                        AbstractTextureFlag_RenderTarget, AbstractTextureType::Texture_2DArray),
          "EFB passthrough coverage resolve texture");
      if (!m_efb_resolve_coverage_texture)
        return false;
    }

    if (!g_backend_info.bSupportsPartialMultisampleResolve)
    {
      m_efb_color_resolve_framebuffer =
          g_gfx->CreateFramebuffer(m_efb_resolve_color_texture.get(), nullptr);
      if (!m_efb_color_resolve_framebuffer)
        return false;
    }
  }

  // We also need one to convert the D24S8 to R32F if that is being used (Adreno).
  if (g_ActiveConfig.MultisamplingEnabled() || GetEFBDepthFormat() != AbstractTextureFormat::R32F)
  {
    m_efb_depth_resolve_texture = g_gfx->CreateTexture(
        TextureConfig(efb_depth_texture_config.width, efb_depth_texture_config.height, 1,
                      efb_depth_texture_config.layers, 1, GetEFBDepthCopyFormat(),
                      AbstractTextureFlag_RenderTarget, AbstractTextureType::Texture_2DArray),
        "EFB depth resolve texture");
    if (!m_efb_depth_resolve_texture)
      return false;

    m_efb_depth_resolve_framebuffer =
        g_gfx->CreateFramebuffer(m_efb_depth_resolve_texture.get(), nullptr);
    if (!m_efb_depth_resolve_framebuffer)
      return false;
  }

  // Clear the renderable textures out.
  g_gfx->SetAndClearFramebuffer(m_efb_framebuffer.get(), {{0.0f, 0.0f, 0.0f, 0.0f}},
                                g_backend_info.bSupportsReversedDepthRange ? 1.0f : 0.0f);
  if (HasEFBCoverage())
  {
    const u32 coverage_color =
        g_ActiveConfig.vr_passthrough_remove_black_bg ? 0x00000000u : 0x00FF0000u;
    g_gfx->SetFramebuffer(m_efb_coverage_framebuffer.get());
    g_gfx->ClearRegion(m_efb_coverage_framebuffer->GetRect(), true, true, false, coverage_color, 0);
    BindEFBFramebuffer();
  }

  // Pixel Shader uses EFB scale as a constant, dirty that in case it changed
  Core::System::GetInstance().GetPixelShaderManager().Dirty();

  return true;
}

void FramebufferManager::DestroyEFBFramebuffer()
{
  DestroyDrawIdResources();
  m_efb_framebuffer.reset();
  m_efb_convert_framebuffer.reset();
  m_efb_framebuffer_with_coverage.reset();
  m_efb_convert_framebuffer_with_coverage.reset();
  m_efb_coverage_framebuffer.reset();
  m_efb_color_texture.reset();
  m_efb_convert_color_texture.reset();
  m_efb_depth_texture.reset();
  m_efb_coverage_texture.reset();
  m_efb_resolve_color_texture.reset();
  m_efb_resolve_coverage_texture.reset();
  m_efb_depth_resolve_framebuffer.reset();
  m_efb_depth_resolve_texture.reset();
}

void FramebufferManager::BindEFBFramebuffer()
{
  g_gfx->SetFramebuffer(m_efb_framebuffer.get());
}

void FramebufferManager::BindEFBFramebufferWithCoverage()
{
  g_gfx->SetFramebuffer(HasEFBCoverage() ? m_efb_framebuffer_with_coverage.get() :
                                           m_efb_framebuffer.get());
}

void FramebufferManager::BindEFBCoverageFramebuffer()
{
  ASSERT(HasEFBCoverage());
  g_gfx->SetFramebuffer(m_efb_coverage_framebuffer.get());
}

void FramebufferManager::ClearEFBForOpenXR()
{
  // Depth must be cleared to the backend's "far" value, which flips with the depth-range
  // convention: reversed-range backends (Vulkan) store far as 1.0, inverted-range ones
  // (D3D11/D3D12, and GL in VR) store it as 0.0. Hardcoding 0.0 filled the Vulkan depth
  // buffer with *near*, so every depth-tested draw of the frame failed the test and only
  // depth-test-disabled 2D/HUD content survived.
  // Far is the game's own far value, 0xFFFFFF, as ClearRegion stores it: an EFB depth copy turns
  // exactly 1.0 into 0x1000000, which wraps to 0, the near plane (Wii Sports Resort's see-through
  // Mii depth-tests against such a copy and darkened everything the game's camera did not see).
  constexpr float game_far = 16777215.0f / 16777216.0f;
  const float far_depth = g_backend_info.bSupportsReversedDepthRange ? game_far : 1.0f - game_far;
#ifdef ENABLE_VR
  VR::FrameInterpolation::RecordFullClear(far_depth);
#endif
  if (m_draw_id_frame && EnsureDrawIdResources())
  {
    // Draw-ID frame: the colour is frozen; the IDs start empty and the depth far.
    g_gfx->SetAndClearFramebuffer(m_efb_draw_id_framebuffer.get(), {0.f, 0.f, 0.f, 0.f}, far_depth);
    m_draw_id_cleared = true;
    return;
  }
  if (!HasEFBCoverage())
  {
    g_gfx->SetAndClearFramebuffer(m_efb_framebuffer.get(), {0.f, 0.f, 0.f, 0.f}, far_depth);
    return;
  }

  // Clear through the with-coverage framebuffer the frame's GX draws use, so they continue
  // this render pass. A separate coverage pass and a switch back would make a tiler store and
  // reload the whole EFB every frame. The clear color also sets coverage to 0 (unrendered).
  g_gfx->SetAndClearFramebuffer(m_efb_framebuffer_with_coverage.get(), {0.f, 0.f, 0.f, 0.f},
                                far_depth);
  if (!g_ActiveConfig.vr_passthrough_remove_black_bg &&
      !g_gfx->ClearAdditionalColorAttachments(m_efb_framebuffer_with_coverage->GetRect(),
                                              0x00FF0000u))
  {
    BindEFBCoverageFramebuffer();
    g_gfx->ClearRegion(m_efb_coverage_framebuffer->GetRect(), true, true, false, 0x00FF0000u, 0);
    BindEFBFramebufferWithCoverage();
  }
}

void FramebufferManager::BeginDrawIdFrame()
{
  m_draw_id_frame = true;
  m_draw_id_cleared = false;
}

void FramebufferManager::EndDrawIdFrame()
{
  m_draw_id_frame = false;
}

bool FramebufferManager::EnsureDrawIdResources()
{
  if (m_efb_draw_id_texture)
    return true;

  const u32 width = GetEFBWidth();
  const u32 height = GetEFBHeight();
  const u32 layers = std::min<u32>(GetEFBLayers(), static_cast<u32>(m_efb_draw_id_readback.size()));
  m_efb_draw_id_texture =
      g_gfx->CreateTexture(GetEFBColorTextureConfig(width, height), "EFB draw ID texture");
  if (!m_efb_draw_id_texture)
  {
    DestroyDrawIdResources();
    return false;
  }
  m_efb_draw_id_framebuffer =
      g_gfx->CreateFramebuffer(m_efb_draw_id_texture.get(), m_efb_depth_texture.get());
  bool ok = m_efb_draw_id_framebuffer != nullptr;
  if (HasEFBCoverage())
  {
    // The GX pipelines target the EFB's with-coverage attachment layout (GetGXPipelineConfig);
    // the draw-ID pipelines write-mask that attachment, so the coverage stays as it was.
    m_efb_draw_id_framebuffer_with_coverage = g_gfx->CreateFramebuffer(
        m_efb_draw_id_texture.get(), m_efb_depth_texture.get(), {m_efb_coverage_texture.get()});
    ok = ok && m_efb_draw_id_framebuffer_with_coverage != nullptr;
  }
  for (u32 layer = 0; layer < layers; ++layer)
  {
    m_efb_draw_id_readback[layer] = g_gfx->CreateStagingTexture(
        StagingTextureType::Readback, TextureConfig(width, height, 1, 1, 1, GetEFBColorFormat(), 0,
                                                    AbstractTextureType::Texture_2DArray));
    ok = ok && m_efb_draw_id_readback[layer] != nullptr;
  }
  if (IsEFBMultisampled())
  {
    // A readback cannot read a multisampled texture: the first sample of each texel is copied
    // into a single-sample one (a resolve would average the IDs along the edges).
    m_efb_draw_id_resolve_texture = g_gfx->CreateTexture(
        TextureConfig(width, height, 1, GetEFBLayers(), 1, GetEFBColorFormat(),
                      AbstractTextureFlag_RenderTarget, AbstractTextureType::Texture_2DArray),
        "EFB draw ID resolve texture");
    if (m_efb_draw_id_resolve_texture)
    {
      m_efb_draw_id_resolve_framebuffer =
          g_gfx->CreateFramebuffer(m_efb_draw_id_resolve_texture.get(), nullptr);
    }
    const auto shader = g_gfx->CreateShaderFromSource(
        ShaderStage::Pixel, FramebufferShaderGen::GenerateFirstSamplePixelShader(), nullptr,
        "Draw ID first sample pixel shader");
    if (shader)
    {
      AbstractPipelineConfig config = {};
      config.vertex_shader = g_shader_cache->GetTextureCopyVertexShader();
      config.geometry_shader =
          IsEFBStereo() ? g_shader_cache->GetTexcoordGeometryShader() : nullptr;
      config.pixel_shader = shader.get();
      config.rasterization_state =
          RenderState::GetNoCullRasterizationState(PrimitiveType::Triangles);
      config.depth_state = RenderState::GetNoDepthTestingDepthState();
      config.blending_state = RenderState::GetNoBlendingBlendState();
      config.framebuffer_state = RenderState::GetColorFramebufferState(GetEFBColorFormat());
      config.usage = AbstractPipelineUsage::Utility;
      m_efb_draw_id_resolve_pipeline = g_gfx->CreatePipeline(config);
    }
    ok = ok && m_efb_draw_id_resolve_texture && m_efb_draw_id_resolve_framebuffer &&
         m_efb_draw_id_resolve_pipeline;
  }
  if (!ok)
  {
    ERROR_LOG_FMT(VIDEO, "Failed to create the draw-ID pass resources");
    DestroyDrawIdResources();
    return false;
  }
  return true;
}

void FramebufferManager::DestroyDrawIdResources()
{
  m_efb_draw_id_resolve_pipeline.reset();
  m_efb_draw_id_resolve_framebuffer.reset();
  m_efb_draw_id_resolve_texture.reset();
  m_efb_draw_id_framebuffer_with_coverage.reset();
  m_efb_draw_id_framebuffer.reset();
  m_efb_draw_id_texture.reset();
  for (auto& readback : m_efb_draw_id_readback)
    readback.reset();
  m_draw_id_frame = false;
  m_draw_id_cleared = false;
  m_draw_id_readback_queued = false;
}

bool FramebufferManager::BindEFBDrawIdFramebuffer()
{
  if (!m_draw_id_frame || !EnsureDrawIdResources())
    return false;
  if (!m_draw_id_cleared)
  {
    // The frame starts from no draw (a colour clear of the game's, if it made one, also did
    // this).
    g_gfx->SetFramebuffer(m_efb_draw_id_framebuffer.get());
    g_gfx->ClearRegion(m_efb_draw_id_framebuffer->GetRect(), true, true, false, 0, 0);
    m_draw_id_cleared = true;
  }
  g_gfx->SetFramebuffer(HasEFBCoverage() ? m_efb_draw_id_framebuffer_with_coverage.get() :
                                           m_efb_draw_id_framebuffer.get());
  return true;
}

bool FramebufferManager::QueueDrawIdReadback()
{
  if (!m_efb_draw_id_texture)
    return false;
  if (!m_draw_id_cleared)
  {
    // No draw and no clear touched it this frame: it holds the last pass's IDs.
    g_gfx->SetFramebuffer(m_efb_draw_id_framebuffer.get());
    g_gfx->ClearRegion(m_efb_draw_id_framebuffer->GetRect(), true, true, false, 0, 0);
    m_draw_id_cleared = true;
  }
  AbstractTexture* source = m_efb_draw_id_texture.get();
  const MathUtil::Rectangle<int> rect = source->GetRect();
  if (IsEFBMultisampled())
  {
    g_gfx->BeginUtilityDrawing();
    m_efb_draw_id_texture->FinishedRendering();
    g_gfx->SetAndDiscardFramebuffer(m_efb_draw_id_resolve_framebuffer.get());
    g_gfx->SetPipeline(m_efb_draw_id_resolve_pipeline.get());
    g_gfx->SetTexture(0, m_efb_draw_id_texture.get());
    g_gfx->SetSamplerState(0, RenderState::GetPointSamplerState());
    g_gfx->SetViewportAndScissor(rect);
    g_gfx->Draw(0, 3);
    m_efb_draw_id_resolve_texture->FinishedRendering();
    g_gfx->EndUtilityDrawing();
    source = m_efb_draw_id_resolve_texture.get();
  }
  else
  {
    m_efb_draw_id_texture->FinishedRendering();
  }
  for (u32 layer = 0; layer < GetDrawIdReadbackLayers(); ++layer)
    m_efb_draw_id_readback[layer]->CopyFromTexture(source, rect, layer, 0, rect);
  m_draw_id_readback_queued = true;
  return true;
}

u32 FramebufferManager::GetDrawIdReadbackLayers() const
{
  if (!m_efb_draw_id_texture)
    return 0;
  return std::min<u32>(GetEFBLayers(), static_cast<u32>(m_efb_draw_id_readback.size()));
}

bool FramebufferManager::IsDrawIdReadbackReady(bool wait)
{
  if (!m_draw_id_readback_queued)
    return false;
  bool ready = true;
  for (u32 layer = 0; layer < GetDrawIdReadbackLayers(); ++layer)
  {
    AbstractStagingTexture* readback = m_efb_draw_id_readback[layer].get();
    if (wait)
    {
      readback->Flush();
      continue;
    }
    if (readback->TryFlush())
      continue;
    if (!readback->IsCopySubmitted())
      g_gfx->Flush();
    ready = false;
  }
  return ready;
}

bool FramebufferManager::MapDrawIdReadback(u32 layer, const u8** data, size_t* stride)
{
  if (!m_draw_id_readback_queued || layer >= GetDrawIdReadbackLayers())
    return false;
  AbstractStagingTexture* readback = m_efb_draw_id_readback[layer].get();
  if (!readback->Map())
    return false;
  *data = reinterpret_cast<const u8*>(readback->GetMappedPointer());
  *stride = readback->GetMappedStride();
  return true;
}

void FramebufferManager::UnmapDrawIdReadback(u32 layer)
{
  if (layer < GetDrawIdReadbackLayers())
    m_efb_draw_id_readback[layer]->Unmap();
}

AbstractTexture* FramebufferManager::ResolveEFBColorTexture(const MathUtil::Rectangle<int>& region)
{
  FlushDeferredEFBOps();

  // Return the normal EFB texture if multisampling is off.
  if (!IsEFBMultisampled())
    return m_efb_color_texture.get();

  // It's not valid to resolve an out-of-range rectangle.
  MathUtil::Rectangle<int> clamped_region = region;
  clamped_region.ClampUL(0, 0, GetEFBWidth(), GetEFBHeight());

  // Resolve to our already-created texture.
  if (g_backend_info.bSupportsPartialMultisampleResolve)
  {
    for (u32 layer = 0; layer < GetEFBLayers(); layer++)
    {
      m_efb_resolve_color_texture->ResolveFromTexture(m_efb_color_texture.get(), clamped_region,
                                                      layer, 0);
    }
  }
  else
  {
    g_gfx->BeginUtilityDrawing();
    m_efb_color_texture->FinishedRendering();
    g_gfx->SetAndDiscardFramebuffer(m_efb_color_resolve_framebuffer.get());
    g_gfx->SetPipeline(m_efb_color_resolve_pipeline.get());
    g_gfx->SetTexture(0, m_efb_color_texture.get());
    g_gfx->SetSamplerState(0, RenderState::GetPointSamplerState());
    g_gfx->SetViewportAndScissor(clamped_region);
    g_gfx->Draw(0, 3);
    m_efb_resolve_color_texture->FinishedRendering();
    g_gfx->EndUtilityDrawing();
  }
  m_efb_resolve_color_texture->FinishedRendering();
  return m_efb_resolve_color_texture.get();
}

AbstractTexture*
FramebufferManager::ResolveEFBCoverageTexture(const MathUtil::Rectangle<int>& region)
{
  FlushDeferredEFBOps();
  if (!HasEFBCoverage())
    return nullptr;
  if (!IsEFBMultisampled())
    return m_efb_coverage_texture.get();

  MathUtil::Rectangle<int> clamped_region = region;
  clamped_region.ClampUL(0, 0, GetEFBWidth(), GetEFBHeight());
  for (u32 layer = 0; layer < GetEFBLayers(); layer++)
  {
    m_efb_resolve_coverage_texture->ResolveFromTexture(m_efb_coverage_texture.get(),
                                                       clamped_region, layer, 0);
  }
  m_efb_resolve_coverage_texture->FinishedRendering();
  return m_efb_resolve_coverage_texture.get();
}

AbstractTexture* FramebufferManager::ResolveEFBDepthTexture(const MathUtil::Rectangle<int>& region,
                                                            bool force_r32f)
{
  FlushDeferredEFBOps();
  if (!IsEFBMultisampled() &&
      (!force_r32f || m_efb_depth_texture->GetFormat() == AbstractTextureFormat::D32F))
  {
    return m_efb_depth_texture.get();
  }

  // It's not valid to resolve an out-of-range rectangle.
  MathUtil::Rectangle<int> clamped_region = region;
  clamped_region.ClampUL(0, 0, GetEFBWidth(), GetEFBHeight());

  g_gfx->BeginUtilityDrawing();
  m_efb_depth_texture->FinishedRendering();
  g_gfx->SetAndDiscardFramebuffer(m_efb_depth_resolve_framebuffer.get());
  g_gfx->SetPipeline(IsEFBMultisampled() ? m_efb_depth_resolve_pipeline.get() :
                                           m_efb_depth_cache.copy_pipeline.get());
  g_gfx->SetTexture(0, m_efb_depth_texture.get());
  g_gfx->SetSamplerState(0, RenderState::GetPointSamplerState());
  g_gfx->SetViewportAndScissor(clamped_region);
  g_gfx->Draw(0, 3);
  m_efb_depth_resolve_texture->FinishedRendering();
  g_gfx->EndUtilityDrawing();

  return m_efb_depth_resolve_texture.get();
}

static bool AreInverseReinterprets(EFBReinterpretType a, EFBReinterpretType b)
{
  // RGB8 and RGBA6 are both 24 bits a pixel and the conversions between them are exact inverses
  // (6-bit values survive the RGBA8 storage), so converting there and back changes nothing.
  return (a == EFBReinterpretType::RGB8ToRGBA6 && b == EFBReinterpretType::RGBA6ToRGB8) ||
         (a == EFBReinterpretType::RGBA6ToRGB8 && b == EFBReinterpretType::RGB8ToRGBA6);
}

static bool IsCopyReinterpret(EFBReinterpretType convtype)
{
  return convtype == EFBReinterpretType::RGB8ToRGB565 ||
         convtype == EFBReinterpretType::RGBA6ToRGB565 ||
         convtype == EFBReinterpretType::RGB565ToRGB8 ||
         convtype == EFBReinterpretType::RGB565ToRGBA6;
}

bool FramebufferManager::ReinterpretPixelData(EFBReinterpretType convtype)
{
  if (!m_format_conversion_pipelines[static_cast<u32>(convtype)])
    return false;
  ++m_reinterprets_requested;

  // The conversions to and from RGB565 copy the RGBA8 values as they are. Unless the copy
  // averages the samples of a multisampled EFB, converting would change nothing.
  if (IsCopyReinterpret(convtype) && (!IsEFBMultisampled() || g_ActiveConfig.bSSAA))
  {
    ++m_reinterprets_unchanged;
    return true;
  }

  if (!g_ActiveConfig.VRSessionActive())
  {
    FlushDeferredEFBOps();
    return ReinterpretPixelDataNow(convtype);
  }

  // VR: each conversion is a full-screen pass over the stereo EFB at the internal resolution, and
  // games often change the format just before clearing the EFB, or change it back before
  // drawing. Queue it; FlushDeferredEFBOps runs it when the EFB is next used.
  if (!m_deferred_efb_ops.empty() && m_deferred_efb_ops.back().reinterpret &&
      AreInverseReinterprets(m_deferred_efb_ops.back().convtype, convtype))
  {
    m_deferred_efb_ops.pop_back();
    m_reinterprets_cancelled += 2;
    return true;
  }
  // Pokes issued before the format change are converted with the rest of the EFB.
  FlushEFBPokes();
  // As the conversion would: values read back before it would be in the old format.
  InvalidatePeekCache(true);
  ClearEFBCacheSnapshot(m_efb_color_cache);
  m_deferred_efb_ops.push_back({true, {}, convtype});
  return true;
}

bool FramebufferManager::ReinterpretPixelDataNow(EFBReinterpretType convtype)
{
  ++m_reinterprets_run[static_cast<u32>(convtype)];
#ifdef ENABLE_VR
  VR::FrameInterpolation::RecordReinterpret(convtype);
#endif

  // Draw to the secondary framebuffer.
  // We don't discard here because discarding the framebuffer also throws away the depth
  // buffer, which we want to preserve. If we find this to be hindering performance in the
  // future (e.g. on mobile/tilers), it may be worth discarding only the color buffer.
  g_gfx->BeginUtilityDrawing();
  m_efb_color_texture->FinishedRendering();
  g_gfx->SetFramebuffer(m_efb_convert_framebuffer.get());
  g_gfx->SetViewportAndScissor(m_efb_framebuffer->GetRect());
  g_gfx->SetPipeline(m_format_conversion_pipelines[static_cast<u32>(convtype)].get());
  g_gfx->SetTexture(0, m_efb_color_texture.get());
  g_gfx->Draw(0, 3);

  // And swap the framebuffers around, so we do new drawing to the converted framebuffer.
  std::swap(m_efb_color_texture, m_efb_convert_color_texture);
  std::swap(m_efb_framebuffer, m_efb_convert_framebuffer);
  std::swap(m_efb_framebuffer_with_coverage, m_efb_convert_framebuffer_with_coverage);
  g_gfx->EndUtilityDrawing();
  InvalidatePeekCache(true);
  // Every color texel was re-encoded: a color snapshot taken before would hold values of the old
  // pixel format. Depth is untouched.
  ClearEFBCacheSnapshot(m_efb_color_cache);
  return true;
}

bool FramebufferManager::CompileConversionPipelines()
{
  for (u32 i = 0; i < NUM_EFB_REINTERPRET_TYPES; i++)
  {
    EFBReinterpretType convtype = static_cast<EFBReinterpretType>(i);
    // The conversion draw targets the EFB convert framebuffer, which shares the EFB's
    // multiview-ness (they get swapped after each conversion). Under multiview the
    // pixel shader selects the source layer via gl_ViewIndex and no gl_Layer GS is used.
    const bool efb_multiview = GetEFBFramebufferState().multiview != 0;
    std::unique_ptr<AbstractShader> pixel_shader = g_gfx->CreateShaderFromSource(
        ShaderStage::Pixel,
        FramebufferShaderGen::GenerateFormatConversionShader(convtype, GetEFBSamples(),
                                                             efb_multiview),
        nullptr, fmt::format("Framebuffer conversion pixel shader {}", convtype));
    if (!pixel_shader)
      return false;

    AbstractPipelineConfig config = {};
    config.vertex_shader = g_shader_cache->GetScreenQuadVertexShader();
    config.geometry_shader = (IsEFBStereo() && !efb_multiview) ?
                                 g_shader_cache->GetTexcoordGeometryShader() :
                                 nullptr;
    config.pixel_shader = pixel_shader.get();
    config.rasterization_state = RenderState::GetNoCullRasterizationState(PrimitiveType::Triangles);
    config.depth_state = RenderState::GetNoDepthTestingDepthState();
    config.blending_state = RenderState::GetNoBlendingBlendState();
    config.framebuffer_state = GetEFBFramebufferState();
    config.usage = AbstractPipelineUsage::Utility;
    m_format_conversion_pipelines[i] = g_gfx->CreatePipeline(config);
    if (!m_format_conversion_pipelines[i])
      return false;
  }

  return true;
}

void FramebufferManager::DestroyConversionPipelines()
{
  for (auto& pipeline : m_format_conversion_pipelines)
    pipeline.reset();
}

bool FramebufferManager::IsUsingTiledEFBCache() const
{
  return m_efb_cache_tile_size > 0;
}

bool FramebufferManager::IsEFBCacheTilePresent(bool depth, u32 x, u32 y, u32* tile_index) const
{
  const EFBCacheData& data = depth ? m_efb_depth_cache : m_efb_color_cache;
  if (!IsUsingTiledEFBCache())
  {
    *tile_index = 0;
  }
  else
  {
    const u32 tile_x = x / m_efb_cache_tile_size;
    const u32 tile_y = y / m_efb_cache_tile_size;
    *tile_index = (tile_y * m_efb_cache_tile_row_stride) + tile_x;
  }
  return data.tiles[*tile_index].present;
}

MathUtil::Rectangle<int> FramebufferManager::GetEFBCacheTileRect(u32 tile_index) const
{
  if (!IsUsingTiledEFBCache())
    return MathUtil::Rectangle<int>(0, 0, EFB_WIDTH, EFB_HEIGHT);

  const u32 tile_y = tile_index / m_efb_cache_tile_row_stride;
  const u32 tile_x = tile_index % m_efb_cache_tile_row_stride;
  const u32 start_y = tile_y * m_efb_cache_tile_size;
  const u32 start_x = tile_x * m_efb_cache_tile_size;
  return MathUtil::Rectangle<int>(
      start_x, start_y, std::min(start_x + m_efb_cache_tile_size, static_cast<u32>(EFB_WIDTH)),
      std::min(start_y + m_efb_cache_tile_size, static_cast<u32>(EFB_HEIGHT)));
}

u32 FramebufferManager::PeekEFBColor(u32 x, u32 y)
{
  using VideoCommon::GPUWaitStats::EFBRead;
  VideoCommon::GPUWaitStats::ScopedReason wait_reason(VideoCommon::GPUWaitStats::Reason::EFBPeek);

  // The y coordinate here assumes upper-left origin, but the readback texture is lower-left in GL.
  if (g_backend_info.bUsesLowerLeftOrigin)
    y = EFB_HEIGHT - 1 - y;

  u32 value;
  u32 tile_index;
  const bool present = IsEFBCacheTilePresent(false, x, y, &tile_index);
  if (UseNonBlockingEFBAccess())
  {
    PeekEFBCacheNonBlocking(false, x, y, tile_index, present, &value);
    return value;
  }

  bool blocked = false;
  if (!present)
  {
    PopulateEFBCache(false, tile_index);
    blocked = true;
  }

  m_efb_color_cache.tiles[tile_index].frame_access_mask |= 1;

  if (m_efb_color_cache.needs_flush)
  {
    m_efb_color_cache.readback_texture->Flush();
    m_efb_color_cache.needs_flush = false;
    blocked = true;
  }

  m_efb_color_cache.readback_texture->ReadTexel(x, y, &value);
  VideoCommon::GPUWaitStats::RecordEFBRead(blocked ? EFBRead::Blocked : EFBRead::Fresh);
  return value;
}

float FramebufferManager::PeekEFBDepth(u32 x, u32 y)
{
  using VideoCommon::GPUWaitStats::EFBRead;
  VideoCommon::GPUWaitStats::ScopedReason wait_reason(VideoCommon::GPUWaitStats::Reason::EFBPeek);

  // The y coordinate here assumes upper-left origin, but the readback texture is lower-left in GL.
  if (g_backend_info.bUsesLowerLeftOrigin)
    y = EFB_HEIGHT - 1 - y;

  float value;
  u32 tile_index;
  const bool present = IsEFBCacheTilePresent(true, x, y, &tile_index);
  if (UseNonBlockingEFBAccess())
  {
    PeekEFBCacheNonBlocking(true, x, y, tile_index, present, &value);
    return value;
  }

  bool blocked = false;
  if (!present)
  {
    PopulateEFBCache(true, tile_index);
    blocked = true;
  }

  m_efb_depth_cache.tiles[tile_index].frame_access_mask |= 1;

  if (m_efb_depth_cache.needs_flush)
  {
    m_efb_depth_cache.readback_texture->Flush();
    m_efb_depth_cache.needs_flush = false;
    blocked = true;
  }

  m_efb_depth_cache.readback_texture->ReadTexel(x, y, &value);
  VideoCommon::GPUWaitStats::RecordEFBRead(blocked ? EFBRead::Blocked : EFBRead::Fresh);
  return value;
}

void FramebufferManager::SetEFBCacheTileSize(u32 size)
{
  if (m_efb_cache_tile_size == size)
    return;

  InvalidatePeekCache(true);
  m_efb_cache_tile_size = size;
  DestroyReadbackFramebuffer();
  if (!CreateReadbackFramebuffer())
    PanicAlertFmt("Failed to create EFB readback framebuffers");
}

void FramebufferManager::RefreshPeekCache()
{
  const bool at_sync_point = std::exchange(m_peek_cache_sync_point, false);
  if (UseNonBlockingEFBAccess())
  {
    RefreshPeekCacheNonBlocking(at_sync_point);
    return;
  }

  if (!m_efb_color_cache.needs_refresh && !m_efb_depth_cache.needs_refresh)
  {
    // The cache has already been refreshed.
    return;
  }

  bool flush_command_buffer = false;
  for (u32 i = 0; i < m_efb_color_cache.tiles.size(); i++)
  {
    if (m_efb_color_cache.tiles[i].frame_access_mask != 0 && !m_efb_color_cache.tiles[i].present)
    {
      PopulateEFBCache(false, i, true);
      flush_command_buffer = true;
    }
    if (m_efb_depth_cache.tiles[i].frame_access_mask != 0 && !m_efb_depth_cache.tiles[i].present)
    {
      PopulateEFBCache(true, i, true);
      flush_command_buffer = true;
    }
  }

  m_efb_depth_cache.needs_refresh = false;
  m_efb_color_cache.needs_refresh = false;

  if (flush_command_buffer)
  {
    g_gfx->Flush();
  }
}

void FramebufferManager::InvalidatePeekCache(bool forced)
{
  // Only the BP sync points (draw done, PE tokens) invalidate unforced, and each calls
  // RefreshPeekCache() right after: mark that refresh as one taken at a sync point.
  if (!forced)
    m_peek_cache_sync_point = true;

  if (forced || m_efb_color_cache.out_of_date)
  {
    if (m_efb_color_cache.has_active_tiles)
    {
      for (u32 i = 0; i < m_efb_color_cache.tiles.size(); i++)
      {
        m_efb_color_cache.tiles[i].present = false;
      }

      m_efb_color_cache.needs_refresh = true;
    }

    m_efb_color_cache.has_active_tiles = false;
    m_efb_color_cache.out_of_date = false;
    m_efb_color_cache.serving_skipped_refresh = false;
  }
  if (forced || m_efb_depth_cache.out_of_date)
  {
    if (m_efb_depth_cache.has_active_tiles)
    {
      for (u32 i = 0; i < m_efb_depth_cache.tiles.size(); i++)
      {
        m_efb_depth_cache.tiles[i].present = false;
      }

      m_efb_depth_cache.needs_refresh = true;
    }

    m_efb_depth_cache.has_active_tiles = false;
    m_efb_depth_cache.out_of_date = false;
    m_efb_depth_cache.serving_skipped_refresh = false;
  }
}

void FramebufferManager::FlagPeekCacheAsOutOfDate()
{
  if (m_efb_color_cache.has_active_tiles)
    m_efb_color_cache.out_of_date = true;
  if (m_efb_depth_cache.has_active_tiles)
    m_efb_depth_cache.out_of_date = true;

  if (!g_ActiveConfig.bEFBAccessDeferInvalidation)
    InvalidatePeekCache();
}

void FramebufferManager::EndOfFrame()
{
  // EFBReinterpret: what became of the format conversions, while a game changes formats.
  if (++m_reinterpret_log_frames >= 300)
  {
    if (m_reinterprets_requested != 0)
    {
      static constexpr std::array<const char*, NUM_EFB_REINTERPRET_TYPES> names = {
          "RGB8>RGB565", "RGB8>RGBA6", "RGBA6>RGB8", "RGBA6>RGB565", "RGB565>RGB8", "RGB565>RGBA6"};
      std::string run;
      for (u32 i = 0; i < NUM_EFB_REINTERPRET_TYPES; ++i)
      {
        if (m_reinterprets_run[i] != 0)
          run += fmt::format(" {} {}", names[i], m_reinterprets_run[i]);
      }
      INFO_LOG_FMT(VIDEO,
                   "EFBReinterpret: {} format changes in {} frames | unchanged data {}, dropped by "
                   "a clear {}, cancelled by the reverse change {} | run:{}",
                   m_reinterprets_requested, m_reinterpret_log_frames, m_reinterprets_unchanged,
                   m_reinterprets_dropped, m_reinterprets_cancelled, run.empty() ? " none" : run);
    }
    m_reinterprets_requested = 0;
    m_reinterprets_run = {};
    m_reinterprets_unchanged = 0;
    m_reinterprets_dropped = 0;
    m_reinterprets_cancelled = 0;
    m_reinterpret_log_frames = 0;
  }

  for (u32 i = 0; i < m_efb_color_cache.tiles.size(); i++)
  {
    m_efb_color_cache.tiles[i].frame_access_mask <<= 1;
    m_efb_depth_cache.tiles[i].frame_access_mask <<= 1;
    // Snapshot data of a tile nobody read for 8 frames is too old to ever answer a peek.
    if (m_efb_color_cache.tiles[i].frame_access_mask == 0)
      m_efb_color_cache.snapshot_tiles[i] = 0;
    if (m_efb_depth_cache.tiles[i].frame_access_mask == 0)
      m_efb_depth_cache.snapshot_tiles[i] = 0;
  }
  m_efb_cache_frame++;

  VideoCommon::GPUWaitStats::OnFrameEnd();
}

bool FramebufferManager::CompileReadbackPipelines()
{
  AbstractPipelineConfig config = {};
  config.vertex_shader = g_shader_cache->GetTextureCopyVertexShader();
  config.geometry_shader = IsEFBStereo() ? g_shader_cache->GetTexcoordGeometryShader() : nullptr;
  config.pixel_shader = g_shader_cache->GetTextureCopyPixelShader();
  config.rasterization_state = RenderState::GetNoCullRasterizationState(PrimitiveType::Triangles);
  config.depth_state = RenderState::GetNoDepthTestingDepthState();
  config.blending_state = RenderState::GetNoBlendingBlendState();
  config.framebuffer_state = RenderState::GetColorFramebufferState(GetEFBColorFormat());
  config.usage = AbstractPipelineUsage::Utility;
  m_efb_color_cache.copy_pipeline = g_gfx->CreatePipeline(config);
  if (!m_efb_color_cache.copy_pipeline)
    return false;

  // same for depth, except different format
  config.framebuffer_state.color_texture_format = GetEFBDepthCopyFormat();
  m_efb_depth_cache.copy_pipeline = g_gfx->CreatePipeline(config);
  if (!m_efb_depth_cache.copy_pipeline)
    return false;

  if (IsEFBMultisampled())
  {
    auto depth_resolve_shader = g_gfx->CreateShaderFromSource(
        ShaderStage::Pixel, FramebufferShaderGen::GenerateResolveDepthPixelShader(GetEFBSamples()),
        nullptr, "Depth resolve pixel shader");
    if (!depth_resolve_shader)
      return false;

    config.pixel_shader = depth_resolve_shader.get();
    m_efb_depth_resolve_pipeline = g_gfx->CreatePipeline(config);
    if (!m_efb_depth_resolve_pipeline)
      return false;

    if (!g_backend_info.bSupportsPartialMultisampleResolve)
    {
      config.framebuffer_state.color_texture_format = GetEFBColorFormat();
      auto color_resolve_shader = g_gfx->CreateShaderFromSource(
          ShaderStage::Pixel,
          FramebufferShaderGen::GenerateResolveColorPixelShader(GetEFBSamples()), nullptr,
          "Color resolve pixel shader");
      if (!color_resolve_shader)
        return false;

      config.pixel_shader = color_resolve_shader.get();
      m_efb_color_resolve_pipeline = g_gfx->CreatePipeline(config);
      if (!m_efb_color_resolve_pipeline)
        return false;
    }
  }

  // EFB restore pipeline
  auto restore_shader = g_gfx->CreateShaderFromSource(
      ShaderStage::Pixel, FramebufferShaderGen::GenerateEFBRestorePixelShader(), nullptr,
      "EFB restore pixel shader");
  if (!restore_shader)
    return false;

  config.depth_state = RenderState::GetAlwaysWriteDepthState();
  config.framebuffer_state = GetEFBFramebufferState();
  config.framebuffer_state.per_sample_shading = false;
  config.geometry_shader = (IsEFBStereo() && !config.framebuffer_state.multiview) ?
                               g_shader_cache->GetTexcoordGeometryShader() :
                               nullptr;
  config.vertex_shader = g_shader_cache->GetScreenQuadVertexShader();
  config.pixel_shader = restore_shader.get();
  m_efb_restore_pipeline = g_gfx->CreatePipeline(config);
  if (!m_efb_restore_pipeline)
    return false;

  if (HasEFBCoverage())
  {
    config.depth_state = RenderState::GetNoDepthTestingDepthState();
    config.framebuffer_state = GetEFBCoverageFramebufferState();
    config.framebuffer_state.per_sample_shading = false;
    config.geometry_shader = (IsEFBStereo() && !config.framebuffer_state.multiview) ?
                                 g_shader_cache->GetTexcoordGeometryShader() :
                                 nullptr;
    auto coverage_restore_shader = g_gfx->CreateShaderFromSource(
        ShaderStage::Pixel,
        FramebufferShaderGen::GenerateEFBCoverageRestorePixelShader(
            config.framebuffer_state.multiview != 0),
        nullptr, "EFB passthrough coverage restore pixel shader");
    if (!coverage_restore_shader)
      return false;
    config.pixel_shader = coverage_restore_shader.get();
    m_efb_coverage_restore_pipeline = g_gfx->CreatePipeline(config);
    if (!m_efb_coverage_restore_pipeline)
      return false;
  }

  return true;
}

void FramebufferManager::DestroyReadbackPipelines()
{
  m_efb_depth_resolve_pipeline.reset();
  m_efb_depth_cache.copy_pipeline.reset();
  m_efb_color_cache.copy_pipeline.reset();
  m_efb_restore_pipeline.reset();
  m_efb_coverage_restore_pipeline.reset();
}

bool FramebufferManager::CreateReadbackFramebuffer()
{
  if (GetEFBScale() != 1)
  {
    // One layer per EFB layer: with a stereo EFB the copy pipeline's geometry shader writes every
    // layer, and a write past the last layer lands in whatever memory follows the texture (on
    // Adreno, the start of another texture). The readback only reads layer 0.
    const TextureConfig color_config(IsUsingTiledEFBCache() ? m_efb_cache_tile_size : EFB_WIDTH,
                                     IsUsingTiledEFBCache() ? m_efb_cache_tile_size : EFB_HEIGHT, 1,
                                     GetEFBLayers(), 1, GetEFBColorFormat(),
                                     AbstractTextureFlag_RenderTarget,
                                     AbstractTextureType::Texture_2DArray);
    m_efb_color_cache.texture = g_gfx->CreateTexture(color_config, "EFB color cache");
    if (!m_efb_color_cache.texture)
      return false;

    m_efb_color_cache.framebuffer =
        g_gfx->CreateFramebuffer(m_efb_color_cache.texture.get(), nullptr);
    if (!m_efb_color_cache.framebuffer)
      return false;
  }

  // Since we can't partially copy from a depth buffer directly to the staging texture in D3D, we
  // use an intermediate buffer to avoid copying the whole texture.
  if (!g_backend_info.bSupportsDepthReadback ||
      (IsUsingTiledEFBCache() && !g_backend_info.bSupportsPartialDepthCopies) ||
      !AbstractTexture::IsCompatibleDepthAndColorFormats(m_efb_depth_texture->GetFormat(),
                                                         GetEFBDepthCopyFormat()) ||
      GetEFBScale() != 1)
  {
    const TextureConfig depth_config(IsUsingTiledEFBCache() ? m_efb_cache_tile_size : EFB_WIDTH,
                                     IsUsingTiledEFBCache() ? m_efb_cache_tile_size : EFB_HEIGHT, 1,
                                     GetEFBLayers(), 1, GetEFBDepthCopyFormat(),
                                     AbstractTextureFlag_RenderTarget,
                                     AbstractTextureType::Texture_2DArray);
    m_efb_depth_cache.texture = g_gfx->CreateTexture(depth_config, "EFB depth cache");
    if (!m_efb_depth_cache.texture)
      return false;

    m_efb_depth_cache.framebuffer =
        g_gfx->CreateFramebuffer(m_efb_depth_cache.texture.get(), nullptr);
    if (!m_efb_depth_cache.framebuffer)
      return false;
  }

  // Staging texture use the full EFB dimensions, as this is the buffer for the whole cache.
  m_efb_color_cache.readback_texture =
      g_gfx->CreateStagingTexture(StagingTextureType::Mutable,
                                  TextureConfig(EFB_WIDTH, EFB_HEIGHT, 1, 1, 1, GetEFBColorFormat(),
                                                0, AbstractTextureType::Texture_2DArray));
  m_efb_depth_cache.readback_texture = g_gfx->CreateStagingTexture(
      StagingTextureType::Mutable,
      TextureConfig(EFB_WIDTH, EFB_HEIGHT, 1, 1, 1, GetEFBDepthCopyFormat(), 0,
                    AbstractTextureType::Texture_2DArray));
  if (!m_efb_color_cache.readback_texture || !m_efb_depth_cache.readback_texture)
    return false;

  u32 total_tiles = 1;
  if (IsUsingTiledEFBCache())
  {
    const u32 tiles_wide = ((EFB_WIDTH + (m_efb_cache_tile_size - 1)) / m_efb_cache_tile_size);
    const u32 tiles_high = ((EFB_HEIGHT + (m_efb_cache_tile_size - 1)) / m_efb_cache_tile_size);
    total_tiles = tiles_wide * tiles_high;
    m_efb_cache_tile_row_stride = tiles_wide;
  }
  else
  {
    m_efb_cache_tile_row_stride = 1;
  }

  m_efb_color_cache.tiles.resize(total_tiles);
  std::ranges::fill(m_efb_color_cache.tiles, EFBCacheTile{false, 0});
  m_efb_depth_cache.tiles.resize(total_tiles);
  std::ranges::fill(m_efb_depth_cache.tiles, EFBCacheTile{false, 0});
  for (EFBCacheData* data : {&m_efb_color_cache, &m_efb_depth_cache})
  {
    // The snapshot itself is allocated on first use (non-blocking EFB access only).
    data->snapshot.clear();
    data->snapshot_tiles.assign(total_tiles, u8{0});
    data->snapshot_tile_time_us.assign(total_tiles, 0);
    data->populated_tiles.assign(total_tiles, false);
    data->serving_skipped_refresh = false;
  }

  return true;
}

void FramebufferManager::DestroyReadbackFramebuffer()
{
  auto DestroyCache = [](EFBCacheData& data) {
    data.readback_texture.reset();
    data.framebuffer.reset();
    data.texture.reset();
    data.needs_refresh = false;
    data.has_active_tiles = false;
    ClearEFBCacheSnapshot(data);
  };
  DestroyCache(m_efb_color_cache);
  DestroyCache(m_efb_depth_cache);
}

void FramebufferManager::PopulateEFBCache(bool depth, u32 tile_index, bool async)
{
  FlushEFBPokes();
  g_vertex_manager->OnCPUEFBAccess();

  // Force the path through the intermediate texture, as we can't do an image copy from a depth
  // buffer directly to a staging texture (must be the whole resource).
  const bool force_intermediate_copy =
      depth && (!g_backend_info.bSupportsDepthReadback ||
                (!g_backend_info.bSupportsPartialDepthCopies && IsUsingTiledEFBCache()) ||
                !AbstractTexture::IsCompatibleDepthAndColorFormats(m_efb_depth_texture->GetFormat(),
                                                                   GetEFBDepthCopyFormat()));

  // Issue a copy from framebuffer -> copy texture if we have >1xIR or MSAA on.
  EFBCacheData& data = depth ? m_efb_depth_cache : m_efb_color_cache;
  const MathUtil::Rectangle<int> rect = GetEFBCacheTileRect(tile_index);
  const MathUtil::Rectangle<int> native_rect = ConvertEFBRectangle(rect);
  AbstractTexture* src_texture =
      depth ? ResolveEFBDepthTexture(native_rect) : ResolveEFBColorTexture(native_rect);
  if (GetEFBScale() != 1 || force_intermediate_copy)
  {
    // Downsample from internal resolution to 1x.
    // TODO: This won't produce correct results at IRs above 2x. More samples are required.
    // This is the same issue as with EFB copies.
    g_gfx->BeginUtilityDrawing();
    src_texture->FinishedRendering();

    const float rcp_src_width = 1.0f / m_efb_framebuffer->GetWidth();
    const float rcp_src_height = 1.0f / m_efb_framebuffer->GetHeight();
    const std::array<float, 4> uniforms = {
        {native_rect.left * rcp_src_width, native_rect.top * rcp_src_height,
         native_rect.GetWidth() * rcp_src_width, native_rect.GetHeight() * rcp_src_height}};
    g_vertex_manager->UploadUtilityUniforms(&uniforms, sizeof(uniforms));

    // Viewport will not be TILE_SIZExTILE_SIZE for the last row of tiles, assuming a tile size of
    // 64, because 528 is not evenly divisible by 64.
    g_gfx->SetAndDiscardFramebuffer(data.framebuffer.get());
    g_gfx->SetViewportAndScissor(MathUtil::Rectangle<int>(0, 0, rect.GetWidth(), rect.GetHeight()));
    g_gfx->SetPipeline(data.copy_pipeline.get());
    g_gfx->SetTexture(0, src_texture);
    g_gfx->SetSamplerState(0, depth ? RenderState::GetPointSamplerState() :
                                      RenderState::GetLinearSamplerState());
    g_gfx->Draw(0, 3);

    // Copy from EFB or copy texture to staging texture.
    // No need to call FinishedRendering() here because CopyFromTexture() transitions.
    data.readback_texture->CopyFromTexture(
        data.texture.get(), MathUtil::Rectangle<int>(0, 0, rect.GetWidth(), rect.GetHeight()), 0, 0,
        rect);

    g_gfx->EndUtilityDrawing();
  }
  else
  {
    data.readback_texture->CopyFromTexture(src_texture, rect, 0, 0, rect);
  }

  VideoCommon::GPUWaitStats::RecordEFBPopulate();
  if (m_efb_nonblocking)
    data.populated_tiles[tile_index] = true;

  // Wait until the copy is complete.
  if (!async)
  {
    data.readback_texture->Flush();
    data.needs_flush = false;
    // The wait covered every copy recorded before this one as well.
    if (m_efb_nonblocking)
      PromoteReadback(data);
  }
  else
  {
    // The readback in flight is aged from its oldest copy (see CanQueueReadback).
    if (m_efb_nonblocking && !data.needs_flush)
      data.pending_frame = m_efb_cache_frame;
    data.needs_flush = true;
  }
  data.has_active_tiles = true;
  data.out_of_date = false;
  data.tiles[tile_index].present = true;
}

bool FramebufferManager::UseNonBlockingEFBAccess()
{
  const bool enabled = g_ActiveConfig.VRSessionActive() && g_ActiveConfig.vr_nonblocking_efb_access;
  if (enabled != m_efb_nonblocking)
  {
    m_efb_nonblocking = enabled;
    for (EFBCacheData* data : {&m_efb_color_cache, &m_efb_depth_cache})
    {
      ClearEFBCacheSnapshot(*data);
      if (!enabled)
      {
        // About 1.35 MB per cache; only non-blocking reads use it.
        data->snapshot.clear();
        data->snapshot.shrink_to_fit();
      }
    }
  }
  return enabled;
}

bool FramebufferManager::FlushReadback(EFBCacheData& data, bool allow_blocking)
{
  if (!data.needs_flush)
    return true;

  if (!data.readback_texture->TryFlush())
  {
    if (!allow_blocking)
      return false;
    data.readback_texture->Flush();
  }
  data.needs_flush = false;
  PromoteReadback(data);
  return true;
}

void FramebufferManager::PromoteReadback(EFBCacheData& data)
{
  // Called with readback_texture flushed, so ReadTexels() does not wait.
  const size_t texel_size = data.readback_texture->GetTexelSize();
  const size_t snapshot_size = EFB_WIDTH * EFB_HEIGHT * texel_size;
  if (data.snapshot.size() != snapshot_size)
    data.snapshot.assign(snapshot_size, u8{0});
  const u32 snapshot_stride = static_cast<u32>(EFB_WIDTH * texel_size);
  const u64 now_us = Common::Timer::NowUs();
  for (u32 i = 0; i < data.populated_tiles.size(); i++)
  {
    if (!data.populated_tiles[i])
      continue;

    const MathUtil::Rectangle<int> rect = GetEFBCacheTileRect(i);
    u8* const dst =
        data.snapshot.data() +
        (static_cast<size_t>(rect.top) * EFB_WIDTH + static_cast<size_t>(rect.left)) * texel_size;
    data.readback_texture->ReadTexels(rect, dst, snapshot_stride);
    data.snapshot_tiles[i] = 1;
    data.snapshot_tile_time_us[i] = now_us;
    data.populated_tiles[i] = false;
  }
}

bool FramebufferManager::CanQueueReadback(EFBCacheData& data)
{
  // A staging texture only tracks its newest copy, so every copy recorded on top of one in flight
  // pushes its completion further out. Allow that within a frame, so each sync point still gets
  // its own copy, but not on top of a readback recorded in an earlier frame: the GPU is then that
  // far behind, and piling on could keep TryFlush() from ever succeeding.
  return FlushReadback(data, false) || data.pending_frame == m_efb_cache_frame;
}

bool FramebufferManager::IsSnapshotUsable(const EFBCacheData& data, u32 tile_index) const
{
  return data.snapshot_tiles[tile_index] != 0 &&
         Common::Timer::NowUs() - data.snapshot_tile_time_us[tile_index] < MAX_EFB_SNAPSHOT_AGE_US;
}

void FramebufferManager::ClearEFBCacheSnapshot(EFBCacheData& data)
{
  std::ranges::fill(data.snapshot_tiles, u8{0});
  std::fill(data.populated_tiles.begin(), data.populated_tiles.end(), false);
  data.serving_skipped_refresh = false;
}

void FramebufferManager::ReadSnapshotTexel(const EFBCacheData& data, u32 x, u32 y, void* out_ptr)
{
  const size_t texel_size = data.readback_texture->GetTexelSize();
  std::memcpy(out_ptr, data.snapshot.data() + (static_cast<size_t>(y) * EFB_WIDTH + x) * texel_size,
              texel_size);
}

// A CPU EFB read that does not wait for a readback still in flight on the GPU: it answers from the
// snapshot of the last completed one instead. It still blocks when there is no snapshot (first
// read of a tile, or one older than MAX_EFB_SNAPSHOT_AGE_US) and for a tile the cache does not
// hold at all: that tile was drawn to since the last sync point (or never read), and the game may
// be reading back what it just drew, so it gets the current value as always. x/y are in readback
// texture space.
void FramebufferManager::PeekEFBCacheNonBlocking(bool depth, u32 x, u32 y, u32 tile_index,
                                                 bool present, void* out_ptr)
{
  using VideoCommon::GPUWaitStats::EFBRead;
  EFBCacheData& data = depth ? m_efb_depth_cache : m_efb_color_cache;
  data.tiles[tile_index].frame_access_mask |= 1;

  EFBRead outcome;
  bool from_snapshot = false;
  if (present)
  {
    if (FlushReadback(data, false))
    {
      outcome = data.serving_skipped_refresh ? EFBRead::Stale : EFBRead::Fresh;
    }
    else if (IsSnapshotUsable(data, tile_index))
    {
      // Reading readback_texture now would wait for the copy in flight. When that copy does not
      // cover this tile, the snapshot holds the same data as the texture.
      from_snapshot = true;
      outcome = (data.populated_tiles[tile_index] || data.serving_skipped_refresh) ?
                    EFBRead::Stale :
                    EFBRead::Fresh;
    }
    else
    {
      FlushReadback(data, true);
      outcome = EFBRead::Blocked;
    }
  }
  else
  {
    PopulateEFBCache(depth, tile_index);
    outcome = EFBRead::Blocked;
  }

  if (from_snapshot)
    ReadSnapshotTexel(data, x, y, out_ptr);
  else
    data.readback_texture->ReadTexel(x, y, out_ptr);
  VideoCommon::GPUWaitStats::RecordEFBRead(outcome);
}

void FramebufferManager::PokeEFBCacheNonBlocking(EFBCacheData& data, u32 x, u32 y, u32 tile_index,
                                                 bool present, const void* in_ptr)
{
  // Writing into readback_texture while a copy is in flight would wait for it, and a snapshot of
  // the tile would be overwritten by that older copy when it is promoted. Pokes are rare, so drop
  // the tile from the cache and the snapshot instead: the next read copies it again (blocking)
  // and sees the poke, which PopulateEFBCache flushes to the EFB first.
  if (present && FlushReadback(data, false))
  {
    data.readback_texture->WriteTexel(x, y, in_ptr);
    return;
  }
  data.tiles[tile_index].present = false;
  data.populated_tiles[tile_index] = false;
  data.snapshot_tiles[tile_index] = 0;
}

void FramebufferManager::RefreshPeekCacheNonBlocking(bool at_sync_point)
{
  bool flush_command_buffer = false;

  {
    // TryFlush() only waits on backends that cannot query a copy's completion.
    VideoCommon::GPUWaitStats::ScopedReason wait_reason(VideoCommon::GPUWaitStats::Reason::EFBPeek);
    for (const bool depth : {false, true})
    {
      EFBCacheData& data = depth ? m_efb_depth_cache : m_efb_color_cache;
      // Promote whatever finished here, at an idle moment, rather than inside a read.
      FlushReadback(data, false);

      // The FIFO-idle call lands anywhere in a frame's draw stream: a copy taken there could put
      // a half-drawn frame into the snapshot. Leave it to the next sync point (or read).
      if (!data.needs_refresh || !at_sync_point)
        continue;
      data.needs_refresh = false;

      if (!CanQueueReadback(data))
      {
        SkipEFBCacheRefresh(data);
        continue;
      }

      for (u32 i = 0; i < data.tiles.size(); i++)
      {
        if (data.tiles[i].frame_access_mask != 0 && !data.tiles[i].present)
        {
          PopulateEFBCache(depth, i, true);
          flush_command_buffer = true;
        }
      }
    }
  }

  if (flush_command_buffer)
    g_gfx->Flush();
}

void FramebufferManager::SkipEFBCacheRefresh(EFBCacheData& data)
{
  // This sync point's EFB is not copied: an older sync point's readback is still in flight (see
  // CanQueueReadback), and waiting for it is the stall this mode exists to remove. Keep answering
  // from that readback, whose tiles count as present again, and flag the cache out of date so the
  // next sync point refreshes it even if nothing is drawn before then.
  for (u32 i = 0; i < data.tiles.size(); i++)
  {
    if (data.populated_tiles[i])
      data.tiles[i].present = true;
  }
  data.has_active_tiles = true;
  data.out_of_date = true;
  data.serving_skipped_refresh = true;
}

void FramebufferManager::ClearEFB(const MathUtil::Rectangle<int>& rc, bool color_enable,
                                  bool alpha_enable, bool z_enable, u32 color, u32 z,
                                  PixelFormat pixel_format, bool from_texture_copy)
{
  DeferredEFBClear clear{rc, color_enable, alpha_enable, z_enable, color, z, pixel_format};
  clear.from_texture_copy = from_texture_copy;
  // Between an XFB copy and the next frame's first draw a VR clear is pending, and it overwrites
  // every EFB attachment. A game clear issued there (typically the XFB copy's own clear, a
  // full-screen masked draw at high IR) is only observable if the EFB is used before that draw,
  // so hold it back; FlushDeferredEFBOps runs it on the paths that do use the EFB.
  if (m_vr_efb_clear_pending && WillRunVRClearEFB())
  {
    // Pokes issued before the clear still land before it.
    FlushEFBPokes();
    FlagPeekCacheAsOutOfDate();
    m_deferred_efb_ops.push_back({false, clear, {}});
    return;
  }

  // Queued format conversions run before the clear, unless it overwrites every colour value they
  // would produce: colour and alpha (forced on in formats without alpha) over the whole EFB.
  const bool alpha_written = alpha_enable || pixel_format == PixelFormat::RGB565_Z16 ||
                             pixel_format == PixelFormat::RGB8_Z24 ||
                             pixel_format == PixelFormat::Z24;
  const bool overwrites_color = color_enable && alpha_written && rc.left <= 0 && rc.top <= 0 &&
                                rc.right >= static_cast<int>(EFB_WIDTH) &&
                                rc.bottom >= static_cast<int>(EFB_HEIGHT);
  const bool only_reinterprets = std::ranges::all_of(
      m_deferred_efb_ops, [](const DeferredEFBOp& op) { return op.reinterpret; });
  if (overwrites_color && only_reinterprets)
  {
    m_reinterprets_dropped += static_cast<u32>(m_deferred_efb_ops.size());
    m_deferred_efb_ops.clear();
  }
  FlushDeferredEFBOps();
  ClearEFBNow(clear);
}

void FramebufferManager::ClearEFBNow(const DeferredEFBClear& clear)
{
  const MathUtil::Rectangle<int>& rc = clear.rc;
  bool color_enable = clear.color_enable;
  bool alpha_enable = clear.alpha_enable;
  const bool z_enable = clear.z_enable;
  u32 color = clear.color;
  const u32 z = clear.z;
  const PixelFormat pixel_format = clear.pixel_format;

  FlushEFBPokes();
  FlagPeekCacheAsOutOfDate();

  // Native -> EFB coordinates
  MathUtil::Rectangle<int> target_rc = ConvertEFBRectangle(rc);
  target_rc = g_gfx->ConvertFramebufferRectangle(target_rc, m_efb_framebuffer.get());
  target_rc.ClampUL(0, 0, m_efb_framebuffer->GetWidth(), m_efb_framebuffer->GetHeight());
  const bool writes_visual_color = color_enable;

  // Determine whether the EFB has an alpha channel. If it doesn't, we can clear the alpha
  // channel to 0xFF.
  // On backends that don't allow masking Alpha clears, this allows us to use the fast path
  // almost all the time
  if (pixel_format == PixelFormat::RGB565_Z16 || pixel_format == PixelFormat::RGB8_Z24 ||
      pixel_format == PixelFormat::Z24)
  {
    // Force alpha writes, and clear the alpha channel.
    alpha_enable = true;
    color &= 0x00FFFFFF;
  }

#ifdef ENABLE_VR
  VR::FrameInterpolation::RecordClear(target_rc, color_enable, alpha_enable, z_enable, color, z,
                                      rc.left <= 0 && rc.top <= 0 &&
                                          rc.right >= static_cast<int>(EFB_WIDTH) &&
                                          rc.bottom >= static_cast<int>(EFB_HEIGHT));
#endif

  if (m_draw_id_frame && EnsureDrawIdResources())
  {
    // Draw-ID frame: a colour clear hides the draws before it, so it clears their IDs (the EFB
    // colour is frozen); the depth clear applies as usual through the shared attachment.
    g_gfx->SetFramebuffer(m_efb_draw_id_framebuffer.get());
    g_gfx->ClearRegion(target_rc, color_enable, color_enable, z_enable, 0, z);
    return;
  }

  // Coverage is independent of guest EFB alpha. Game color clears cover their region;
  // depth-only and alpha-only clears leave coverage unchanged. With Remove Black EFB
  // Clears enabled, (near-)black color clears mark their region as unrendered instead,
  // so menus and skyless scenes (games clear fullscreen to black every frame) reveal
  // the passthrough. The low 3 bits per channel are ignored — they are lost to
  // RGBA6/RGB565 quantization anyway.
  // A black clear made by a copy to a texture leaves the coverage as it is. Such a clear readies
  // the EFB for a pass whose picture is copied out, and the game then draws its frame again,
  // often from a copy made before the clear, which keeps the coverage (VertexManagerBase: 2D
  // draws of EFB copies). Wii Sports Resort draws its player alone on black that way, and its
  // whole frame became the camera feed. The frame's background is the XFB copy's clear.
  const bool has_coverage = HasEFBCoverage();
  const bool black_clear = g_ActiveConfig.vr_passthrough_remove_black_clears &&
                           (color & 0x00F8F8F8u) == 0;
  const bool keeps_coverage = black_clear && clear.from_texture_copy && writes_visual_color;
  const u32 coverage_color = black_clear ? 0x00000000u : 0x00FF0000u;

  // Fast route: keep the whole clear inside the shared with-coverage render pass.
  // ClearRegion's in-pass paths clear every color attachment (the coverage attachment
  // gets the game color); the coverage attachment is then rewritten in-pass with its
  // real value. Only all-or-nothing color masks qualify — partial masks would take
  // ClearRegion's quad fallback, whose pipelines target the single-attachment layout
  // (as can MSAA on drivers with broken attachment clears, so MSAA keeps the old path).
  if (has_coverage && !keeps_coverage && color_enable == alpha_enable &&
      !g_ActiveConfig.MultisamplingEnabled())
  {
    BindEFBFramebufferWithCoverage();
    g_gfx->ClearRegion(target_rc, color_enable, alpha_enable, z_enable, color, z);
    if (writes_visual_color && !g_gfx->ClearAdditionalColorAttachments(target_rc, coverage_color))
    {
      // Unexpected on coverage-capable backends — restore correctness the slow way.
      BindEFBCoverageFramebuffer();
      g_gfx->ClearRegion(target_rc, true, true, false, coverage_color, 0);
      BindEFBFramebufferWithCoverage();
    }
    return;
  }
  // A clear that keeps the coverage stays in that render pass too, when the backend can clear
  // the EFB's own attachments alone.
  if (has_coverage && keeps_coverage && color_enable == alpha_enable &&
      !g_ActiveConfig.MultisamplingEnabled())
  {
    BindEFBFramebufferWithCoverage();
    if (g_gfx->ClearRegionKeepingAdditionalAttachments(target_rc, color_enable, z_enable, color, z))
      return;
  }

  BindEFBFramebuffer();
  g_gfx->ClearRegion(target_rc, color_enable, alpha_enable, z_enable, color, z);

  if (has_coverage && writes_visual_color && !keeps_coverage)
  {
    BindEFBCoverageFramebuffer();
    g_gfx->ClearRegion(target_rc, true, true, false, coverage_color, 0);
  }
  // Leave the framebuffer the next GX draw will use bound, avoiding one more switch.
  if (has_coverage)
    BindEFBFramebufferWithCoverage();
  else
    BindEFBFramebuffer();
}

bool FramebufferManager::CompileClearPipelines()
{
  auto vertex_shader = g_gfx->CreateShaderFromSource(
      ShaderStage::Vertex, FramebufferShaderGen::GenerateClearVertexShader(), nullptr,
      "Clear vertex shader");
  if (!vertex_shader)
    return false;

  AbstractPipelineConfig config;
  config.vertex_format = nullptr;
  config.vertex_shader = vertex_shader.get();
  config.framebuffer_state = GetEFBFramebufferState();
  // A multiview render pass already broadcasts the draw to both views; a gl_Layer-writing
  // GS is illegal there (and unnecessary — the clear writes the same values to both eyes).
  config.geometry_shader = (IsEFBStereo() && !config.framebuffer_state.multiview) ?
                               g_shader_cache->GetColorGeometryShader() :
                               nullptr;
  config.pixel_shader = g_shader_cache->GetColorPixelShader();
  config.rasterization_state = RenderState::GetNoCullRasterizationState(PrimitiveType::Triangles);
  config.depth_state = RenderState::GetAlwaysWriteDepthState();
  config.blending_state = RenderState::GetNoBlendingBlendState();
  config.usage = AbstractPipelineUsage::Utility;

  for (u32 color_enable = 0; color_enable < 2; color_enable++)
  {
    config.blending_state.color_update = color_enable != 0;
    for (u32 alpha_enable = 0; alpha_enable < 2; alpha_enable++)
    {
      config.blending_state.alpha_update = alpha_enable != 0;
      for (u32 depth_enable = 0; depth_enable < 2; depth_enable++)
      {
        config.depth_state.test_enable = depth_enable != 0;
        config.depth_state.update_enable = depth_enable != 0;

        m_clear_pipelines[color_enable][alpha_enable][depth_enable] = g_gfx->CreatePipeline(config);
        if (!m_clear_pipelines[color_enable][alpha_enable][depth_enable])
          return false;
      }
    }
  }

  return true;
}

void FramebufferManager::DestroyClearPipelines()
{
  for (u32 color_enable = 0; color_enable < 2; color_enable++)
  {
    for (u32 alpha_enable = 0; alpha_enable < 2; alpha_enable++)
    {
      for (u32 depth_enable = 0; depth_enable < 2; depth_enable++)
      {
        m_clear_pipelines[color_enable][alpha_enable][depth_enable].reset();
      }
    }
  }
}

AbstractPipeline* FramebufferManager::GetClearPipeline(bool colorEnable, bool alphaEnable,
                                                       bool zEnable) const
{
  return m_clear_pipelines[colorEnable][alphaEnable][zEnable].get();
}

void FramebufferManager::PokeEFBColor(u32 x, u32 y, u32 color)
{
  // A poke lands after every clear and format conversion issued before it.
  FlushDeferredEFBOps();

  // Flush if we exceeded the number of vertices per batch.
  if ((m_color_poke_vertices.size() + 6) > MAX_POKE_VERTICES)
    FlushEFBPokes();

  CreatePokeVertices(&m_color_poke_vertices, x, y, 0.0f, color);

  // See comment above for reasoning for lower-left coordinates.
  if (g_backend_info.bUsesLowerLeftOrigin)
    y = EFB_HEIGHT - 1 - y;

  // Update the peek cache if it's valid, since we know the color of the pixel now.
  u32 tile_index;
  const bool present = IsEFBCacheTilePresent(false, x, y, &tile_index);
  if (UseNonBlockingEFBAccess())
  {
    PokeEFBCacheNonBlocking(m_efb_color_cache, x, y, tile_index, present, &color);
  }
  else if (present)
  {
    VideoCommon::GPUWaitStats::ScopedReason wait_reason(VideoCommon::GPUWaitStats::Reason::EFBPeek);
    m_efb_color_cache.readback_texture->WriteTexel(x, y, &color);
  }
}

void FramebufferManager::PokeEFBDepth(u32 x, u32 y, float depth)
{
  FlushDeferredEFBOps();

  // Flush if we exceeded the number of vertices per batch.
  if ((m_depth_poke_vertices.size() + 6) > MAX_POKE_VERTICES)
    FlushEFBPokes();

  CreatePokeVertices(&m_depth_poke_vertices, x, y, depth, 0);

  // See comment above for reasoning for lower-left coordinates.
  if (g_backend_info.bUsesLowerLeftOrigin)
    y = EFB_HEIGHT - 1 - y;

  // Update the peek cache if it's valid, since we know the color of the pixel now.
  u32 tile_index;
  const bool present = IsEFBCacheTilePresent(true, x, y, &tile_index);
  if (UseNonBlockingEFBAccess())
  {
    PokeEFBCacheNonBlocking(m_efb_depth_cache, x, y, tile_index, present, &depth);
  }
  else if (present)
  {
    VideoCommon::GPUWaitStats::ScopedReason wait_reason(VideoCommon::GPUWaitStats::Reason::EFBPeek);
    m_efb_depth_cache.readback_texture->WriteTexel(x, y, &depth);
  }
}

void FramebufferManager::CreatePokeVertices(std::vector<EFBPokeVertex>* destination_list, u32 x,
                                            u32 y, float z, u32 color)
{
  const float cs_pixel_width = 1.0f / EFB_WIDTH * 2.0f;
  const float cs_pixel_height = 1.0f / EFB_HEIGHT * 2.0f;
  if (g_backend_info.bSupportsLargePoints)
  {
    // GPU will expand the point to a quad.
    const float cs_x = (static_cast<float>(x) + 0.5f) * cs_pixel_width - 1.0f;
    const float cs_y = 1.0f - (static_cast<float>(y) + 0.5f) * cs_pixel_height;
    const float point_size = static_cast<float>(GetEFBScale());
    destination_list->push_back({{cs_x, cs_y, z, point_size}, color});
    return;
  }

  // Generate quad from the single point (clip-space coordinates).
  const float x1 = static_cast<float>(x) * cs_pixel_width - 1.0f;
  const float y1 = 1.0f - static_cast<float>(y) * cs_pixel_height;
  const float x2 = x1 + cs_pixel_width;
  const float y2 = y1 - cs_pixel_height;
  destination_list->push_back({{x1, y1, z, 1.0f}, color});
  destination_list->push_back({{x2, y1, z, 1.0f}, color});
  destination_list->push_back({{x1, y2, z, 1.0f}, color});
  destination_list->push_back({{x1, y2, z, 1.0f}, color});
  destination_list->push_back({{x2, y1, z, 1.0f}, color});
  destination_list->push_back({{x2, y2, z, 1.0f}, color});
}

void FramebufferManager::FlushEFBPokes()
{
#ifdef ENABLE_VR
  // Pixels the CPU wrote are not replayed: the frame cannot be drawn again.
  if (!m_color_poke_vertices.empty() || !m_depth_poke_vertices.empty())
    VR::FrameInterpolation::MarkFrameUnsafe(VR::FrameInterpolation::UnsafeReason::EFBPoke);
#endif
  if (!m_color_poke_vertices.empty())
  {
    BindEFBFramebuffer();
    DrawPokeVertices(m_color_poke_vertices.data(), static_cast<u32>(m_color_poke_vertices.size()),
                     m_color_poke_pipeline.get());
    if (m_coverage_poke_pipeline)
    {
      BindEFBCoverageFramebuffer();
      DrawPokeVertices(m_color_poke_vertices.data(),
                       static_cast<u32>(m_color_poke_vertices.size()),
                       m_coverage_poke_pipeline.get());
      BindEFBFramebuffer();
    }
    m_color_poke_vertices.clear();
  }

  if (!m_depth_poke_vertices.empty())
  {
    BindEFBFramebuffer();
    DrawPokeVertices(m_depth_poke_vertices.data(), static_cast<u32>(m_depth_poke_vertices.size()),
                     m_depth_poke_pipeline.get());
    m_depth_poke_vertices.clear();
  }
}

void FramebufferManager::DrawPokeVertices(const EFBPokeVertex* vertices, u32 vertex_count,
                                          const AbstractPipeline* pipeline)
{
  // Copy to vertex buffer.
  g_gfx->BeginUtilityDrawing();
  u32 base_vertex, base_index;
  g_vertex_manager->UploadUtilityVertices(vertices, sizeof(EFBPokeVertex),
                                          static_cast<u32>(vertex_count), nullptr, 0, &base_vertex,
                                          &base_index);

  // Now we can draw.
  g_gfx->SetViewportAndScissor(m_efb_framebuffer->GetRect());
  g_gfx->SetPipeline(pipeline);
  g_gfx->Draw(base_vertex, vertex_count);
  g_gfx->EndUtilityDrawing();
}

bool FramebufferManager::CompilePokePipelines()
{
  PortableVertexDeclaration vtx_decl = {};
  vtx_decl.position.enable = true;
  vtx_decl.position.type = ComponentFormat::Float;
  vtx_decl.position.components = 4;
  vtx_decl.position.integer = false;
  vtx_decl.position.offset = offsetof(EFBPokeVertex, position);
  vtx_decl.colors[0].enable = true;
  vtx_decl.colors[0].type = ComponentFormat::UByte;
  vtx_decl.colors[0].components = 4;
  vtx_decl.colors[0].integer = false;
  vtx_decl.colors[0].offset = offsetof(EFBPokeVertex, color);
  vtx_decl.stride = sizeof(EFBPokeVertex);

  m_poke_vertex_format = g_gfx->CreateNativeVertexFormat(vtx_decl);
  if (!m_poke_vertex_format)
    return false;

  auto poke_vertex_shader = g_gfx->CreateShaderFromSource(
      ShaderStage::Vertex, FramebufferShaderGen::GenerateEFBPokeVertexShader(), nullptr,
      "EFB poke vertex shader");
  if (!poke_vertex_shader)
    return false;

  AbstractPipelineConfig config = {};
  config.vertex_format = m_poke_vertex_format.get();
  config.vertex_shader = poke_vertex_shader.get();
  config.framebuffer_state = GetEFBFramebufferState();
  // As with the clear pipelines: no gl_Layer GS inside a multiview render pass.
  config.geometry_shader = (IsEFBStereo() && !config.framebuffer_state.multiview) ?
                               g_shader_cache->GetColorGeometryShader() :
                               nullptr;
  config.pixel_shader = g_shader_cache->GetColorPixelShader();
  config.rasterization_state = RenderState::GetNoCullRasterizationState(
      g_backend_info.bSupportsLargePoints ? PrimitiveType::Points : PrimitiveType::Triangles);
  config.depth_state = RenderState::GetNoDepthTestingDepthState();
  config.blending_state = RenderState::GetNoBlendingBlendState();
  config.usage = AbstractPipelineUsage::Utility;
  m_color_poke_pipeline = g_gfx->CreatePipeline(config);
  if (!m_color_poke_pipeline)
    return false;

  if (HasEFBCoverage())
  {
    auto coverage_shader = g_gfx->CreateShaderFromSource(
        ShaderStage::Pixel,
        "FRAGMENT_OUTPUT_LOCATION(0) out float4 ocol0;\n"
        "void main() { ocol0 = float4(1.0, 0.0, 0.0, 1.0); }\n",
        nullptr, "EFB passthrough coverage poke pixel shader");
    if (!coverage_shader)
      return false;
    config.framebuffer_state = GetEFBCoverageFramebufferState();
    config.pixel_shader = coverage_shader.get();
    m_coverage_poke_pipeline = g_gfx->CreatePipeline(config);
    if (!m_coverage_poke_pipeline)
      return false;
  }

  // Turn off color writes, depth writes on for depth pokes.
  config.framebuffer_state = GetEFBFramebufferState();
  config.pixel_shader = g_shader_cache->GetColorPixelShader();
  config.depth_state = RenderState::GetAlwaysWriteDepthState();
  config.blending_state = RenderState::GetNoColorWriteBlendState();
  m_depth_poke_pipeline = g_gfx->CreatePipeline(config);
  if (!m_depth_poke_pipeline)
    return false;

  return true;
}

void FramebufferManager::DestroyPokePipelines()
{
  m_depth_poke_pipeline.reset();
  m_color_poke_pipeline.reset();
  m_coverage_poke_pipeline.reset();
  m_poke_vertex_format.reset();
}

void FramebufferManager::DoState(PointerWrap& p)
{
  FlushDeferredEFBOps();
  FlushEFBPokes();
  // A loaded state is another moment of the game: never answer a read with data from before it.
  if (p.IsReadMode())
  {
    ClearEFBCacheSnapshot(m_efb_color_cache);
    ClearEFBCacheSnapshot(m_efb_depth_cache);
    // The draw-ID pass of this frame, if any, is meaningless across the load.
    m_draw_id_frame = false;
  }
  p.Do(m_prev_efb_format);

  bool save_efb_state = Config::Get(Config::GFX_SAVE_TEXTURE_CACHE_TO_STATE);
  p.Do(save_efb_state);
  if (!save_efb_state)
    return;

  if (p.IsWriteMode() || p.IsMeasureMode())
    DoSaveState(p);
  else
    DoLoadState(p);
}

void FramebufferManager::DoSaveState(PointerWrap& p)
{
  // For multisampling, we need to resolve first before we can save.
  // This won't be bit-exact when loading, which could cause interesting rendering side-effects for
  // a frame. But whatever, MSAA doesn't exactly behave that well anyway.
  AbstractTexture* color_texture = ResolveEFBColorTexture(m_efb_color_texture->GetRect());
  AbstractTexture* depth_texture = ResolveEFBDepthTexture(m_efb_depth_texture->GetRect(), true);

  // We don't want to save these as rendertarget textures, just the data itself when deserializing.
  const TextureConfig color_texture_config(
      color_texture->GetWidth(), color_texture->GetHeight(), color_texture->GetLevels(),
      color_texture->GetLayers(), 1, GetEFBColorFormat(), 0, AbstractTextureType::Texture_2DArray);
  g_texture_cache->SerializeTexture(color_texture, color_texture_config, p);

  const TextureConfig depth_texture_config(depth_texture->GetWidth(), depth_texture->GetHeight(),
                                           depth_texture->GetLevels(), depth_texture->GetLayers(),
                                           1, GetEFBDepthCopyFormat(), 0,
                                           AbstractTextureType::Texture_2DArray);
  g_texture_cache->SerializeTexture(depth_texture, depth_texture_config, p);

  bool has_coverage = HasEFBCoverage();
  p.Do(has_coverage);
  if (has_coverage)
  {
    AbstractTexture* coverage_texture =
        ResolveEFBCoverageTexture(m_efb_coverage_texture->GetRect());
    const TextureConfig coverage_texture_config(
        coverage_texture->GetWidth(), coverage_texture->GetHeight(),
        coverage_texture->GetLevels(), coverage_texture->GetLayers(), 1,
        AbstractTextureFormat::R8, 0, AbstractTextureType::Texture_2DArray);
    g_texture_cache->SerializeTexture(coverage_texture, coverage_texture_config, p);
  }
}

void FramebufferManager::DoLoadState(PointerWrap& p)
{
  // Invalidate any peek cache tiles.
  InvalidatePeekCache(true);

  // Deserialize the color and depth textures. This could fail.
  auto color_tex = g_texture_cache->DeserializeTexture(p);
  auto depth_tex = g_texture_cache->DeserializeTexture(p);
  bool has_saved_coverage = false;
  p.Do(has_saved_coverage);
  std::optional<TextureCacheBase::TexPoolEntry> coverage_tex;
  if (has_saved_coverage)
    coverage_tex = g_texture_cache->DeserializeTexture(p);

  // If the stereo mode is different in the save state, throw it away.
  if (!color_tex || !depth_tex ||
      color_tex->texture->GetLayers() != m_efb_color_texture->GetLayers())
  {
    WARN_LOG_FMT(VIDEO, "Failed to deserialize EFB contents. Clearing instead.");
    g_gfx->SetAndClearFramebuffer(m_efb_framebuffer.get(), {{0.0f, 0.0f, 0.0f, 0.0f}},
                                  g_backend_info.bSupportsReversedDepthRange ? 1.0f : 0.0f);
    if (HasEFBCoverage())
    {
      BindEFBCoverageFramebuffer();
      g_gfx->ClearRegion(m_efb_coverage_framebuffer->GetRect(), true, true, false, 0x00FF0000u, 0);
      BindEFBFramebuffer();
    }
    return;
  }

  // Size differences are okay here, since the linear filtering will downscale/upscale it.
  // Depth buffer is always point sampled, since we don't want to interpolate depth values.
  const bool rescale = color_tex->texture->GetWidth() != m_efb_color_texture->GetWidth() ||
                       color_tex->texture->GetHeight() != m_efb_color_texture->GetHeight();

  // Draw the deserialized textures over the EFB.
  g_gfx->BeginUtilityDrawing();
  g_gfx->SetAndDiscardFramebuffer(m_efb_framebuffer.get());
  g_gfx->SetViewportAndScissor(m_efb_framebuffer->GetRect());
  g_gfx->SetPipeline(m_efb_restore_pipeline.get());
  g_gfx->SetTexture(0, color_tex->texture.get());
  g_gfx->SetTexture(1, depth_tex->texture.get());
  g_gfx->SetSamplerState(0, rescale ? RenderState::GetLinearSamplerState() :
                                      RenderState::GetPointSamplerState());
  g_gfx->SetSamplerState(1, RenderState::GetPointSamplerState());
  g_gfx->Draw(0, 3);

  if (HasEFBCoverage())
  {
    const bool valid_coverage =
        coverage_tex &&
        coverage_tex->texture->GetLayers() == m_efb_coverage_texture->GetLayers();
    if (valid_coverage)
    {
      const bool rescale_coverage =
          coverage_tex->texture->GetWidth() != m_efb_coverage_texture->GetWidth() ||
          coverage_tex->texture->GetHeight() != m_efb_coverage_texture->GetHeight();
      BindEFBCoverageFramebuffer();
      g_gfx->SetViewportAndScissor(m_efb_coverage_framebuffer->GetRect());
      g_gfx->SetPipeline(m_efb_coverage_restore_pipeline.get());
      g_gfx->SetTexture(0, coverage_tex->texture.get());
      g_gfx->SetSamplerState(0, rescale_coverage ? RenderState::GetLinearSamplerState() :
                                                   RenderState::GetPointSamplerState());
      g_gfx->Draw(0, 3);
    }
    else
    {
      BindEFBCoverageFramebuffer();
      g_gfx->ClearRegion(m_efb_coverage_framebuffer->GetRect(), true, true, false, 0x00FF0000u, 0);
    }
    BindEFBFramebuffer();
  }
  g_gfx->EndUtilityDrawing();
}
