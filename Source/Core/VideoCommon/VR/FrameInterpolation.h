// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/MathUtil.h"

class AbstractPipeline;
class AbstractTexture;
enum class EFBReinterpretType;
struct PortableVertexDeclaration;
struct SamplerState;
struct TCacheEntry;
using RcTcacheEntry = std::shared_ptr<TCacheEntry>;

// VR frame interpolation: headsets run at 72, 90 or 120 Hz while games draw 60 (or 30) frames a
// second. Each game frame is recorded as it is drawn (its draws with their resolved state, the EFB
// clears and its XFB copy), sealed at the XFB copy, and drawn again for every headset frame from
// that frame's head pose ("replay"), on the video thread between chunks of the next game frame.
// The game's own render still feeds EFB copies, readbacks and the desktop window. A frame that
// cannot be drawn again (pixels poked by the CPU, bounding box, a passthrough coverage prepass)
// falls back to the game's own frame. On a monitor (no headset) the replays are presented in the
// window at the display's rate instead. Design: docs/VR/Frame-Interpolation.md.
namespace VR::FrameInterpolation
{
// Why a recorded frame cannot be drawn again.
enum class UnsafeReason : u8
{
  None,
  EFBPoke,
  BoundingBox,
  CoveragePrepass,
  DebugDraw,
  RetentionLost,
  NoXFBCopy,
  MultipleXFBCopies,
  TooManyDraws,
  Count,
};
const char* GetUnsafeReasonName(UnsafeReason reason);

// Video thread. Whether draws are being recorded: checked on the hot path of every draw.
bool IsRecording();

// A draw's identity across frames (VR::FrameInterpolation::MatchEntry) and, for a matrix palette
// draw, the matrices its vertices use.
struct DrawIdentity
{
  u64 combined = 0;
  u64 geometry = 0;
  u64 stable = 0;
  u64 rows_mask = 0;
  // The pipeline state and textures alone, whatever the mesh and its size.
  u64 family = 0;
  // The pipeline state, the vertex count and the topology, whatever the textures: a mesh the game
  // transforms itself whose texture is animated (Sonic Adventure 2's Chaos bodies).
  u64 shape = 0;
  // The mesh alone (its vertices, their count and the topology), whatever the pipeline state and
  // textures: a character whose material flashes (Kirby Air Ride's riders).
  u64 mesh = 0;
  // The pipeline state without the pixel shader, blending and depth state, with the textures, the
  // size and the topology: a mesh whose material changes while its vertex arrays move (Need for
  // Speed Carbon's car).
  u64 form = 0;
};

// What RenderDrawCall knows about a draw, recorded after its uniforms and vertices were committed.
struct DrawRecordInput
{
  const AbstractPipeline* pipeline = nullptr;
  u32 base_vertex = 0;
  u32 base_index = 0;
  u32 num_indices = 0;
  u32 vertex_stride = 0;
  // Bound texture stages, and those bound to their entry's per-eye texture (PerEyeScreenCopies).
  u32 texture_mask = 0;
  u32 per_eye_texture_mask = 0;
  // Its VR override handling puts it on a screen or head-locked (2D content, whatever its
  // projection).
  bool overlay = false;
  const std::array<SamplerState, 8>* samplers = nullptr;
  DrawIdentity identity;
  // Dolphin cuts a batch without a state change when the FIFO runs dry or an async request (a
  // replay among them) flushes it. When this batch may continue the draw recorded just before
  // (the same pipeline state and textures): the identity of the two as one draw, else nullptr.
  const DrawIdentity* continued = nullptr;
  // The draw's vertices in the backend's format (CPU-visible), vertex_count of them: a mesh the
  // game transforms itself (an identity position matrix, the vertices in view space: Sonic's
  // body) is blended vertex by vertex.
  const u8* vertices = nullptr;
  u32 vertex_count = 0;
  const PortableVertexDeclaration* vertex_declaration = nullptr;
  // Its number in the frame (VertexManagerBase's draw counter: VR_DRAW #n, the agent capture's
  // index), for the diagnostics.
  u32 draw_index = 0;
  // Drawn as lines or points (the game's primitive: the pipeline has triangles once the vertex
  // shader expands them). Sparks and arcs that keep the game's frame (RetainedDraw).
  bool lines_or_points = false;
};
enum class RecordedDraw : u8
{
  None,
  // A draw of its own.
  New,
  // Another piece of the draw recorded just before (DrawRecordInput::continued).
  Continued,
};
RecordedDraw RecordDraw(const DrawRecordInput& input);
// EFB clears, target_rc in framebuffer pixels. full: the whole EFB (the draws before it are not
// needed by a replay).
void RecordClear(const MathUtil::Rectangle<int>& target_rc, bool color_enable, bool alpha_enable,
                 bool z_enable, u32 color, u32 z, bool full);
// The VR clear of every EFB attachment at a frame's first draw.
void RecordFullClear(float far_depth);
// An EFB pixel format conversion (FramebufferManager::ReinterpretPixelDataNow).
void RecordReinterpret(EFBReinterpretType convtype);
// The XFB copy pass of the frame (TextureCacheBase::CopyEFBToCacheEntry), redone by replays.
void RecordXFBCopy(const AbstractPipeline* pipeline, const void* uniforms, u32 uniforms_size,
                   bool linear_filter, const MathUtil::Rectangle<int>& resolve_rect,
                   const RcTcacheEntry& xfb_entry, bool uses_coverage);
// An EFB copy to a texture (TextureCacheBase::CopyEFBToCacheEntry), redone by replays into a
// texture of their own that the frame's later draws sample instead of destination.
void RecordTextureCopy(const AbstractPipeline* pipeline, const void* uniforms, u32 uniforms_size,
                       bool linear_filter, const MathUtil::Rectangle<int>& resolve_rect,
                       bool is_depth, const AbstractTexture& destination, u32 address,
                       bool uses_coverage);
void MarkFrameUnsafe(UnsafeReason reason);

// An XFB copy (BPStructs), before the frame-end event. ends_frame: it ends the game frame, which
// is sealed; else the game goes on drawing the picture (VR::XFBFrameTracker) and the frame goes on
// too.
void Seal(bool ends_frame);
// Retained frames become invalid (EFB recreated, config change, savestate, session change).
void DropFrames(const char* why);
// A stream buffer had to overwrite retained data.
void OnRetentionLost();

// The thread that runs the video backend: the GPU loop in dual core (whether emulation runs:
// replays stop while paused), the CPU thread in single core (Fifo's GPU slices and CoreTiming's
// throttle wait).
void SetEmulationRunning(bool running);
void ServiceReplayRequest();
// A replay request (or a self-test replay) waits to be served. The video backend's thread.
bool HasPendingRequest();
// On a monitor, the pacer's request waits for the display to show the previous replay: the GPU
// loop calls ServiceReplayRequest again soon, rather than sleeping. The video backend's thread.
bool WaitsForDisplay();
// Interpolation runs (recording frames and answering requests). The video backend's thread.
bool IsActive();
// The frames sealed so far, each one a diagnostics sequence would have given (the numbering of
// an issue report's recording/frames/). Any thread.
u64 GetSealedFrames();

// Present(): the headset is fed by replays, so the game's frame is not published.
bool ReplacesNativePublish();
// Present(): on a monitor, replays present the window at the chosen rate, so the game's present
// leaves it alone.
bool ReplacesWindowPresent();

// Video backend shutdown.
void Shutdown();

// ---- Diagnostics (the Issue Report, the agent tools) ----

// What the interpolation did with one frame: its draws' pairs and blends, and the frame drawn
// between the previous one and it at chosen weights.
struct DiagnosticsRequest
{
  // The replays' weights (0: the previous frame's place, 1: this frame's). Weight 1 is drawn too
  // unless replay_frame is false.
  std::vector<float> weights;
  // The images' width at most (0: the XFB's).
  u32 max_width = 0;
  bool images = true;
  // The frame is the agent capture's draw-ID frame: the EFB colour is frozen, so its XFB copy
  // holds the previous picture and "game" is left out ("frame", the replay at weight 1, stands
  // for it).
  bool draw_id_frame = false;
  // The draws' rows (FrameDiagnostics::draws).
  bool draws = true;
  // The replay at weight 1 ("frame").
  bool replay_frame = true;
  // The right eye's images too, in a stereo session.
  bool right_eye = true;
  // No replays for a frame that does not blend with the previous one (a camera cut, a frame that
  // cannot be drawn again): the headset shows the frame itself then.
  bool replays_only_when_blended = false;
};
struct DiagnosticImage
{
  // "previous" (the game's picture of the frame before), "game" (the game's picture of the frame),
  // "w0.50" (a replay at that weight), "frame" (a replay at weight 1).
  std::string name;
  float weight = 1.0f;
  // 0: the left eye (or mono), 1: the right one.
  u32 layer = 0;
  u32 width = 0;
  u32 height = 0;
  // RGB8, rows top to bottom.
  std::vector<u8> rgb;
};
struct DrawDiagnostic
{
  // The draw's number in the frame (VR_DRAW #n, the agent capture's index), and its last piece's
  // (a batch Dolphin cut in several).
  u32 first_index = 0;
  u32 last_index = 0;
  // Its blend and why, its partner, its camera and identities: one line.
  std::string text;
};
struct FrameDiagnostics
{
  u64 id = 0;
  // The frame's number among the frames interpolation sealed (consecutive frames: n, n + 1).
  u64 sequence = 0;
  // It blends with the previous frame (the replays show the motion between them).
  bool blended = false;
  // The frame: its sequence, whether it was paired with the previous one, the counts.
  std::string summary;
  std::vector<DrawDiagnostic> draws;
  std::vector<DiagnosticImage> images;
  // Why there are no diagnostics, or no images (empty: none missing).
  std::string error;

  const DrawDiagnostic* FindDraw(u32 index) const;
};
// Video thread. The frame being recorded now (the one an agent capture starting at this frame end
// records) gets diagnostics once it is sealed and matched (published with this id). A frame not
// recorded publishes an error at once.
void RequestDiagnostics(u64 id, const DiagnosticsRequest& request);
// Any thread.
std::shared_ptr<const FrameDiagnostics> GetLastDiagnostics();
// Any thread. Diagnostics of every frame recorded from the next one on, until
// StopDiagnosticsSequence (the issue report's frames of a recording): each goes to `sink` on the
// video thread once drawn, in order. A frame's "previous" image comes only when the frame before
// it was not given (the first one, or after a gap). Frames that cannot be drawn again come with
// their pictures and an error.
using DiagnosticsSink = std::function<void(std::shared_ptr<FrameDiagnostics>)>;
void StartDiagnosticsSequence(const DiagnosticsRequest& request, DiagnosticsSink sink);
// Any thread. The sink may still be called once by a frame being drawn when this returns.
void StopDiagnosticsSequence();
// Any thread: whether interpolation runs (or why not), and its last statistics windows (the
// XRInterp log line's contents, kept whether the log is on or not).
std::string GetStatusText();
}  // namespace VR::FrameInterpolation
