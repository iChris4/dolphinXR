// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/FrameInterpolation.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "Common/CommonPaths.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/Timer.h"
#include "Core/System.h"
#include "VideoCommon/AbstractFramebuffer.h"
#include "VideoCommon/AbstractGfx.h"
#include "VideoCommon/AbstractPipeline.h"
#include "VideoCommon/AbstractTexture.h"
#include "VideoCommon/ConstantManager.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/FramebufferManager.h"
#include "VideoCommon/FreeLookCamera.h"
#include "VideoCommon/GeometryShaderManager.h"
#include "VideoCommon/NativeVertexFormat.h"
#include "VideoCommon/Present.h"
#include "VideoCommon/RenderState.h"
#include "VideoCommon/TextureCacheBase.h"
#include "VideoCommon/VR/FrameInterpolationMath.h"
#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VertexManagerBase.h"
#include "VideoCommon/VertexShaderManager.h"
#include "VideoCommon/VideoConfig.h"

namespace VR::FrameInterpolation
{
namespace
{
// A frame with more draws than this is not replayed (the records would cost more than the frame).
constexpr size_t MAX_RECORDED_DRAWS = 16384;
// Two seals closer than this belong to one picture made of several XFB copies.
constexpr u64 MIN_SEAL_INTERVAL_US = 4000;
constexpr u64 LOG_INTERVAL_US = 1'000'000;

// A vertex constant block as the frame uploaded it.
using VSBlock = VertexShaderConstants;

// How a replay draws a draw between the previous frame and this one.
enum class Blend : u8
{
  // As in this frame: no partner in the previous frame, or a cut.
  None,
  // One matrix: its position (and normal) matrix blended as rotation, stretch and translation.
  Rigid,
  // A matrix palette: the rows of the matrices its vertices use, blended coefficient by
  // coefficient.
  Palette,
};

// A GX draw as RenderDrawCall issued it. Its vertices, indices and constant blocks stay in the
// backend's stream buffers (retention); its textures are kept by holding their cache entries.
struct RetainedDraw
{
  const AbstractPipeline* pipeline = nullptr;
  u32 base_vertex = 0;
  u32 base_index = 0;
  u32 num_indices = 0;
  u32 vertex_stride = 0;
  // GPU addresses of the constant blocks by slot: pixel, vertex, custom pixel, geometry.
  std::array<u64, 4> constants{};
  // The vertex block's contents (Frame::vs_blocks).
  u32 vs_block = 0;
  float units_per_meter = 0.0f;
  GeometryShaderConstants gs{};
  AbstractGfx::ViewportAndScissor viewport{};
  u8 texture_mask = 0;
  u8 per_eye_mask = 0;
  std::array<RcTcacheEntry, 8> textures;
  std::array<SamplerState, 8> samplers{};

  // Interpolation. Identity across frames, the matrices of a palette draw (bit i: the matrix at
  // row i), the one-matrix transform and the prediction of the next frame's.
  u64 combined_id = 0;
  u64 geometry_id = 0;
  u64 stable_id = 0;
  u64 rows_mask = 0;
  bool interpolable = false;
  Affine transform{};
  Affine predicted{};
  bool has_prediction = false;
  // From the partner in the previous frame to this draw.
  Blend blend = Blend::None;
  AffinePair position_pair{};
  AffinePair normal_pair{};
  bool normal_blend = false;
  u32 previous_vs_block = 0;
};

struct RetainedClear
{
  MathUtil::Rectangle<int> rect;
  bool color = false;
  bool alpha = false;
  bool z = false;
  u32 color_value = 0;
  u32 z_value = 0;
};

enum class CommandKind : u8
{
  Draw,
  Clear,
  FullClear,
  // index: the EFBReinterpretType.
  Reinterpret,
  // index: Frame::copies.
  Copy,
};

struct Command
{
  CommandKind kind;
  u32 index;
};

// An EFB copy to a texture during the frame. A replay makes it from its own EFB, into a texture
// of its own that the later draws sample in place of the game's copy (bloom, blur, reflections
// follow the blended scene).
struct RetainedCopy
{
  const AbstractPipeline* pipeline = nullptr;
  std::vector<u8> uniforms;
  bool linear_filter = false;
  bool is_depth = false;
  MathUtil::Rectangle<int> resolve_rect;
  // The game's copy (a lookup key only: never dereferenced) and its texture's configuration.
  const AbstractTexture* destination = nullptr;
  TextureConfig config;
};

// The XFB copy pass that ends the frame (TextureCacheBase::CopyEFBToCacheEntry).
struct XFBCopyPass
{
  const AbstractPipeline* pipeline = nullptr;
  std::vector<u8> uniforms;
  bool linear_filter = false;
  MathUtil::Rectangle<int> resolve_rect;
  TextureConfig config;
  // The game's copy, for the debug dump.
  RcTcacheEntry entry;
};

struct Frame
{
  std::vector<Command> commands;
  std::vector<RetainedDraw> draws;
  std::vector<RetainedClear> clears;
  std::vector<RetainedCopy> copies;
  std::vector<VSBlock> vs_blocks;
  // The previous frame's vertex blocks the palette blends read.
  std::vector<VSBlock> previous_vs_blocks;
  // Debug dumps: the game's XFB copy of the previous frame.
  RcTcacheEntry previous_xfb_entry;
  u64 last_vs_address = 0;
  float full_clear_depth = 0.0f;
  // Replays start at the last command that clears the whole EFB: the draws before it are hidden.
  u32 first_command = 0;
  std::optional<XFBCopyPass> xfb;
  u32 xfb_copies = 0;
  UnsafeReason unsafe = UnsafeReason::None;
  OpenXRManager::RigSnapshot rig{};
  // The previous frame's rig (a Camera Anchor moves with the scene: it is blended too).
  OpenXRManager::RigSnapshot previous_rig{};
  u64 sequence = 0;
  // Its draws were paired with the frame sealed before it.
  bool continuous = false;
  u32 matched = 0;
  u32 blended = 0;
  u32 wrap_cuts = 0;

  void Reset()
  {
    commands.clear();
    draws.clear();
    clears.clear();
    copies.clear();
    vs_blocks.clear();
    previous_vs_blocks.clear();
    previous_xfb_entry.reset();
    last_vs_address = 0;
    full_clear_depth = 0.0f;
    first_command = 0;
    xfb.reset();
    xfb_copies = 0;
    unsafe = UnsafeReason::None;
    rig = {};
    previous_rig = {};
    sequence = 0;
    continuous = false;
    matched = 0;
    blended = 0;
    wrap_cuts = 0;
  }
};

// The textures a replay renders into: the EFB's layout, and the XFB copy's.
struct ReplayTargets
{
  std::unique_ptr<AbstractTexture> color;
  std::unique_ptr<AbstractTexture> depth;
  std::unique_ptr<AbstractFramebuffer> framebuffer;
  // The second colour texture a pixel format conversion writes, as the EFB's convert texture.
  std::unique_ptr<AbstractTexture> convert_color;
  std::unique_ptr<AbstractFramebuffer> convert_framebuffer;
  std::unique_ptr<AbstractTexture> resolve;
  std::unique_ptr<AbstractTexture> xfb;
  std::unique_ptr<AbstractFramebuffer> xfb_framebuffer;
  // The replay's EFB copies, in the frame's order.
  struct CopyTarget
  {
    std::unique_ptr<AbstractTexture> texture;
    std::unique_ptr<AbstractFramebuffer> framebuffer;
  };
  std::vector<CopyTarget> copies;

  void Reset()
  {
    copies.clear();
    xfb_framebuffer.reset();
    xfb.reset();
    resolve.reset();
    convert_framebuffer.reset();
    convert_color.reset();
    framebuffer.reset();
    depth.reset();
    color.reset();
  }
};

// Eye rows of a replay for one world scale (GeometryShaderManager::VREyeRows' projection part).
struct EyeRowSet
{
  float units_per_meter = 0.0f;
  std::array<std::array<float, 4>, 4> game_projection{};
  std::array<std::array<float, 4>, 2> game_z{};
  std::array<std::array<float, 4>, 4> tracked_projection{};
  std::array<std::array<float, 4>, 2> tracked_z{};
};

struct Stats
{
  u64 window_start_us = 0;
  u32 sealed = 0;
  u32 unsafe = 0;
  std::array<u32, static_cast<size_t>(UnsafeReason::Count)> unsafe_reasons{};
  u32 replays = 0;
  u32 replays_failed = 0;
  u32 requests_unserved = 0;
  u32 gpu_busy = 0;
  u32 drops = 0;
  double encode_us = 0.0;
  double encode_us_max = 0.0;
  size_t draws = 0;
  size_t clears = 0;
  // Draws that could be blended, paired with a draw of the previous frame, and blended.
  u64 interpolable = 0;
  u64 matched = 0;
  u64 blended = 0;
  u64 wrap_cuts = 0;
  double weight_sum = 0.0;
  float weight_min = 1.0f;
  float weight_max = 0.0f;
  double match_us = 0.0;
  // Timing diagnostics: time between seals, the seal's offset from its boundary (> 0: late), and
  // replays that found the frame fully shown (weight clamped at 1).
  double seal_interval_min = 1e12;
  double seal_interval_max = 0.0;
  double seal_offset_min = 1e12;
  double seal_offset_max = -1e12;
  u32 held_at_one = 0;
  // Encode phases: the frame's draws, the XFB pass, the eye blit and submit (max over the window).
  double draws_us = 0.0, xfb_us = 0.0, submit_us = 0.0;
  double draws_us_max = 0.0, submit_us_max = 0.0;
  u64 vs_uploads = 0, gs_uploads = 0;
};

struct State
{
  // Frame interpolation is on and possible (config, backend, session).
  bool active = false;
  const char* inactive_reason = nullptr;
  // Self-test (no OpenXR session, dump requested): each sealed frame is drawn again with its own
  // geometry shader blocks, not published, and saved next to the game's frame. The two images must
  // match: it checks the recording, the retained buffers and the replay without a headset.
  bool self_test = false;
  bool self_test_pending = false;
  u64 last_self_test_dump_us = 0;
  // A frame is being recorded (from the seal before it).
  bool recording = false;
  bool emulation_running = true;
  bool sealed_valid = false;
  std::array<Frame, 2> frames;
  Frame* recording_frame = &frames[0];
  Frame* sealed_frame = &frames[1];
  u64 sequence = 0;
  u64 last_seal_us = 0;
  ReplayTargets targets;
  PlaybackClock clock;
  Stats stats;
  u64 last_dump_us = 0;
  u32 dump_index = 0;
  // The GPU work of the last two replays. One replay may still be drawing when the next one is
  // queued: the GPU draws the game's frames between replays, so a replay often finishes after the
  // next headset frame's request although the GPU keeps up. A replay is not queued while the GPU
  // has not drawn the one before the last (the headset then shows the last image again), or the
  // video thread would wait for the eye images and slow the game down.
  std::array<u64, 2> replay_gpu_work{};
  // GPU overload: when the GPU cannot draw a replay per headset frame, the headset shows the
  // game's frames for a while (doubling while it lasts), then replays are tried again. Requests,
  // those that found the GPU busy, and the video thread's time in replays, in the current
  // one-second window. A runtime may block the image release until the GPU catches up (SteamVR
  // on D3D12): the replays then take the video thread's time instead of finding the GPU busy.
  u64 backoff_until_us = 0;
  u64 backoff_us = 0;
  u64 overload_window_start_us = 0;
  u32 overload_window_requests = 0;
  u32 overload_window_busy = 0;
  u64 overload_window_replay_us = 0;
};

State s_state;

const char* ComputeInactiveReason(bool* self_test)
{
  *self_test = false;
  if (!g_ActiveConfig.vr_frame_interpolation)
    return "off";
  const bool session = g_openxr && g_openxr->IsSessionRunning() && g_openxr->GetSwapchain();
  if (!session && g_ActiveConfig.vr_frame_interpolation_dump)
  {
    *self_test = true;
  }
  else
  {
    if (g_ActiveConfig.stereo_mode != StereoMode::OpenXR || g_ActiveConfig.vr_flat_screen)
      return "not in VR stereo";
    if (!session)
      return "no OpenXR session";
    if (!g_openxr->IsFrameThreadActive())
      return "no XR pacing thread";
  }
  if (!g_vertex_manager || !g_vertex_manager->SupportsFrameRetention())
    return "this video backend cannot keep frames (D3D12 only)";
  if (!g_framebuffer_manager || g_framebuffer_manager->HasEFBCoverage())
    return "passthrough coverage is not replayed yet";
  if (g_framebuffer_manager->IsEFBMultisampled() &&
      !g_backend_info.bSupportsPartialMultisampleResolve)
  {
    return "multisampling without partial resolves";
  }
  auto& system = Core::System::GetInstance();
  if (system.IsDualCoreMode() && system.GetFifo().UseDeterministicGPUThread())
    return "deterministic GPU thread";
  return nullptr;
}

void UpdateAvailability()
{
  State& s = s_state;
  if (!g_openxr)
    return;
  g_openxr->SetReplayAvailable(s.active && !s.self_test && s.sealed_valid &&
                              s.emulation_running &&
                              Common::Timer::NowUs() >= s.backoff_until_us);
}

void ResetFrames()
{
  State& s = s_state;
  s.recording_frame->Reset();
  s.sealed_frame->Reset();
  s.sealed_valid = false;
}

void BeginRecording()
{
  State& s = s_state;
  s.recording_frame->Reset();
  s.recording = true;
  g_vertex_manager->MarkRetainedFrameStart();
  // The first draw uploads every constant block again, inside the frame's retained data.
  VertexManagerBase::InvalidateConstants();
}

void StopRecording()
{
  State& s = s_state;
  s.recording = false;
  ResetFrames();
  s.clock.Reset();
  // A new scene (a savestate, another game) gets its own chance: no GPU overload backoff.
  s.backoff_until_us = 0;
  s.backoff_us = 0;
  if (g_vertex_manager)
    g_vertex_manager->ClearRetainedFrames();
  UpdateAvailability();
}

void UpdateActive()
{
  State& s = s_state;
  bool self_test = false;
  const char* reason = ComputeInactiveReason(&self_test);
  const bool active = reason == nullptr;
  if (active != s.active || self_test != s.self_test || (!active && reason != s.inactive_reason))
  {
    if (active)
      INFO_LOG_FMT(OPENXR, "VR frame interpolation: on{}.", self_test ? " (self-test)" : "");
    else if (s.active || g_ActiveConfig.vr_frame_interpolation)
      INFO_LOG_FMT(OPENXR, "VR frame interpolation: inactive ({}).", reason);
  }
  s.inactive_reason = reason;
  if (self_test != s.self_test)
  {
    s.self_test = self_test;
    s.self_test_pending = false;
    UpdateAvailability();
  }
  if (active == s.active)
    return;
  s.active = active;
  if (!active)
    StopRecording();
}

void MarkUnsafe(Frame& frame, UnsafeReason reason)
{
  if (frame.unsafe == UnsafeReason::None)
    frame.unsafe = reason;
}

void LogStats()
{
  State& s = s_state;
  Stats& st = s.stats;
  const u64 now = Common::Timer::NowUs();
  if (st.window_start_us == 0)
  {
    st.window_start_us = now;
    return;
  }
  if (now - st.window_start_us < LOG_INTERVAL_US)
    return;

  if (g_ActiveConfig.vr_frame_interpolation_log && s.active)
  {
    std::string unsafe_reasons;
    for (size_t i = 1; i < st.unsafe_reasons.size(); ++i)
    {
      if (st.unsafe_reasons[i] != 0)
      {
        unsafe_reasons += fmt::format(" {}={}", GetUnsafeReasonName(static_cast<UnsafeReason>(i)),
                                      st.unsafe_reasons[i]);
      }
    }
    const std::array<u32, 3> retained =
        g_vertex_manager ? g_vertex_manager->GetRetainedBytes() : std::array<u32, 3>{};
    const double frames = std::max<u32>(st.sealed, 1);
    INFO_LOG_FMT(
        OPENXR,
        "XRInterp: sealed={} unsafe={}{} | replays={} failed={} unserved={} gpu_busy={} | "
        "weight avg={:.2f} min={:.2f} max={:.2f} | per frame: draws={} clears={} "
        "interpolable={:.0f} matched={:.0f} blended={:.0f} wrap cuts={} match={:.3f}ms | "
        "encode avg={:.2f}ms max={:.2f}ms | retained KiB vtx={} idx={} ubo={} | drops={} | "
        "seal interval min={:.1f} max={:.1f}ms, seal-boundary min={:.1f} max={:.1f}ms, "
        "period={:.2f}ms, held at 1={} | phases avg draws={:.2f} xfb={:.2f} submit={:.2f}ms, "
        "max draws={:.2f} submit={:.2f}ms | uploads per replay vs={:.0f} gs={:.0f}",
        st.sealed, st.unsafe, unsafe_reasons, st.replays, st.replays_failed, st.requests_unserved,
        st.gpu_busy, st.replays ? st.weight_sum / st.replays : 0.0,
        st.replays ? st.weight_min : 0.0f, st.weight_max, st.draws, st.clears,
        st.interpolable / frames, st.matched / frames, st.blended / frames, st.wrap_cuts,
        st.match_us / frames / 1000.0, st.replays ? st.encode_us / st.replays / 1000.0 : 0.0,
        st.encode_us_max / 1000.0, retained[0] / 1024, retained[1] / 1024, retained[2] / 1024,
        st.drops, st.seal_interval_min / 1000.0, st.seal_interval_max / 1000.0,
        st.seal_offset_min / 1000.0, st.seal_offset_max / 1000.0, s.clock.GetPeriodUs() / 1000.0,
        st.held_at_one, st.replays ? st.draws_us / st.replays / 1000.0 : 0.0,
        st.replays ? st.xfb_us / st.replays / 1000.0 : 0.0,
        st.replays ? st.submit_us / st.replays / 1000.0 : 0.0, st.draws_us_max / 1000.0,
        st.submit_us_max / 1000.0,
        st.replays ? static_cast<double>(st.vs_uploads) / st.replays : 0.0,
        st.replays ? static_cast<double>(st.gs_uploads) / st.replays : 0.0);
  }
  st = {};
  st.window_start_us = now;
}

// ---- Replay ----

const EyeRowSet& GetEyeRows(std::vector<EyeRowSet>& cache, float units_per_meter,
                            const std::array<XREyeView, 2>& rendered,
                            const OpenXRManager::RigSnapshot& rig)
{
  for (const EyeRowSet& rows : cache)
  {
    if (std::abs(rows.units_per_meter - units_per_meter) <= 0.0001f)
      return rows;
  }
  EyeRowSet& rows = cache.emplace_back();
  rows.units_per_meter = units_per_meter;
  g_openxr->GetReplayEyeProjectionRows(rendered, rig, units_per_meter, true, rows.game_projection,
                                       rows.game_z);
  // As GeometryShaderManager::GetVREyeRows: Free Look moves the game camera's rows.
  if (g_freelook_camera.IsActive())
  {
    const Common::Matrix44 view = g_freelook_camera.GetView();
    const auto transform = [&view](std::array<float, 4>& row) {
      const std::array<float, 4> src = row;
      for (int c = 0; c < 4; ++c)
      {
        row[c] = src[0] * view.data[c] + src[1] * view.data[4 + c] + src[2] * view.data[8 + c] +
                 src[3] * view.data[12 + c];
      }
    };
    for (auto& row : rows.game_projection)
      transform(row);
    for (auto& row : rows.game_z)
      transform(row);
  }
  g_openxr->GetReplayEyeProjectionRows(rendered, rig, units_per_meter, false,
                                       rows.tracked_projection, rows.tracked_z);
  return rows;
}

// The pose-dependent part of a draw's geometry shader block (GeometryShaderManager::SetConstants):
// the game camera's rows for the immersive route, the tracked rows for the screen and head-locked
// routes. The native route and the per-eye fullscreen one (its rows carry offsets) keep theirs.
void ApplyEyeRows(GeometryShaderConstants& gs, const EyeRowSet& rows)
{
  const float route = gs.stereoparams[3];
  if (route == 0.0f || route == GeometryShaderManager::VR_STEREO_FULLSCREEN_PER_EYE)
    return;
  const bool game_camera = route > 0.5f && route < 1.5f;
  const auto& projection = game_camera ? rows.game_projection : rows.tracked_projection;
  const auto& z = game_camera ? rows.game_z : rows.tracked_z;
  for (size_t i = 0; i < gs.eye_projection.size(); ++i)
    gs.eye_projection[i] = projection[i];
  for (size_t i = 0; i < gs.eye_z_row.size(); ++i)
    gs.eye_z_row[i] = z[i];
}

bool EnsureTargets(const Frame& frame)
{
  ReplayTargets& t = s_state.targets;
  const u32 width = g_framebuffer_manager->GetEFBWidth();
  const u32 height = g_framebuffer_manager->GetEFBHeight();
  const TextureConfig color_config = FramebufferManager::GetEFBColorTextureConfig(width, height);
  if (!t.color || t.color->GetConfig() != color_config)
  {
    t.Reset();
    t.color = g_gfx->CreateTexture(color_config, "VR frame interpolation color");
    t.convert_color = g_gfx->CreateTexture(color_config, "VR frame interpolation convert color");
    t.depth = g_gfx->CreateTexture(FramebufferManager::GetEFBDepthTextureConfig(width, height),
                                   "VR frame interpolation depth");
    if (!t.color || !t.convert_color || !t.depth)
    {
      t.Reset();
      return false;
    }
    t.framebuffer = g_gfx->CreateFramebuffer(t.color.get(), t.depth.get());
    t.convert_framebuffer = g_gfx->CreateFramebuffer(t.convert_color.get(), t.depth.get());
    if (color_config.IsMultisampled())
    {
      t.resolve = g_gfx->CreateTexture(
          TextureConfig(width, height, 1, color_config.layers, 1, color_config.format,
                        AbstractTextureFlag_RenderTarget, AbstractTextureType::Texture_2DArray),
          "VR frame interpolation resolve");
    }
    if (!t.framebuffer || !t.convert_framebuffer || (color_config.IsMultisampled() && !t.resolve))
    {
      t.Reset();
      return false;
    }
  }

  const TextureConfig& xfb_config = frame.xfb->config;
  if (!t.xfb || t.xfb->GetConfig() != xfb_config)
  {
    t.xfb_framebuffer.reset();
    t.xfb = g_gfx->CreateTexture(xfb_config, "VR frame interpolation XFB");
    if (t.xfb)
      t.xfb_framebuffer = g_gfx->CreateFramebuffer(t.xfb.get(), nullptr);
    if (!t.xfb || !t.xfb_framebuffer)
    {
      t.xfb_framebuffer.reset();
      t.xfb.reset();
      return false;
    }
  }
  return true;
}

// The draw's vertex block at weight (0 = the previous frame's partner, 1 = this frame).
void BlendVertexBlock(const Frame& frame, const RetainedDraw& draw, float weight, VSBlock* out)
{
  *out = frame.vs_blocks[draw.vs_block];
  if (draw.blend == Blend::Rigid)
  {
    const Affine m = EvaluateAffinePair(draw.position_pair, draw.transform, weight);
    for (size_t r = 0; r < 3; ++r)
      out->posnormalmatrix[r] = {m[r * 4], m[r * 4 + 1], m[r * 4 + 2], m[r * 4 + 3]};
    if (draw.normal_blend)
    {
      Affine current{};
      for (size_t r = 0; r < 3; ++r)
      {
        for (size_t c = 0; c < 3; ++c)
          current[r * 4 + c] = out->posnormalmatrix[3 + r][c];
      }
      const Affine n = EvaluateAffinePair(draw.normal_pair, current, weight);
      for (size_t r = 0; r < 3; ++r)
      {
        for (size_t c = 0; c < 3; ++c)
          out->posnormalmatrix[3 + r][c] = n[r * 4 + c];
      }
    }
    return;
  }

  const VSBlock& previous = frame.previous_vs_blocks[draw.previous_vs_block];
  for (u64 mask = draw.rows_mask; mask != 0; mask &= mask - 1)
  {
    const u32 row = static_cast<u32>(std::countr_zero(mask));
    for (u32 k = 0; k < 3 && row + k < 64; ++k)
    {
      out->transformmatrices[row + k] =
          LerpRow(previous.transformmatrices[row + k], out->transformmatrices[row + k], weight);
      const u32 normal_row = (row & 31) + k;
      if (normal_row < 32)
      {
        out->normalmatrices[normal_row] =
            LerpRow(previous.normalmatrices[normal_row], out->normalmatrices[normal_row], weight);
      }
    }
  }
}

// The constant blocks a replay uploaded last: the next draw reuses them when it would upload the
// same contents (draws of one model share a vertex block, and most geometry shader blocks repeat).
struct UploadCache
{
  const RetainedDraw* vs_draw = nullptr;
  u64 vs_address = 0;
  GeometryShaderConstants gs{};
  u64 gs_address = 0;
};

// Whether two draws blend into the same vertex block.
bool SameVertexBlend(const RetainedDraw& a, const RetainedDraw& b)
{
  if (a.vs_block != b.vs_block || a.blend != b.blend)
    return false;
  if (a.blend == Blend::Palette)
    return a.previous_vs_block == b.previous_vs_block && a.rows_mask == b.rows_mask;
  return a.normal_blend == b.normal_blend &&
         std::memcmp(&a.position_pair, &b.position_pair, sizeof(AffinePair)) == 0 &&
         (!a.normal_blend || std::memcmp(&a.normal_pair, &b.normal_pair, sizeof(AffinePair)) == 0);
}

// The game's EFB copies a replay made again: draws sample the replay's.
using CopySubstitutions = std::vector<std::pair<const AbstractTexture*, AbstractTexture*>>;

void DrawRetained(const Frame& frame, const RetainedDraw& draw, const EyeRowSet* rows, float weight,
                  UploadCache& cache, const CopySubstitutions& substitutions)
{
  g_gfx->SetPipeline(draw.pipeline);
  for (u32 stage = 0; stage < draw.textures.size(); ++stage)
  {
    if ((draw.texture_mask & (1u << stage)) == 0)
      continue;
    TCacheEntry& entry = *draw.textures[stage];
    AbstractTexture* texture = (draw.per_eye_mask & (1u << stage)) && entry.vr_per_eye_texture ?
                                   entry.vr_per_eye_texture.get() :
                                   entry.texture.get();
    if (!texture)
      continue;
    for (const auto& [game_copy, replay_copy] : substitutions)
    {
      if (game_copy == texture)
      {
        texture = replay_copy;
        break;
      }
    }
    // Its state may have changed since the frame bound it (an EFB copy into it, a resolve).
    texture->FinishedRendering();
    g_gfx->SetTexture(stage, texture);
    g_gfx->SetSamplerState(stage, draw.samplers[stage]);
  }

  const AbstractGfx::ViewportAndScissor& vp = draw.viewport;
  g_gfx->SetViewport(vp.viewport_x, vp.viewport_y, vp.viewport_width, vp.viewport_height,
                     vp.viewport_near_depth, vp.viewport_far_depth);
  g_gfx->SetScissorRect(vp.scissor_rect);
  g_vertex_manager->BindRetainedGXStreams(draw.vertex_stride);

  g_vertex_manager->BindRetainedConstants(0, draw.constants[0]);
  bool vertex_block_bound = false;
  if (draw.blend != Blend::None && weight < 1.0f)
  {
    if (cache.vs_draw && cache.vs_address != 0 && SameVertexBlend(*cache.vs_draw, draw))
    {
      g_vertex_manager->BindRetainedConstants(1, cache.vs_address);
      vertex_block_bound = true;
    }
    else
    {
      VSBlock block;
      BlendVertexBlock(frame, draw, weight, &block);
      const u64 address = g_vertex_manager->UploadRetainedConstants(1, &block, sizeof(block));
      vertex_block_bound = address != 0;
      cache.vs_draw = &draw;
      cache.vs_address = address;
      ++s_state.stats.vs_uploads;
    }
  }
  if (!vertex_block_bound)
    g_vertex_manager->BindRetainedConstants(1, draw.constants[1]);
  g_vertex_manager->BindRetainedConstants(2, draw.constants[2]);
  if (rows)
  {
    GeometryShaderConstants gs = draw.gs;
    ApplyEyeRows(gs, *rows);
    if (cache.gs_address != 0 && std::memcmp(&gs, &cache.gs, sizeof(gs)) == 0)
    {
      g_vertex_manager->BindRetainedConstants(3, cache.gs_address);
    }
    else
    {
      cache.gs = gs;
      cache.gs_address = g_vertex_manager->UploadRetainedConstants(3, &gs, sizeof(gs));
      if (cache.gs_address == 0)
        g_vertex_manager->BindRetainedConstants(3, draw.constants[3]);
      ++s_state.stats.gs_uploads;
    }
  }
  else
  {
    // Self-test: the block the draw was issued with.
    g_vertex_manager->BindRetainedConstants(3, draw.constants[3]);
  }

  g_gfx->DrawIndexed(draw.base_index, draw.num_indices, draw.base_vertex);
}

void DumpReplay(const Frame& frame, const AbstractTexture& replay_xfb)
{
  State& s = s_state;
  const std::string dir = File::GetUserPath(D_DUMPTEXTURES_IDX);
  File::CreateFullPath(dir);
  const u32 index = s.dump_index++;
  const std::string replay_path =
      fmt::format("{}frame_interpolation_{:03}_replay_f{}.png", dir, index, frame.sequence);
  replay_xfb.Save(replay_path, 0);
  if (frame.xfb && frame.xfb->entry && frame.xfb->entry->texture)
  {
    frame.xfb->entry->texture->Save(
        fmt::format("{}frame_interpolation_{:03}_game_f{}.png", dir, index, frame.sequence), 0);
  }
  // The frame the blend starts from (weight 0).
  if (frame.previous_xfb_entry && frame.previous_xfb_entry->texture)
  {
    frame.previous_xfb_entry->texture->Save(
        fmt::format("{}frame_interpolation_{:03}_game_f{}.png", dir, index, frame.sequence - 1), 0);
  }
  INFO_LOG_FMT(OPENXR, "VR frame interpolation: replay of frame {} saved to {}", frame.sequence,
               replay_path);
}

// The rig a replay draws from: the Camera Anchor and the game camera's pitch move with the scene,
// so they are blended like its draws (a first-person anchor stays on the blended head).
OpenXRManager::RigSnapshot BlendRig(const OpenXRManager::RigSnapshot& previous,
                                    const OpenXRManager::RigSnapshot& current, float weight)
{
  OpenXRManager::RigSnapshot rig = current;
  if (weight >= 1.0f)
    return rig;
  rig.camera_pitch =
      previous.camera_pitch + (current.camera_pitch - previous.camera_pitch) * weight;
  for (size_t i = 0; i < 3; ++i)
  {
    rig.anchor_position[i] = previous.anchor_position[i] +
                             (current.anchor_position[i] - previous.anchor_position[i]) * weight;
  }
  if (previous.anchor_rotation_active && current.anchor_rotation_active)
  {
    const auto to_affine = [](const std::array<float, 9>& m) {
      return Affine{m[0], m[1], m[2], 0.0f, m[3], m[4], m[5], 0.0f, m[6], m[7], m[8], 0.0f};
    };
    const Affine a = to_affine(previous.anchor_rotation);
    const Affine b = to_affine(current.anchor_rotation);
    AffinePair pair;
    if (PrepareAffinePair(a, b, {}, false, &pair))
    {
      const Affine m = EvaluateAffinePair(pair, b, weight);
      rig.anchor_rotation = {m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10]};
    }
  }
  return rig;
}

// request: the headset frame the replay is for; none in the self-test.
bool EncodeReplay(const Frame& frame, const OpenXRManager::ReplayRequest* request)
{
  if (!frame.xfb || !EnsureTargets(frame))
    return false;
  ReplayTargets& t = s_state.targets;

  const OpenXRManager::ReplayViews views =
      request ? g_openxr->PrepareReplayViews(request->views) : OpenXRManager::ReplayViews{};
  // Where between the previous frame and this one the replay is (the self-test draws the frame).
  float weight = request ? s_state.clock.GetWeight(Common::Timer::NowUs()) : 1.0f;
  if (g_ActiveConfig.vr_frame_interpolation_debug_weight >= 0.0f)
    weight = std::min(g_ActiveConfig.vr_frame_interpolation_debug_weight, 1.0f);
  if (!frame.continuous)
    weight = 1.0f;
  const OpenXRManager::RigSnapshot rig =
      frame.continuous ? BlendRig(frame.previous_rig, frame.rig, weight) : frame.rig;
  Stats& stats = s_state.stats;
  stats.weight_sum += weight;
  stats.weight_min = std::min(stats.weight_min, weight);
  stats.weight_max = std::max(stats.weight_max, weight);
  if (weight >= 1.0f && frame.continuous)
    ++stats.held_at_one;
  std::vector<EyeRowSet> row_cache;
  row_cache.reserve(4);
  UploadCache upload_cache;
  CopySubstitutions substitutions;
  u32 copy_count = 0;

  // The draw batch the FIFO was building is drawn first, as for a present.
  g_gfx->BeginUtilityDrawing();
  const u64 draws_start_us = Common::Timer::NowUs();

  // The colour target being drawn, and the other one a pixel format conversion writes into.
  AbstractTexture* color = t.color.get();
  AbstractFramebuffer* framebuffer = t.framebuffer.get();
  AbstractTexture* other_color = t.convert_color.get();
  AbstractFramebuffer* other_framebuffer = t.convert_framebuffer.get();
  g_gfx->SetAndClearFramebuffer(framebuffer, {0.0f, 0.0f, 0.0f, 0.0f}, frame.full_clear_depth);
  for (size_t i = frame.first_command; i < frame.commands.size(); ++i)
  {
    const Command& command = frame.commands[i];
    // A clear drawn as a quad ends with the EFB bound again.
    g_gfx->SetFramebuffer(framebuffer);
    switch (command.kind)
    {
    case CommandKind::Copy:
    {
      // As TextureCacheBase::CopyEFBToCacheEntry, from the replay's EFB into its own texture.
      const RetainedCopy& copy = frame.copies[command.index];
      AbstractTexture* source = nullptr;
      if (copy.is_depth)
      {
        // A multisampled depth buffer needs the EFB's resolve: that copy stays the game's.
        if (!t.depth->IsMultisampled())
          source = t.depth.get();
      }
      else if (color->IsMultisampled())
      {
        MathUtil::Rectangle<int> rect = copy.resolve_rect;
        rect.ClampUL(0, 0, color->GetWidth(), color->GetHeight());
        for (u32 layer = 0; layer < color->GetLayers(); ++layer)
          t.resolve->ResolveFromTexture(color, rect, layer, 0);
        source = t.resolve.get();
      }
      else
      {
        source = color;
      }
      if (!source || !copy.pipeline)
        break;
      if (t.copies.size() <= copy_count)
        t.copies.resize(copy_count + 1);
      ReplayTargets::CopyTarget& target = t.copies[copy_count++];
      if (!target.texture || target.texture->GetConfig() != copy.config)
      {
        target.framebuffer.reset();
        target.texture = g_gfx->CreateTexture(copy.config, "VR frame interpolation EFB copy");
        if (target.texture)
          target.framebuffer = g_gfx->CreateFramebuffer(target.texture.get(), nullptr);
        if (!target.framebuffer)
        {
          target.texture.reset();
          break;
        }
      }
      source->FinishedRendering();
      g_vertex_manager->UploadUtilityUniforms(copy.uniforms.data(),
                                              static_cast<u32>(copy.uniforms.size()));
      g_gfx->SetAndDiscardFramebuffer(target.framebuffer.get());
      g_gfx->SetViewportAndScissor(target.framebuffer->GetRect());
      g_gfx->SetPipeline(copy.pipeline);
      g_gfx->SetTexture(0, source);
      g_gfx->SetSamplerState(0, copy.linear_filter ? RenderState::GetLinearSamplerState() :
                                                     RenderState::GetPointSamplerState());
      g_gfx->Draw(0, 3);
      target.texture->FinishedRendering();
      // A copy of the same texture later in the frame replaces this one.
      std::erase_if(substitutions, [&copy](const auto& s) { return s.first == copy.destination; });
      substitutions.emplace_back(copy.destination, target.texture.get());
      // Back on the replay's EFB (the draws set their own viewport and scissor).
      g_gfx->SetFramebuffer(framebuffer);
      break;
    }
    case CommandKind::Reinterpret:
    {
      // As FramebufferManager::ReinterpretPixelDataNow, on the replay's textures.
      const AbstractPipeline* pipeline = g_framebuffer_manager->GetFormatConversionPipeline(
          static_cast<EFBReinterpretType>(command.index));
      if (!pipeline)
        break;
      color->FinishedRendering();
      g_gfx->SetFramebuffer(other_framebuffer);
      g_gfx->SetViewportAndScissor(other_framebuffer->GetRect());
      g_gfx->SetPipeline(pipeline);
      g_gfx->SetTexture(0, color);
      g_gfx->Draw(0, 3);
      std::swap(color, other_color);
      std::swap(framebuffer, other_framebuffer);
      break;
    }
    case CommandKind::FullClear:
      g_gfx->SetAndClearFramebuffer(framebuffer, {0.0f, 0.0f, 0.0f, 0.0f}, frame.full_clear_depth);
      break;
    case CommandKind::Clear:
    {
      const RetainedClear& clear = frame.clears[command.index];
      g_gfx->ClearRegion(clear.rect, clear.color, clear.alpha, clear.z, clear.color_value,
                         clear.z_value);
      break;
    }
    case CommandKind::Draw:
    {
      const RetainedDraw& draw = frame.draws[command.index];
      DrawRetained(frame, draw,
                   request ? &GetEyeRows(row_cache, draw.units_per_meter, views.rendered, rig) :
                             nullptr,
                   weight, upload_cache, substitutions);
      break;
    }
    }
  }

  const u64 xfb_start_us = Common::Timer::NowUs();
  // The frame's XFB copy pass, from the replay's EFB.
  const XFBCopyPass& copy = *frame.xfb;
  AbstractTexture* source = color;
  if (source->IsMultisampled())
  {
    MathUtil::Rectangle<int> rect = copy.resolve_rect;
    rect.ClampUL(0, 0, source->GetWidth(), source->GetHeight());
    for (u32 layer = 0; layer < source->GetLayers(); ++layer)
      t.resolve->ResolveFromTexture(source, rect, layer, 0);
    source = t.resolve.get();
  }
  source->FinishedRendering();
  g_vertex_manager->UploadUtilityUniforms(copy.uniforms.data(),
                                          static_cast<u32>(copy.uniforms.size()));
  g_gfx->SetAndDiscardFramebuffer(t.xfb_framebuffer.get());
  g_gfx->SetViewportAndScissor(t.xfb_framebuffer->GetRect());
  g_gfx->SetPipeline(copy.pipeline);
  g_gfx->SetTexture(0, source);
  g_gfx->SetSamplerState(0, copy.linear_filter ? RenderState::GetLinearSamplerState() :
                                                 RenderState::GetPointSamplerState());
  g_gfx->Draw(0, 3);
  t.xfb->FinishedRendering();

  const u64 submit_start_us = Common::Timer::NowUs();
  // The part of the copy the game's present shows (the VI's lines), as for the game's frame.
  MathUtil::Rectangle<int> source_rect = g_presenter->GetCurrentXFBRect();
  if (source_rect.right > static_cast<int>(t.xfb->GetWidth()) ||
      source_rect.bottom > static_cast<int>(t.xfb->GetHeight()) || source_rect.GetWidth() <= 0 ||
      source_rect.GetHeight() <= 0)
  {
    source_rect = t.xfb->GetRect();
  }
  const bool published =
      request && g_presenter->SubmitOpenXRReplayFrame(t.xfb.get(), source_rect, views.submitted);

  {
    const u64 end_us = Common::Timer::NowUs();
    const double draws_us = static_cast<double>(xfb_start_us - draws_start_us);
    const double submit_us = static_cast<double>(end_us - submit_start_us);
    stats.draws_us += draws_us;
    stats.xfb_us += static_cast<double>(submit_start_us - xfb_start_us);
    stats.submit_us += submit_us;
    stats.draws_us_max = std::max(stats.draws_us_max, draws_us);
    stats.submit_us_max = std::max(stats.submit_us_max, submit_us);
  }

  // Debug: a replay and the game's frames side by side, one a second while the setting is on (the
  // self-test is scheduled at the seal).
  if (!request)
  {
    DumpReplay(frame, *t.xfb);
  }
  else if (g_ActiveConfig.vr_frame_interpolation_dump)
  {
    const u64 now = Common::Timer::NowUs();
    if (now - s_state.last_dump_us >= LOG_INTERVAL_US)
    {
      s_state.last_dump_us = now;
      DumpReplay(frame, *t.xfb);
    }
  }

  // Back to the game's frame: its framebuffer, viewport and scissor, and its constants.
  g_gfx->EndUtilityDrawing();
  VertexManagerBase::InvalidateConstants();
  g_vertex_manager->RestoreGXConstantBindings();
  return published || !request;
}
}  // namespace

namespace
{
// The frame being sealed against the frame sealed before it: which draw each draw continues, and
// how it is blended (once per frame; replays only evaluate the prepared pairs).
void MatchWithPrevious(Frame& frame, Frame& previous)
{
  const float upm =
      g_openxr ? g_openxr->GetEffectiveUnitsPerMeter() : g_ActiveConfig.vr_units_per_meter;
  // A draw moving more than 3 m in one frame near the camera is a cut.
  const TranslationGate gate{3.0f * std::max(upm, 0.0001f), 0.25f};

  const auto make_entries = [](const Frame& f) {
    std::vector<MatchEntry> entries(f.draws.size());
    for (size_t i = 0; i < f.draws.size(); ++i)
    {
      const RetainedDraw& d = f.draws[i];
      MatchEntry& e = entries[i];
      if (!d.interpolable)
        continue;
      e.combined = d.combined_id;
      e.geometry = d.geometry_id;
      e.stable = d.stable_id;
      e.indexed = d.rows_mask != 0;
      e.rows_mask = d.rows_mask;
      e.rows = f.vs_blocks[d.vs_block].transformmatrices.data();
      e.transform = d.transform;
      e.predicted = d.predicted;
      e.has_prediction = d.has_prediction;
    }
    return entries;
  };
  const std::vector<MatchEntry> previous_entries = make_entries(previous);
  const std::vector<MatchEntry> current_entries = make_entries(frame);
  MatchStats match_stats;
  const std::vector<s32> match = MatchFrames(previous_entries, current_entries, gate, &match_stats);

  u32 matched = 0, blended = 0;
  for (size_t i = 0; i < frame.draws.size(); ++i)
  {
    if (match[i] < 0)
      continue;
    ++matched;
    RetainedDraw& draw = frame.draws[i];
    const RetainedDraw& partner = previous.draws[match[i]];
    const VSBlock& block = frame.vs_blocks[draw.vs_block];
    const VSBlock& partner_block = previous.vs_blocks[partner.vs_block];
    if (draw.rows_mask == 0)
    {
      // A looping animation back at its start: drawn as in the frame, and no prediction from it.
      if (partner.has_prediction && draw.geometry_id != 0 &&
          draw.geometry_id == partner.geometry_id &&
          IsAnimationWrap(partner.transform, partner.predicted, draw.transform))
      {
        ++frame.wrap_cuts;
        continue;
      }
      if (!PrepareAffinePair(partner.transform, draw.transform, gate, true, &draw.position_pair))
        continue;
      Affine normal{}, partner_normal{};
      for (size_t r = 0; r < 3; ++r)
      {
        for (size_t c = 0; c < 3; ++c)
        {
          normal[r * 4 + c] = block.posnormalmatrix[3 + r][c];
          partner_normal[r * 4 + c] = partner_block.posnormalmatrix[3 + r][c];
        }
      }
      draw.normal_blend = PrepareAffinePair(partner_normal, normal, gate, false, &draw.normal_pair);
      draw.blend = Blend::Rigid;
      draw.predicted = ExtrapolateAffine(partner.transform, draw.transform);
      draw.has_prediction = true;
      ++blended;
      continue;
    }

    // A palette: every matrix its vertices use must blend, or the mesh would tear.
    bool rows_ok = true;
    for (u64 mask = draw.rows_mask; mask != 0 && rows_ok; mask &= mask - 1)
    {
      const u32 row = static_cast<u32>(std::countr_zero(mask));
      if (row + 3 > 64)
      {
        rows_ok = false;
        break;
      }
      rows_ok = CanLerpMatrixRows(std::span(partner_block.transformmatrices).subspan(row, 3),
                                  std::span(block.transformmatrices).subspan(row, 3), gate);
    }
    if (!rows_ok)
      continue;
    draw.blend = Blend::Palette;
    draw.previous_vs_block = partner.vs_block;
    ++blended;
  }
  frame.matched = matched;
  frame.blended = blended;
  frame.previous_rig = previous.rig;
  // The palettes read the previous frame's blocks; it is released after this seal.
  frame.previous_vs_blocks = std::move(previous.vs_blocks);
  // Debug dumps: the game's picture of the previous frame.
  if (previous.xfb)
    frame.previous_xfb_entry = previous.xfb->entry;
}

// GPU overload (State::backoff_until_us), once per second at a seal.
void UpdateOverload(u64 now)
{
  constexpr u64 MIN_BACKOFF_US = 2'000'000;
  constexpr u64 MAX_BACKOFF_US = 30'000'000;
  State& s = s_state;
  const u64 window_us = now - s.overload_window_start_us;
  if (window_us < 1'000'000)
    return;
  if (s.overload_window_requests >= 30)
  {
    // More than a quarter of the requests skipped, or the replays held the video thread for more
    // than 30% of the time (the game slows down when the video thread falls behind).
    const bool busy = s.overload_window_busy * 4 > s.overload_window_requests;
    const bool slow = s.overload_window_replay_us * 10 > window_us * 3;
    if (busy || slow)
    {
      s.backoff_us = std::clamp(s.backoff_us * 2, MIN_BACKOFF_US, MAX_BACKOFF_US);
      s.backoff_until_us = now + s.backoff_us;
      INFO_LOG_FMT(OPENXR,
                   "VR frame interpolation: the GPU cannot draw a frame for each headset refresh "
                   "({} of {} replays found it busy, replays took {:.0f}% of the video thread): "
                   "the game's frames for {} s.",
                   s.overload_window_busy, s.overload_window_requests,
                   100.0 * static_cast<double>(s.overload_window_replay_us) /
                       static_cast<double>(window_us),
                   s.backoff_us / 1'000'000);
    }
    else
    {
      s.backoff_us = 0;
    }
  }
  s.overload_window_start_us = now;
  s.overload_window_requests = 0;
  s.overload_window_busy = 0;
  s.overload_window_replay_us = 0;
}
}  // namespace

const char* GetUnsafeReasonName(UnsafeReason reason)
{
  switch (reason)
  {
  case UnsafeReason::None:
    return "none";
  case UnsafeReason::EFBPoke:
    return "efb_poke";
  case UnsafeReason::EFBReinterpret:
    return "efb_format_change";
  case UnsafeReason::BoundingBox:
    return "bounding_box";
  case UnsafeReason::CoveragePrepass:
    return "coverage";
  case UnsafeReason::DebugDraw:
    return "debug_draw";
  case UnsafeReason::RetentionLost:
    return "buffers_full";
  case UnsafeReason::NoXFBCopy:
    return "no_xfb_copy";
  case UnsafeReason::MultipleXFBCopies:
    return "several_xfb_copies";
  case UnsafeReason::TooManyDraws:
    return "too_many_draws";
  case UnsafeReason::Count:
    break;
  }
  return "?";
}

bool IsRecording()
{
  return s_state.recording;
}

void RecordDraw(const DrawRecordInput& input)
{
  State& s = s_state;
  if (!s.recording)
    return;
  Frame& frame = *s.recording_frame;
  // A frame that will not be replayed is not recorded further; nothing is drawn without a pipeline.
  if (frame.unsafe != UnsafeReason::None || !input.pipeline)
    return;
  if (frame.draws.size() >= MAX_RECORDED_DRAWS)
  {
    MarkUnsafe(frame, UnsafeReason::TooManyDraws);
    return;
  }

  auto& system = Core::System::GetInstance();
  const std::array<u64, 4> addresses = g_vertex_manager->GetGXConstantAddresses();
  // A new vertex block was uploaded: keep its contents (interpolation rewrites its matrices).
  if (frame.vs_blocks.empty() || addresses[1] != frame.last_vs_address)
  {
    frame.vs_blocks.push_back(system.GetVertexShaderManager().constants);
    frame.last_vs_address = addresses[1];
  }

  const auto& geometry_shader_manager = system.GetGeometryShaderManager();
  const u32 index = static_cast<u32>(frame.draws.size());
  RetainedDraw& draw = frame.draws.emplace_back();
  draw.pipeline = input.pipeline;
  draw.base_vertex = input.base_vertex;
  draw.base_index = input.base_index;
  draw.num_indices = input.num_indices;
  draw.vertex_stride = input.vertex_stride;
  draw.constants = addresses;
  draw.vs_block = static_cast<u32>(frame.vs_blocks.size() - 1);
  draw.units_per_meter = geometry_shader_manager.vr_draw_units_per_meter;
  draw.gs = geometry_shader_manager.constants;
  // Only the scene drawn from the game camera blends (Aurora: perspective draws); 2D, the
  // virtual screen and head-locked content keep the game's frame, as EFB effects do.
  const float route = draw.gs.stereoparams[3];
  draw.interpolable = route > 0.5f && route < 1.5f;
  draw.combined_id = input.combined_id;
  draw.geometry_id = input.geometry_id;
  draw.stable_id = input.stable_id;
  draw.rows_mask = input.rows_mask;
  const VSBlock& vs = frame.vs_blocks[draw.vs_block];
  for (size_t r = 0; r < 3; ++r)
  {
    for (size_t c = 0; c < 4; ++c)
      draw.transform[r * 4 + c] = vs.posnormalmatrix[r][c];
  }
  draw.viewport = g_gfx->GetStoredViewportAndScissor();
  for (u32 stage = 0; stage < draw.textures.size(); ++stage)
  {
    if ((input.texture_mask & (1u << stage)) == 0)
      continue;
    draw.textures[stage] = g_texture_cache->GetBoundEntry(stage);
    if (!draw.textures[stage])
      continue;
    draw.texture_mask |= 1u << stage;
    if (input.per_eye_texture_mask & (1u << stage))
      draw.per_eye_mask |= 1u << stage;
    if (input.samplers)
      draw.samplers[stage] = (*input.samplers)[stage];
  }
  frame.commands.push_back({CommandKind::Draw, index});
}

void RecordClear(const MathUtil::Rectangle<int>& target_rc, bool color_enable, bool alpha_enable,
                 bool z_enable, u32 color, u32 z, bool full)
{
  State& s = s_state;
  if (!s.recording)
    return;
  Frame& frame = *s.recording_frame;
  const u32 index = static_cast<u32>(frame.clears.size());
  frame.clears.push_back({target_rc, color_enable, alpha_enable, z_enable, color, z});
  frame.commands.push_back({CommandKind::Clear, index});
  if (full && color_enable && alpha_enable && z_enable)
    frame.first_command = static_cast<u32>(frame.commands.size() - 1);
}

void RecordFullClear(float far_depth)
{
  State& s = s_state;
  if (!s.recording)
    return;
  Frame& frame = *s.recording_frame;
  frame.full_clear_depth = far_depth;
  frame.commands.push_back({CommandKind::FullClear, 0});
  frame.first_command = static_cast<u32>(frame.commands.size() - 1);
}

void RecordReinterpret(EFBReinterpretType convtype)
{
  State& s = s_state;
  if (!s.recording)
    return;
  s.recording_frame->commands.push_back({CommandKind::Reinterpret, static_cast<u32>(convtype)});
}

void RecordTextureCopy(const AbstractPipeline* pipeline, const void* uniforms, u32 uniforms_size,
                       bool linear_filter, const MathUtil::Rectangle<int>& resolve_rect,
                       bool is_depth, const AbstractTexture& destination, bool uses_coverage)
{
  State& s = s_state;
  if (!s.recording || !pipeline)
    return;
  Frame& frame = *s.recording_frame;
  if (uses_coverage)
    MarkUnsafe(frame, UnsafeReason::CoveragePrepass);
  const u32 index = static_cast<u32>(frame.copies.size());
  RetainedCopy& copy = frame.copies.emplace_back();
  copy.pipeline = pipeline;
  copy.uniforms.assign(static_cast<const u8*>(uniforms),
                       static_cast<const u8*>(uniforms) + uniforms_size);
  copy.linear_filter = linear_filter;
  copy.is_depth = is_depth;
  copy.resolve_rect = resolve_rect;
  copy.destination = &destination;
  copy.config = destination.GetConfig();
  frame.commands.push_back({CommandKind::Copy, index});
}

void RecordXFBCopy(const AbstractPipeline* pipeline, const void* uniforms, u32 uniforms_size,
                   bool linear_filter, const MathUtil::Rectangle<int>& resolve_rect,
                   const RcTcacheEntry& xfb_entry, bool uses_coverage)
{
  State& s = s_state;
  if (!s.recording)
    return;
  Frame& frame = *s.recording_frame;
  ++frame.xfb_copies;
  if (uses_coverage)
    MarkUnsafe(frame, UnsafeReason::CoveragePrepass);
  if (!pipeline || !xfb_entry || !xfb_entry->texture)
  {
    MarkUnsafe(frame, UnsafeReason::NoXFBCopy);
    return;
  }
  XFBCopyPass& copy = frame.xfb.emplace();
  copy.pipeline = pipeline;
  copy.uniforms.assign(static_cast<const u8*>(uniforms),
                       static_cast<const u8*>(uniforms) + uniforms_size);
  copy.linear_filter = linear_filter;
  copy.resolve_rect = resolve_rect;
  copy.config = xfb_entry->texture->GetConfig();
  copy.entry = xfb_entry;
}

void MarkFrameUnsafe(UnsafeReason reason)
{
  State& s = s_state;
  if (s.recording)
    MarkUnsafe(*s.recording_frame, reason);
}

void Seal()
{
  State& s = s_state;
  UpdateActive();
  LogStats();
  if (!s.active)
    return;

  const u64 now = Common::Timer::NowUs();
  UpdateOverload(now);
  if (!s.recording)
  {
    BeginRecording();
    s.last_seal_us = now;
    return;
  }

  Frame& frame = *s.recording_frame;
  // (An unsafe frame stops recording its draws: it is sealed as unsafe.)
  if (frame.draws.empty() && frame.unsafe == UnsafeReason::None)
  {
    // An XFB copy with nothing drawn since the last one: the same picture again. Keep recording.
    frame.xfb.reset();
    frame.xfb_copies = 0;
    return;
  }

  if (frame.xfb_copies == 0)
    MarkUnsafe(frame, UnsafeReason::NoXFBCopy);
  else if (frame.xfb_copies > 1 || now - s.last_seal_us < MIN_SEAL_INTERVAL_US)
    MarkUnsafe(frame, UnsafeReason::MultipleXFBCopies);
  {
    Stats& st = s.stats;
    const double interval = static_cast<double>(now - s.last_seal_us);
    st.seal_interval_min = std::min(st.seal_interval_min, interval);
    st.seal_interval_max = std::max(st.seal_interval_max, interval);
    const double expected = static_cast<double>(s.clock.GetBoundaryUs()) + s.clock.GetPeriodUs();
    st.seal_offset_min = std::min(st.seal_offset_min, static_cast<double>(now) - expected);
    st.seal_offset_max = std::max(st.seal_offset_max, static_cast<double>(now) - expected);
  }
  s.last_seal_us = now;
  frame.rig = g_openxr ? g_openxr->CaptureRigSnapshot() : OpenXRManager::RigSnapshot{};
  frame.sequence = ++s.sequence;

  // Blends from the frame sealed just before, when both can be drawn again.
  if (frame.unsafe == UnsafeReason::None && s.sealed_valid &&
      s.sealed_frame->sequence + 1 == frame.sequence)
  {
    const u64 match_start = Common::Timer::NowUs();
    MatchWithPrevious(frame, *s.sealed_frame);
    frame.continuous = true;
    s.stats.match_us += static_cast<double>(Common::Timer::NowUs() - match_start);
  }
  s.clock.OnSeal(now, frame.continuous);

  Stats& st = s.stats;
  ++st.sealed;
  st.draws = frame.draws.size();
  st.clears = frame.clears.size();
  st.interpolable +=
      std::ranges::count_if(frame.draws, [](const RetainedDraw& d) { return d.interpolable; });
  st.matched += frame.matched;
  st.blended += frame.blended;
  st.wrap_cuts += frame.wrap_cuts;
  if (frame.unsafe != UnsafeReason::None)
  {
    ++st.unsafe;
    ++st.unsafe_reasons[static_cast<size_t>(frame.unsafe)];
  }

  // The frame becomes the one replays draw; the one before is released.
  if (frame.unsafe == UnsafeReason::None)
    g_vertex_manager->SealRetainedFrame();
  else
    g_vertex_manager->ClearRetainedFrames();
  std::swap(s.recording_frame, s.sealed_frame);
  s.sealed_valid = s.sealed_frame->unsafe == UnsafeReason::None;
  BeginRecording();
  UpdateAvailability();
  if (s.self_test && s.sealed_valid && now - s.last_self_test_dump_us >= LOG_INTERVAL_US)
  {
    s.self_test_pending = true;
    s.last_self_test_dump_us = now;
  }
}

void DropFrames(const char* why)
{
  State& s = s_state;
  if (!s.recording && !s.sealed_valid)
    return;
  INFO_LOG_FMT(OPENXR, "VR frame interpolation: frames dropped ({}).", why);
  ++s.stats.drops;
  // Recording starts again at the next seal.
  StopRecording();
}

void OnRetentionLost()
{
  State& s = s_state;
  // Called from inside a stream buffer allocation, maybe during a replay of the sealed frame:
  // only flags change here, the frames are released at the next seal.
  if (s.recording)
    MarkUnsafe(*s.recording_frame, UnsafeReason::RetentionLost);
  if (s.sealed_valid)
  {
    s.sealed_valid = false;
    ++s.stats.unsafe_reasons[static_cast<size_t>(UnsafeReason::RetentionLost)];
    UpdateAvailability();
  }
}

void SetEmulationRunning(bool running)
{
  State& s = s_state;
  if (s.emulation_running == running)
    return;
  s.emulation_running = running;
  UpdateAvailability();
}

bool HasPendingRequest()
{
  return s_state.self_test_pending || (g_openxr && g_openxr->HasPendingReplayRequest());
}

bool IsActive()
{
  return s_state.active;
}

void ServiceReplayRequest()
{
  State& self = s_state;
  if (self.self_test_pending) [[unlikely]]
  {
    self.self_test_pending = false;
    if (self.active && self.self_test && self.sealed_valid)
    {
      if (EncodeReplay(*self.sealed_frame, nullptr))
        ++self.stats.replays;
      else
        ++self.stats.replays_failed;
    }
  }
  if (!g_openxr || !g_openxr->HasPendingReplayRequest())
    return;
  const std::optional<OpenXRManager::ReplayRequest> request = g_openxr->TakeReplayRequest();
  if (!request)
    return;

  State& s = s_state;
  Stats& st = s.stats;
  const bool can_replay = s.active && s.sealed_valid && s.emulation_running &&
                          g_openxr->IsSessionRunning() && g_openxr->GetSwapchain() &&
                          request->swapchain_generation == g_openxr->GetSwapchainGeneration();
  if (can_replay)
    ++s.overload_window_requests;
  if (can_replay && s.replay_gpu_work[0] != 0 &&
      !g_vertex_manager->IsGPUWorkDone(s.replay_gpu_work[0]))
  {
    ++st.gpu_busy;
    ++s.overload_window_busy;
  }
  else if (can_replay)
  {
    const u64 start_us = Common::Timer::NowUs();
    if (EncodeReplay(*s.sealed_frame, &*request))
    {
      s.replay_gpu_work = {s.replay_gpu_work[1], g_vertex_manager->GetLastSubmittedGPUWork()};
      const u64 replay_us = Common::Timer::NowUs() - start_us;
      s.overload_window_replay_us += replay_us;
      const double encode_us = static_cast<double>(replay_us);
      ++st.replays;
      st.encode_us += encode_us;
      st.encode_us_max = std::max(st.encode_us_max, encode_us);
    }
    else
    {
      ++st.replays_failed;
    }
  }
  else
  {
    ++st.requests_unserved;
  }
  g_openxr->AnswerReplayRequest(request->serial);
}

bool ReplacesNativePublish()
{
  const State& s = s_state;
  return s.active && !s.self_test && s.sealed_valid && s.emulation_running &&
         Common::Timer::NowUs() >= s.backoff_until_us && g_openxr &&
         g_openxr->IsReplayAvailable();
}

void Shutdown()
{
  State& s = s_state;
  s.recording = false;
  ResetFrames();
  s.targets.Reset();
  s.active = false;
  s.inactive_reason = nullptr;
  s.self_test = false;
  s.self_test_pending = false;
  s.emulation_running = true;
  s.clock.Reset();
  s.stats = {};
  // The next video backend's fences start again: a marker of this one would never complete.
  s.replay_gpu_work = {};
  s.backoff_until_us = 0;
  s.backoff_us = 0;
  s.overload_window_start_us = 0;
  s.overload_window_requests = 0;
  s.overload_window_busy = 0;
  s.overload_window_replay_us = 0;
}
}  // namespace VR::FrameInterpolation
