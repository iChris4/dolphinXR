// Copyright 2010 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "Common/BitSet.h"
#include "Common/CommonTypes.h"
#include "Common/MathUtil.h"
#include "VideoCommon/CPUCull.h"
#include "VideoCommon/IndexGenerator.h"
#include "VideoCommon/RenderState.h"
#include "VideoCommon/ShaderCache.h"
#include "VideoCommon/VR/SkyDetection.h"
#include "VideoCommon/VideoEvents.h"

class AbstractShader;
class DataReader;
class GeometryShaderManager;
enum class MetroidElementLayer;
enum class MetroidElementProfile;
class NativeVertexFormat;
class PixelShaderManager;
class PointerWrap;
struct PortableVertexDeclaration;

struct Slope
{
  float dfdx;
  float dfdy;
  float f0;
  bool dirty;
};

// View format of the input data to the texture decoding shader.
enum TexelBufferFormat : u32
{
  TEXEL_BUFFER_FORMAT_R8_UINT,
  TEXEL_BUFFER_FORMAT_R16_UINT,
  TEXEL_BUFFER_FORMAT_RGBA8_UINT,
  TEXEL_BUFFER_FORMAT_R32G32_UINT,
  NUM_TEXEL_BUFFER_FORMATS
};

namespace OpcodeDecoder
{
enum class Primitive : u8;
}

class VertexManagerBase
{
private:
  // 3 pos
  static constexpr u32 SMALLEST_POSSIBLE_VERTEX = sizeof(float) * 3;
  // 3 pos, 3*3 normal, 2*u32 color, 8*4 tex, 1 posMat
  static constexpr u32 LARGEST_POSSIBLE_VERTEX = sizeof(float) * 45 + sizeof(u32) * 2;

  static constexpr u32 MAX_PRIMITIVES_PER_COMMAND = 65535;

  // Used for 16:9 anamorphic widescreen heuristic.
  struct FlushStatistics
  {
    struct ProjectionCounts
    {
      size_t normal_flush_count;
      size_t anamorphic_flush_count;
      size_t other_flush_count;

      size_t normal_vertex_count;
      size_t anamorphic_vertex_count;
      size_t other_vertex_count;

      size_t GetTotalFlushCount() const
      {
        return normal_flush_count + anamorphic_flush_count + other_flush_count;
      }

      size_t GetTotalVertexCount() const
      {
        return normal_vertex_count + anamorphic_vertex_count + other_vertex_count;
      }

      MathUtil::RunningMean<float> average_ratio;
    };

    ProjectionCounts perspective;
    ProjectionCounts orthographic;
  };

public:
  static constexpr u32 MAXVBUFFERSIZE =
      MathUtil::NextPowerOf2(MAX_PRIMITIVES_PER_COMMAND * LARGEST_POSSIBLE_VERTEX);

  // We may convert triangle-fans to triangle-lists, almost 3x as many indices.
  static constexpr u32 MAXIBUFFERSIZE = MathUtil::NextPowerOf2(MAX_PRIMITIVES_PER_COMMAND * 3);

  // Streaming buffer sizes.
  // Texel buffer will fit the maximum size of an encoded GX texture. 1024x1024, RGBA8 = 4MB.
  static constexpr u32 VERTEX_STREAM_BUFFER_SIZE = 48 * 1024 * 1024;
  static constexpr u32 INDEX_STREAM_BUFFER_SIZE = 8 * 1024 * 1024;
  static constexpr u32 UNIFORM_STREAM_BUFFER_SIZE = 64 * 1024 * 1024;
  static constexpr u32 TEXEL_STREAM_BUFFER_SIZE = 16 * 1024 * 1024;
  // The uniform stream buffer once VR frame interpolation runs (PrepareFrameRetention): it keeps
  // two game frames and the replays between them, each replay uploading the vertex constants of
  // every moved draw again (Wind Waker at 120 Hz: about 65 MiB).
  static constexpr u32 RETAINING_UNIFORM_STREAM_BUFFER_SIZE = 256 * 1024 * 1024;
  // The vertex stream buffer then: two game frames and the replays between them, each replay
  // uploading the vertices of every mesh blended vertex by vertex again, and a batch's reserve
  // (MAXVBUFFERSIZE) on top (Crash Bandicoot's Wizards and Lizards: 34 MiB kept). 128 MiB is the
  // storage buffer range every Vulkan device supports: the dynamic vertex loader reads it as one.
  static constexpr u32 RETAINING_VERTEX_STREAM_BUFFER_SIZE = 128 * 1024 * 1024;

  VertexManagerBase();
  virtual ~VertexManagerBase();

  virtual bool Initialize();

  PrimitiveType GetCurrentPrimitiveType() const { return m_current_primitive_type; }
  void AddIndices(OpcodeDecoder::Primitive primitive, u32 num_vertices);
  // How RunVertices may CPU-cull draws with the current state. Stock is Dolphin's cull against
  // the game's projection (per-game CPUCull, outside VR). In VR the headset does not show the
  // game's projection, so only the head-following cone is used: ConeOnly for draws known to be
  // rendered from the head's point of view, ConeAndGame (cull only what is outside the cone and
  // also culled by the game's projection) for draws that may end up on the virtual screen or
  // head-locked.
  enum class CpuCullPlan : u8
  {
    None,
    Stock,
    ConeOnly,
    ConeAndGame,
  };
  CpuCullPlan GetCpuCullPlan();
  // Per-frame part of GetCpuCullPlan's decision, plus the once-a-second statistics line.
  void UpdateVRCullPolicy();
  bool AreAllVerticesCulled(VertexLoaderBase* loader, OpcodeDecoder::Primitive primitive,
                            const u8* src, u32 count, CpuCullPlan plan);
  virtual DataReader PrepareForAdditionalData(OpcodeDecoder::Primitive primitive, u32 count,
                                              u32 stride, bool cullall);
  /// Switch cullall off after a call to PrepareForAdditionalData with cullall true
  /// Expects that you will add a nonzero number of primitives before the next flush
  /// Returns whether cullall was changed (false if cullall was already off)
  DataReader DisableCullAll(u32 stride);
  void FlushData(u32 count, u32 stride);

  void Flush();
  bool HasSendableVertices() const { return !m_is_flushed && !m_cull_all; }
  // The current draw holds vertex data a hide code's pink preview matches
  // (HideObjectEngine::SetPinkPreview): it is drawn pink.
  void MarkPinkPreviewBatch() { m_pink_preview_batch = true; }

  void DoState(PointerWrap& p);

  FlushStatistics ResetFlushAspectRatioCount();

  // State setters, called from register update functions.
  void SetRasterizationStateChanged() { m_rasterization_state_changed = true; }
  void SetDepthStateChanged() { m_depth_state_changed = true; }
  void SetBlendingStateChanged() { m_blending_state_changed = true; }
  void InvalidatePipelineObject()
  {
    m_current_pipeline_object = nullptr;
    m_pipeline_config_changed = true;
  }

  // Utility pipeline drawing (e.g. EFB copies, post-processing, UI).
  virtual void UploadUtilityUniforms(const void* uniforms, u32 uniforms_size);
  void UploadUtilityVertices(const void* vertices, u32 vertex_stride, u32 num_vertices,
                             const u16* indices, u32 num_indices, u32* out_base_vertex,
                             u32* out_base_index);

  // Determine how many bytes there are in each element of the texel buffer.
  // Needed for alignment and stride calculations.
  static u32 GetTexelBufferElementSize(TexelBufferFormat buffer_format);

  // Texel buffer, used for palette conversion.
  virtual bool UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format,
                                 u32* out_offset);

  // The second set of parameters uploads a second blob in the same buffer, used for GPU texture
  // decoding for palette textures, as both the texture data and palette must be uploaded.
  virtual bool UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format,
                                 u32* out_offset, const void* palette_data, u32 palette_size,
                                 TexelBufferFormat palette_format, u32* out_palette_offset);

  // Call if active config changes
  void OnConfigChange();

  // CPU access tracking - call after a draw call is made.
  void OnDraw();

  // Call after CPU access is requested.
  void OnCPUEFBAccess();

  // Call after an EFB copy to RAM. If true, the current command buffer should be executed.
  void OnEFBCopyToRAM();

  // VR passthrough: call after an EFB copy to a texture (src_rect in native EFB coordinates).
  void OnVRTextureCopy(const MathUtil::Rectangle<int>& src_rect);

  // Call at the end of a frame.
  void OnEndFrame();

  // Called when the game writes the projection (XF registers). The Metroid Prime 2 GC profile
  // counts these loads, as Hydra's rules do.
  void OnProjectionLoaded() { m_projection_load_pending = true; }

  // The projection of the last perspective draw of the 3D scene: rendered stereo from the
  // head, not head-locked or moved to a screen. Recorded only with GazeRamCopies.
  const std::optional<std::array<float, 6>>& GetVRSceneProjection() const
  {
    return m_vr_scene_projection;
  }

  // When utility uniforms are used, the GX uniforms need to be re-written afterwards.
  static void InvalidateConstants();

  // VR frame interpolation (VR::FrameInterpolation): a backend that keeps a game frame's vertex,
  // index and constant data alive after the GPU used it, so the frame can be drawn again.
  virtual bool SupportsFrameRetention() const { return false; }
  // Frame interpolation starts recording, with nothing retained: the uniform and vertex stream
  // buffers grow to RETAINING_UNIFORM_STREAM_BUFFER_SIZE and RETAINING_VERTEX_STREAM_BUFFER_SIZE
  // once (the GPU still reads the old ones until the work recorded so far completes). They stay at
  // that size.
  virtual void PrepareFrameRetention() {}
  // The next frame's data starts with the next allocation in each stream buffer.
  virtual void MarkRetainedFrameStart() {}
  // The frame being recorded becomes the oldest one kept; the one before it is released.
  virtual void SealRetainedFrame() {}
  virtual void ClearRetainedFrames() {}
  // Bytes kept for the retained frames in the vertex, index and uniform buffers.
  virtual std::array<u32, 3> GetRetainedBytes() const { return {}; }
  // A stream buffer had to give up the retained data for an allocation.
  void OnRetainedFramesLost();
  // The source (FIFO) bytes of vertices added to the batch, while frame interpolation records:
  // the draw's mesh identity and the matrices its vertices index.
  void AddInterpolationSource(const VertexLoaderBase* loader, const u8* src, u32 count);
  // GPU addresses of the constant blocks the next GX draw uses, by the backend's constant buffer
  // slot: 0 pixel, 1 vertex, 2 custom pixel, 3 geometry. 0 = unknown.
  virtual std::array<u64, 4> GetGXConstantAddresses() const { return {}; }
  // Replay of a retained draw: bind the GX vertex and index buffers with this vertex stride, bind
  // a retained constant block, or upload a new block (returns its address, 0 on failure).
  virtual void BindRetainedGXStreams(u32 vertex_stride) {}
  virtual void BindRetainedConstants(u32 slot, u64 address) {}
  virtual u64 UploadRetainedConstants(u32 slot, const void* data, u32 size) { return 0; }
  // After a replay: the GX constant bindings it changed go back to the native frame's.
  virtual void RestoreGXConstantBindings() {}
  // The GPU work submitted so far, and whether the GPU has finished it (frame interpolation does
  // not queue a replay while the GPU has not finished the previous one).
  virtual u64 GetLastSubmittedGPUWork() const { return 0; }
  virtual bool IsGPUWorkDone(u64 work) { return true; }
  // Whether a present waits until the GPU has finished the work submitted up to the previous
  // present (Vulkan's two frames in flight). D3D12 lets DXGI queue three frames instead.
  virtual bool PresentWaitsForPreviousFrame() const { return false; }

protected:
  // Prepares the buffer for the next batch of vertices.
  virtual void ResetBuffer(u32 vertex_stride);

  // Commits/uploads the current batch of vertices.
  virtual void CommitBuffer(u32 num_vertices, u32 vertex_stride, u32 num_indices,
                            u32* out_base_vertex, u32* out_base_index);

  // Uploads uniform buffers for GX draws.
  virtual void UploadUniforms();

  // Issues the draw call for the current batch in the backend.
  virtual void DrawCurrentBatch(u32 base_index, u32 num_indices, u32 base_vertex);

  u32 GetRemainingSize() const;
  u32 GetRemainingIndices(OpcodeDecoder::Primitive primitive) const;

  void CalculateZSlope(NativeVertexFormat* format);
  void CalculateNormals(NativeVertexFormat* format);

  BitSet32 UsedTextures() const;
#ifdef ENABLE_VR
  u64 VRSkyDrawKey(u32 index_count, BitSet32 used_textures);
#endif

  u8* m_cur_buffer_pointer = nullptr;
  u8* m_base_buffer_pointer = nullptr;
  u8* m_end_buffer_pointer = nullptr;

  // Alternative buffers in CPU memory for primitives we are going to discard.
  std::vector<u8> m_cpu_vertex_buffer;
  std::vector<u16> m_cpu_index_buffer;

  Slope m_zslope = {};

  VideoCommon::GXPipelineUid m_current_pipeline_config;
  VideoCommon::GXUberPipelineUid m_current_uber_pipeline_config;
  // Shader hunter/override identities of the current specialized UIDs (CRC32 of the UID bytes and
  // family signature), computed on first use and dropped when the UID changes.
  struct CachedShaderIds
  {
    std::optional<u64> crc;
    std::optional<u64> family;
  };
  CachedShaderIds m_vs_override_ids;
  CachedShaderIds m_ps_override_ids;
  CachedShaderIds m_gs_override_ids;
  const AbstractPipeline* m_current_pipeline_object = nullptr;
  bool m_current_pipeline_is_uber = false;
  PrimitiveType m_current_primitive_type = PrimitiveType::Points;
  bool m_pipeline_config_changed = true;
  bool m_rasterization_state_changed = true;
  bool m_depth_state_changed = true;
  bool m_blending_state_changed = true;
  bool m_cull_all = false;

  IndexGenerator m_index_generator;
  CPUCull m_cpu_cull;

private:
  // Minimum number of draws per command buffer when attempting to preempt a readback operation.
  static constexpr u32 MINIMUM_DRAW_CALLS_PER_COMMAND_BUFFER_FOR_READBACK = 10;

  void RenderDrawCall(PixelShaderManager& pixel_shader_manager,
                      GeometryShaderManager& geometry_shader_manager, PrimitiveType primitive_type,
                      const AbstractPipeline* current_pipeline);
  void UpdatePipelineConfig();
  void UpdatePipelineObject();
#ifdef ENABLE_VR
  // A game's PassthroughGlows: sets the draw's VRCoverageGlow (its PS uid) and its pipeline.
  VRCoverageGlow SelectVRCoverageGlow(const PixelShaderManager& pixel_shader_manager);
#endif

  // Resolve the game's Metroid VR profile once and cache it. The game ID is constant for this
  // VertexManager's lifetime (a new game re-initializes the video backend), so this avoids a
  // per-draw GetGameID() string allocation on the render hot path.
  MetroidElementProfile GetCachedMetroidProfile();

  bool m_is_flushed = true;
  FlushStatistics m_flush_statistics = {};

  // VR head-cone CPU culling (see GetCpuCullPlan). The policy is refreshed once per frame in
  // OnEndFrame; the projection is copied when a plan is chosen.
  bool m_vr_cull_allowed = false;
  bool m_vr_cull_cone_only = false;
  std::array<std::array<float, 4>, 4> m_vr_cull_projection{};
  // The pending batch was removed by the head cone / tested with the cone only.
  bool m_vr_culled_pending = false;
  bool m_vr_cone_only_pending = false;
  // Draw calls removed by the head cone this frame. Added to m_draw_counter wherever a draw's
  // index in the frame identifies it (element matching, Metroid layers), so those match a frame
  // without culling. EFB-copy and readback bookkeeping keep the raw counter.
  u32 m_vr_culled_flushes = 0;
  struct VRCullStats
  {
    std::array<u32, 2> tested{};  // [0] = cone and game, [1] = cone only
    std::array<u32, 2> culled{};
    u32 culled_draws = 0;
    u32 misrouted = 0;  // cone-only batches a later route did not render from the head
    u32 frames = 0;
  };
  VRCullStats m_vr_cull_stats;

  // CPU access tracking
  u32 m_draw_counter = 0;
  u32 m_last_efb_copy_draw_counter = 0;
  bool m_metroid_prime1_combat_context_seen = false;
  bool m_metroid_prime1_menu_context_seen = false;
  MetroidElementProfile m_metroid_profile{};  // == MetroidElementProfile::None until resolved
  std::string m_metroid_game_id;              // Cached alongside m_metroid_profile
  bool m_metroid_profile_resolved = false;
  // Projection loads that draws used this frame (Hydra's debug_projNum), and the Metroid layer
  // of the current load for the profiles classified once per load.
  bool m_projection_load_pending = false;
  u32 m_frame_projection_loads = 0;
  // The projection load of the last draw Detect Skybox made a sky in this frame.
  std::optional<u32> m_vr_sky_projection_load;
  // The skybox detection's verdict for the draw being flushed (Detect Skybox, Sky as Passthrough).
  bool m_vr_sky_draw = false;
  // The texture cache's XFB copy count (the game frame) when a render target was last drawn
  // natively inside the displayed frame (DetectRenderTargets): its pixels are in the eyes' EFB.
  u32 m_vr_native_target_frame = 0;
  // Sky as Passthrough: the draw being flushed is a sky in the level (VR::SkyDetection:
  // IsSkyEnclosure, IsCentredSky); the verdicts learned for the scene's 3D draws; the far plane
  // most of the scene is drawn with.
  bool m_vr_sky_in_level = false;
  VR::SkyDetection::SkyVerdictCache m_vr_sky_verdicts;
  VR::SkyDetection::SceneFarTracker m_vr_scene_far;
  // Sky as Passthrough: the draw being flushed is drawn with the sky (a cloud card, the sun):
  // far, writing no depth, after a sky in the frame's background, which lasts until the first draw
  // of the 3D world that writes depth and is not a sky. Its vertices are read, for at most
  // VR_SKY_DRESSING_TESTS draws a frame.
  static constexpr u32 VR_SKY_DRESSING_TESTS = 16;
  bool m_vr_sky_dressing = false;
  bool m_vr_sky_background = true;
  bool m_vr_sky_dressing_open = false;
  u32 m_vr_sky_dressing_tests = 0;
  // Which axis of the sky model is up, observed at the frame's first sky.
  VR::SkyDetection::UpAxisEstimator m_vr_sky_up_axis;
  bool m_vr_sky_up_observed = false;
  // Sky as Passthrough: the sky model's up axis in the game's view space, and whether the draw
  // being flushed still needs its horizon (RenderDrawCall, once its eye rows are set).
  std::array<float, 3> m_vr_sky_up{};
  bool m_vr_sky_horizon_pending = false;
  // VR passthrough: the last EFB copy to a texture took the whole displayed frame, and no draw
  // came after it yet (OnVRTextureCopy).
  bool m_vr_after_frame_copy = false;
  std::optional<MetroidElementLayer> m_metroid_load_layer;
  std::optional<std::array<float, 6>> m_vr_scene_projection;
  bool m_unflushed_efb_copy = false;
  std::vector<u32> m_cpu_accesses_this_frame;
  std::vector<u32> m_scheduled_command_buffer_kicks;
  bool m_allow_background_execution = true;

  // VR frame interpolation: the texture stages and samplers BindTextures bound for the draw being
  // flushed, and the stages bound to their per-eye copy, for the draw's record.
  u32 m_interpolation_texture_mask = 0;
  u32 m_interpolation_per_eye_mask = 0;
  std::array<SamplerState, 8> m_interpolation_samplers{};
  // The draw's VR override handling puts it on a screen or head-locked: 2D content whatever its
  // projection (frame interpolation on a monitor has no VR routes to tell it by).
  bool m_interpolation_overlay = false;
  // The source vertices of the batch being built, and of the batch being flushed: a hash of their
  // bytes (mesh), of their matrix indices (topology), and the matrices they use (bit i: the matrix
  // at row i of the XF memory). The continued hashes go on from the draw recorded last, for a
  // batch that turns out to be its continuation.
  struct InterpolationSource
  {
    u64 geometry = 0;
    u64 topology = 0;
    u64 continued_geometry = 0;
    u64 continued_topology = 0;
    u64 rows_mask = 0;
    u32 vertices = 0;
  };
  InterpolationSource m_interpolation_source;
  InterpolationSource m_interpolation_flushed_source;
  // The draw recorded last, which the next batch continues when Dolphin cut it without a state
  // change (the FIFO ran dry, or an async request or a replay flushed it): its state, and its
  // source hashes and counts over all its pieces. Any flush sets it aside for the batch it
  // flushes.
  struct InterpolationLastDraw
  {
    bool valid = false;
    u64 state = 0;
    u64 texture = 0;
    u64 geometry = 0;
    u64 topology = 0;
    u64 rows_mask = 0;
    u32 vertices = 0;
    u32 indices = 0;
  };
  InterpolationLastDraw m_interpolation_last;
  InterpolationLastDraw m_interpolation_flushed_last;

  std::unique_ptr<AbstractShader> m_pink_pixel_shader;
  bool m_force_pink_ps = false;
  bool m_pink_preview_batch = false;
  u64 m_ticks_elapsed = 0;

  Common::EventHook m_frame_end_event;
  Common::EventHook m_after_present_event;
};

extern std::unique_ptr<VertexManagerBase> g_vertex_manager;
