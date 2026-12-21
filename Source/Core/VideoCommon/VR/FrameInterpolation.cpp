// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/FrameInterpolation.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/CPUDetect.h"
#include "Common/CommonPaths.h"
#include "Common/Contains.h"
#include "Common/FileUtil.h"
#include "Common/Intrinsics.h"
#include "Common/Logging/Log.h"
#include "Common/Thread.h"
#include "Common/Timer.h"
#include "Core/HW/VideoInterface.h"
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
#include "VideoCommon/PerformanceMetrics.h"
#include "VideoCommon/Present.h"
#include "VideoCommon/RenderState.h"
#include "VideoCommon/TextureCacheBase.h"
#include "VideoCommon/VR/AgentCapture.h"
#include "VideoCommon/VR/DisplayRefresh.h"
#include "VideoCommon/VR/FrameInterpolationMath.h"
#include "VideoCommon/VR/InterpolationCameraSource.h"
#include "VideoCommon/VR/InterpolationScopes.h"
#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VR/VRFrameRegion.h"
#include "VideoCommon/VertexManagerBase.h"
#include "VideoCommon/VertexShaderManager.h"
#include "VideoCommon/VideoCommon.h"
#include "VideoCommon/VideoConfig.h"
#include "VideoCommon/XFMemory.h"

namespace VR::FrameInterpolation
{
namespace
{
// A frame with more draws than this is not replayed (the records would cost more than the frame).
constexpr size_t MAX_RECORDED_DRAWS = 16384;
// Two seals closer than this belong to one picture made of several XFB copies.
constexpr u64 MIN_SEAL_INTERVAL_US = 4000;
// A game that draws many pictures per headset frame (Scarface's loading screens: 142 XFB copies a
// field, each picture redrawn whole) has nothing to interpolate: this many such seals within the
// window keep the replays off for FAST_FRAMES_HOLD_US. The headset's pacing then waits for the
// game's frames: its frame-first cycles, xrEndFrame every display period while the GPU was
// seconds behind, lost the Vulkan device on Virtual Desktop.
constexpr u32 FAST_FRAMES_SEALS = 10;
constexpr u64 FAST_FRAMES_WINDOW_US = 100'000;
constexpr u64 FAST_FRAMES_HOLD_US = 1'000'000;
constexpr u64 LOG_INTERVAL_US = 1'000'000;

// A vertex constant block as the frame uploaded it.
using VSBlock = VertexShaderConstants;

// The EFB's far depth on this backend, as the game clears it
// (FramebufferManager::ClearEFBForOpenXR).
float FarDepth()
{
  return g_backend_info.bSupportsReversedDepthRange ? MAX_EFB_DEPTH : 1.0f - MAX_EFB_DEPTH;
}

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
  // A mesh the game moved itself (its vertices in view space): each vertex's position and normal
  // blended (Frame::previous_vertices).
  Vertices,
  // Vertices the game put near the camera for this frame's matrix (RetainedDraw::proxy_scale):
  // they move as their matrix's origin does on screen, its motion's translation scaled down to
  // them, with the camera's in it (not in the eye rows).
  Proxy,
};
constexpr std::array<const char*, 5> BLEND_NAMES = {"none", "rigid", "palette", "vertices",
                                                    "proxy"};

// The rule that last decided a draw's blend (diagnostics only: FrameDiagnostics).
enum class Note : u8
{
  None,
  // 2D, a screen or head-locked content: drawn as in the frame.
  NotInterpolable,
  // An effect drawn around a point of its own (InterpolationScopes anchor): never paired.
  Anchor,
  NoPartner,
  // The camera cut: the frame as it is.
  Cut,
  // Particles (RetainedDraw::sprites), and meshes of a family whose vertex count keeps changing.
  Sprites,
  UnstableFamily,
  // Lines or points the game moved by their vertices (RetainedDraw::lines_or_points): the game's
  // frame.
  LineParticles,
  // Vertex blends (PrepareVertexBlend): another vertex layout than its partner's, still, listed
  // anew in place, vertices further than the mesh is wide, vertices that jumped, another shape.
  VertexLayout,
  VertexStill,
  Reordered,
  VerticesTooFar,
  VerticesJumped,
  ShapeChanged,
  VertexBlend,
  // A mesh under a matrix still in the world whose vertices the game rewrote: blended in its model
  // space (BlendRewrittenMesh).
  RewrittenMesh,
  // One matrix: a looping animation back at its start, still in the world, off its partner's
  // course, back where a look-alike was two frames ago, a motion the gate refused, blended.
  Wrap,
  Still,
  // The same matrix in both frames' view space while the camera moved: it rides with the camera;
  // paired there past the gate and blended there.
  CameraLocked,
  CameraLockedBlend,
  // The matrix turned the mesh onto itself (one of its symmetries): still.
  TurnedOntoItself,
  Jump,
  EveryOtherFrame,
  TooFar,
  Rigid,
  // A palette: its rows did not pass the gate, still, blended; where it was in view space while
  // the camera moved (it rides with the camera), blended there.
  PaletteTooFar,
  PaletteStill,
  Palette,
  PaletteCameraLocked,
  // Moved as another draw with its matrix (MatrixMotions).
  SameMatrix,
  // A piece split off the draw next to it: from that draw's partner's matrix (SplitPieceOf).
  SplitPiece,
  // An object the game switched to another level of detail: from the previous object's matrix
  // (PairSwitchedObjects).
  DetailSwitch,
  // An anchor moved by its point's step; a follower of the blended meshes it touches; a layer moved
  // by what it surrounds; a character's part moved by its step; a mesh moved with the draw it
  // touches (SpriteFollowStep); a mesh in pieces whose pieces moved with the draws they touch.
  AnchorMoved,
  Follower,
  Layer,
  CharacterStep,
  MeshFollowed,
  PiecesFollowed,
  // A near-camera proxy (NearCameraProxy): its matrix's motion scaled down.
  Proxy,
  // Matched, but no vertex copy to blend (the vertex budget, or vertex blends off).
  NoVertices,
  Count,
};
constexpr std::array<const char*, static_cast<size_t>(Note::Count)> NOTE_NAMES = {
    "-",
    "not interpolable (2D, screen or head-locked)",
    "anchor (not paired)",
    "no partner",
    "camera cut",
    "particles",
    "unstable family",
    "lines or points (sparks: the game's frame)",
    "vertex layout differs",
    "vertices still",
    "reordered in place",
    "vertices too far",
    "vertices jumped",
    "shape changed",
    "vertex blend",
    "rewritten mesh (vertex blend in its model space)",
    "animation wrap",
    "still",
    "locked to the camera",
    "locked to the camera, blended in view space",
    "turned onto itself",
    "jumped off course",
    "every other frame",
    "motion refused by the gate",
    "rigid",
    "palette refused by the gate",
    "palette still",
    "palette",
    "palette locked to the camera",
    "same matrix as a blended draw",
    "a piece of its neighbour's partner",
    "another level of detail of an object of the previous frame",
    "anchor moved by its point",
    "follower",
    "layer moved",
    "character's step",
    "moved with the draw it touches",
    "its pieces moved with the draws they touch",
    "near-camera proxy",
    "no vertex copy",
};

// The identity its partner was found by (MatchFrames compares them in this order).
enum class PairedBy : u8
{
  None,
  Combined,
  Geometry,
  Stable,
  Family,
  Shape,
  Mesh,
  Form,
  // A piece of a draw of the previous frame (SplitPieceOf).
  Piece,
  // The previous object of another level of detail (PairSwitchedObjects).
  Detail,
  Other,
};
constexpr std::array<const char*, 11> PAIRED_BY_NAMES = {
    "-",    "combined", "geometry", "stable",          "family", "shape",
    "mesh", "form",     "piece",    "level of detail", "other"};

// A GX draw as RenderDrawCall issued it. Its vertices, indices and constant blocks stay in the
// backend's stream buffers (retention); its textures are kept by holding their cache entries.
struct RetainedDraw
{
  const AbstractPipeline* pipeline = nullptr;
  u32 base_vertex = 0;
  u32 base_index = 0;
  u32 num_indices = 0;
  u32 vertex_stride = 0;
  // Its vertices in the stream buffer (this first piece's).
  u32 piece_vertices = 0;
  // A batch Dolphin cut without a state change continues the draw (DrawRecordInput::continued):
  // its other pieces, each with its own vertices and indices, and its own pixel blocks.
  struct Piece
  {
    u32 base_vertex = 0;
    u32 base_index = 0;
    u32 num_indices = 0;
    u32 vertex_count = 0;
    u64 pixel_constants = 0;
    u64 custom_pixel_constants = 0;
    // Its number in the frame (DrawRecordInput::draw_index).
    u32 draw_index = 0;
  };
  std::vector<Piece> pieces;
  // Its number in the frame (DrawRecordInput::draw_index; the first piece's).
  u32 draw_index = 0;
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
  u64 family_id = 0;
  u64 shape_id = 0;
  u64 mesh_id = 0;
  u64 form_id = 0;
  u64 rows_mask = 0;
  bool interpolable = false;
  // Orthographic, drawn as the game draws it (any such draw on a monitor; in VR, the render-target
  // route): it may be a pass of a 3D scene into a texture (MarkTexturePasses).
  bool native_orthographic = false;
  // Seen orthographically in a pass the game copies to a texture: a shadow map rendered from the
  // light (MarkTexturePasses). It blends by its own two matrices, without a camera.
  bool texture_pass = false;
  // In a pass into a texture that shares its viewport with another such pass of the frame: the
  // address of the copy that ends it (MarkTexturePasses; 0: none). Its own camera and partners.
  u32 pass = 0;
  // Detect Skybox's verdict (VR: GeometryShaderManager), IsSkybox.
  bool skybox = false;
  // Its partner's vertex block (Frame::previous_vs_blocks), -1: none. On a monitor the game's
  // projection is drawn, and blended between the two (Mario Kart Wii widens it with speed).
  s32 partner_vs_block = -1;
  Affine transform{};
  // Where the draw goes next frame at the same step: its transform, or for a mesh the game builds
  // in view space its match_transform (the centre of its vertices).
  Affine predicted{};
  bool has_prediction = false;
  // From the partner in the previous frame to this draw.
  Blend blend = Blend::None;
  AffinePair position_pair{};
  AffinePair normal_pair{};
  bool normal_blend = false;
  u32 previous_vs_block = 0;
  // Frame::cameras: the camera motion it moves with (interpolable draws of a viewport whose motion
  // was found), or -1.
  s8 camera = -1;
  // Its vertices are far closer to the camera than its matrix puts its origin (NearCameraProxy):
  // their distance over the origin's, else 0.
  float proxy_scale = 0.0f;
  // A mesh the game moved itself made of sprites facing the camera (IsSpriteMesh): particles. Which
  // sprite is which is not known from one frame to the next, so they keep the game's frame.
  bool sprites = false;
  // Drawn as lines or points (DrawRecordInput::lines_or_points): sparks, arcs, rain. A mesh of
  // them the game moved itself keeps the game's frame too: no vertex blend, no motions of its
  // pieces. Metroid Prime's Space Pirate Frigate draws its sparks a few lines to a draw, many draws
  // under their emitter's matrix, rewritten every frame; a draw's lines are other sparks in the
  // next frame (or dead ones, collapsed at the emitter). Blended vertex by vertex, they swept
  // across the headset's view as long lines, fanned out from the emitter, and a line, drawn as a
  // quad a few pixels wide, whose end came near the eye covered the view with a quad of its colour.
  bool lines_or_points = false;
  // Locked to the camera (the same matrix in both frames' view space): the next frame expects it
  // where it is in view space, not in the world.
  bool camera_locked = false;
  // Blend::Proxy: whether position_pair holds its matrix's own motion (else it moved with the
  // camera alone).
  bool proxy_moved = false;
  // A mesh the game transforms itself (identity position matrix): a copy of its vertices, where
  // their float3 position and normal are (-1: none), and Frame::previous_vertices for its blend.
  std::vector<u8> cpu_vertices;
  // The sum of their positions, kept as the draw's batches join it (UpdateVertexCentre).
  std::array<float, 3> cpu_vertex_sum{};
  // A mesh under one matrix whose vertices the game rewrites (CopyRewrittenVertices): a copy of
  // them for a vertex blend in its model space. vertex_count and the offsets describe it too;
  // cpu_vertices, which marks the meshes the game transforms itself, stays empty. It is known by
  // its first batch's stable identity: the draw's changes as its later batches join it.
  std::vector<u8> rewritten_vertices;
  u64 first_batch_stable_id = 0;
  u32 vertex_count = 0;
  s32 position_offset = -1;
  s32 normal_offset = -1;
  u32 previous_vertices = 0;
  // What the pairing compares: the transform, or for such a mesh the centre of its vertices.
  Affine match_transform{};
  // A small mesh under one matrix: its vertices' positions (x, y, z each; its pieces' in order),
  // to tell when the game moved a piece by rewriting them, and those pieces (PrepareOwnMotions):
  // the piece (0: the draw's first batch, k: pieces[k - 1]), its centre, and its motion about it
  // from the previous frame to this one (the matrix's and its vertices').
  struct OwnMotion
  {
    u32 piece = 0;
    std::array<float, 3> centre{};
    AffinePair pair;
  };
  std::vector<float> model_positions;
  std::vector<OwnMotion> own_motions;
  // A small mesh under one matrix: the box of its vertices in model space (its pieces' too), and
  // its centre when the matrix's origin lies outside the mesh, else the origin (MeshPivot). The
  // pairing places the draw there; a pair turns about it when it moved less than the origin
  // (PairPivot).
  std::array<float, 3> model_low{};
  std::array<float, 3> model_high{};
  bool model_box = false;
  std::array<float, 3> pivot{};
  // The game object that drew it, when a VR patch tells (InterpolationScopes).
  InterpolationScopes::Scope scope;
  // Texture coordinates the vertex shader generates (XF numTexGen): the texture matrices in use.
  u8 tex_gens = 0;
  // Diagnostics (FrameDiagnostics): its partner (an index in the previous frame's draws, -1: none)
  // and that one's number in its frame, the identity that paired them, and the rule that decided
  // its blend.
  s32 partner = -1;
  u32 partner_draw_index = 0;
  PairedBy paired_by = PairedBy::None;
  Note note = Note::None;
};

// Two keys in one (never 0: 0 means unknown).
u64 MixKeys(u64 a, u64 b)
{
  u64 x = a ^ (b + 0x9E3779B97F4A7C15ull + (a << 6) + (a >> 2));
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  x ^= x >> 31;
  return x != 0 ? x : 1;
}

// The game object a draw is in and its part (InterpolationScopes), as a key: 0 when a VR patch
// did not tell.
u64 ScopeKey(const RetainedDraw& d)
{
  if (d.scope.kind == InterpolationScopes::Kind::None || d.scope.id == 0)
    return 0;
  return MixKeys(MixKeys(0x5C09E5ull, d.scope.id),
                 (static_cast<u64>(d.scope.kind) << 16) | d.scope.part);
}

// What the every-other-frame check compares a one-matrix draw with: the earlier draws of the same
// material, of its own object when a VR patch tells which.
u64 EarlierKey(const RetainedDraw& d)
{
  const u64 scope = ScopeKey(d);
  return scope != 0 && d.stable_id != 0 ? MixKeys(scope, d.stable_id) : d.stable_id;
}

// A vertex-blended draw's partner in the previous frame: its positions and normals in the current
// frame's view space (3 floats a vertex).
struct PreviousVertices
{
  std::vector<float> positions;
  std::vector<float> normals;
  // The mesh turned as a whole (FitVertexTurn): blended about its centre, not in straight lines.
  std::optional<VertexTurn> turn;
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
  // Its address in the console's memory.
  u32 address = 0;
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

// The draws of a frame drawn with the game camera's view alone (RenderWare's level): their matrix,
// the viewports they are in (ViewportKey: a game may move its viewport, a screen shake) and how
// many.
struct ViewDraws
{
  Affine view{};
  std::vector<u64> viewports;
  u32 draws = 0;
};

// A one-matrix draw of the frame before (Frame::earlier): its stable identity and its matrix.
struct EarlierDraw
{
  u64 key = 0;
  Affine transform{};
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
  // The depth a replay starts from, and the one a full clear writes. A frame without a full clear
  // (Super Mario Galaxy resets its EFB with a quad, which its VR profile skips) starts far: 0 is
  // the near plane on backends with a reversed depth range, and every depth-tested draw failed.
  float full_clear_depth = 0.0f;
  // Replays start at the last command that clears the whole EFB: the draws before it are hidden.
  u32 first_command = 0;
  std::optional<XFBCopyPass> xfb;
  u32 xfb_copies = 0;
  UnsafeReason unsafe = UnsafeReason::None;
  OpenXRManager::RigSnapshot rig{};
  // The previous frame's rig (a Camera Anchor moves with the scene: it is blended too).
  OpenXRManager::RigSnapshot previous_rig{};
  // The head pose its draws were rendered from (diagnostic replays are drawn from it).
  std::array<XREyeView, 2> rendered_views{};
  u64 sequence = 0;
  // Its draws were paired with the frame sealed before it; the camera cut (MatchWithPrevious).
  bool continuous = false;
  bool cut = false;
  // Diagnostics were asked for it (RequestDiagnostics): their id.
  u64 diagnostics_id = 0;
  // Recorded during a diagnostics sequence (StartDiagnosticsSequence).
  bool in_sequence = false;
  u32 matched = 0;
  u32 blended = 0;
  u32 wrap_cuts = 0;
  // Viewports whose camera cut while the scene's did not: their draws drawn as in the frame.
  u32 viewport_cuts = 0;
  // The game camera's motion from the previous frame, per viewport (RetainedDraw::camera), and
  // the viewports that had draws to find it from.
  std::vector<CameraBlend> cameras;
  u32 camera_groups = 0;
  // The viewports without a camera estimate: too few pairs, or no motion dominant enough (with
  // what the estimate saw summed, for the log).
  u32 camera_few = 0;
  u32 camera_split = 0;
  // Viewports whose camera was the far motion over a larger near group (the world over the team).
  u32 camera_far = 0;
  u64 camera_split_pairs = 0;
  u64 camera_split_inliers = 0;
  u64 camera_split_runner_up = 0;
  double camera_split_distance = 0.0;
  double camera_split_runner_up_distance = 0.0;
  // The game camera's views a VR patch read in the last fields when the frame was sealed
  // (VR::InterpolationCameraSource), and the frame's own (FindViewDraws).
  std::vector<Affine> engine_views;
  InterpolationCameraSource::CutRule engine_cuts = InterpolationCameraSource::CutRule::Travel;
  std::optional<ViewDraws> engine_view;
  // Its draws' matrices before and now (one matrix, a partner in the previous frame): the next
  // frame finds the draws that stayed put in the world from them (FindCameraMotion).
  std::vector<ViewPair> view_pairs;
  // The meshes the game transforms itself (draws) that moved by the game's camera from the views
  // read: they stayed put in the world, and give the next frame's camera when its view is not read
  // yet (FindCameraMotion).
  std::vector<u32> settled_meshes;
  // The game camera's motion from the previous frame to this one, when known.
  std::optional<Affine> engine_step;
  // Viewports whose camera came from the game, and what the estimate from the draws found there
  // (the same motion or another); viewports left without a camera because the estimate is off.
  u32 camera_engine = 0;
  u32 camera_engine_agreed = 0;
  u32 camera_engine_differed = 0;
  u32 camera_estimate_off = 0;
  std::vector<PreviousVertices> previous_vertices;
  // Vertices copied for vertex blends (a budget: they are read back from GPU upload memory).
  u32 copied_vertices = 0;
  u32 vertex_blended = 0;
  // Meshes without a blend of their own that moved as the blended meshes they touch.
  u32 followers = 0;
  // Vertex blends turned as a whole (PreviousVertices::turn), and one-matrix pairs split with the
  // stretch last (AffinePair::left).
  u32 vertex_turns = 0;
  u32 left_splits = 0;
  // Vertex blends refused because the mesh's shape changed (ShapeChanged); layers of an effect,
  // and those moved in one piece by what they surround (FollowBlendedMeshes).
  u32 shape_changes = 0;
  u32 layers = 0;
  u32 settled_layers = 0;
  // Meshes of sprites facing the camera (RetainedDraw::sprites), and the meshes the game builds in
  // view space moved with the draw they touch (SpriteFollowStep).
  u32 sprite_meshes = 0;
  u32 meshes_followed = 0;
  // Positions copied of small meshes under one matrix (a budget, as copied_vertices), and their
  // pieces the game moved by rewriting their vertices (PrepareOwnMotions).
  u32 copied_model_vertices = 0;
  u32 rewritten = 0;
  // Meshes under a matrix still in the world whose vertices changed (their first batch's stable id
  // and their own -> 0 when they moved or it is not known, else the matches since they were found
  // in place):
  // the frames after this match copy the vertices of those that moved (BlendRewrittenMesh). The
  // vertices copied of them (a budget), and the meshes blended.
  std::unordered_map<u64, u8> rewritten_meshes;
  u32 copied_rewritten_vertices = 0;
  u32 rewritten_meshes_blended = 0;
  // Vertices read for the boxes of small one-matrix meshes (a budget), and the draws turned about
  // their mesh's centre (RetainedDraw::pivot).
  u32 boxed_vertices = 0;
  u32 pivots = 0;
  // Pairs whose draw jumped off its partner's course (JumpedOffCourse: another piece that looks the
  // same, or one the game sent back to its start), and pairs of a draw the game shows every other
  // frame (BackWhereItWas): drawn as in the frame.
  u32 jumps = 0;
  u32 every_other_frame = 0;
  // The previous frame's one-matrix draws in this frame's view space, sorted by their stable
  // identity: the next frame finds the draws shown every other frame from them.
  std::vector<EarlierDraw> earlier;
  // The points the game objects of its draws carried (InterpolationScopes: a character's centre,
  // a shield's point), world space; draws tagged by scope, and markers that did not nest.
  std::vector<InterpolationScopes::Point> points;
  u32 scoped_draws = 0;
  u32 scopes_unbalanced = 0;
  // Draws of objects that drew in both frames (paired within their object), and those paired.
  u32 named = 0;
  u32 named_paired = 0;
  // Draws paired with a partner in another pipeline state (MatchEntry::mesh).
  u32 state_changes = 0;
  // Draws of orthographic passes into a texture (RetainedDraw::texture_pass).
  u32 texture_passes = 0;
  // Passes into textures told apart by their copy (RetainedDraw::pass).
  u32 keyed_passes = 0;
  // Meshes the game transforms itself listed anew in place (ReorderedInPlace): kept still.
  u32 reordered = 0;
  // Draws of effects drawn around a point of their own (InterpolationScopes anchors), and of those
  // moved by its step.
  u32 anchors = 0;
  u32 anchors_moved = 0;
  // Characters followed (InterpolationScopes' players with a point in both frames), the draws of
  // their parts, pairs of parts an off-course or every-other-frame refusal would have left out, and
  // parts nothing placed while their character moved, and of those, moved by its step.
  u32 characters = 0;
  u32 character_parts = 0;
  u32 character_pairs = 0;
  u32 character_unplaced = 0;
  u32 character_steps = 0;
  // Batches Dolphin cut that were recorded as pieces of the draw before them.
  u32 pieces = 0;
  // Draws that moved with another draw of the same matrix (MatrixMotions).
  u32 mapped = 0;
  // Draws that were pieces of their neighbour's partner (SplitPieceOf).
  u32 split_pieces = 0;
  // Draws of objects switched to another level of detail (PairSwitchedObjects).
  u32 detail_switches = 0;
  // Draws locked to the camera (the same matrix in both frames' view space).
  u32 camera_locked = 0;
  // Draws whose matrix turned their mesh onto itself (TurnedOntoItself).
  u32 turned_onto_itself = 0;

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
    full_clear_depth = FarDepth();
    first_command = 0;
    xfb.reset();
    xfb_copies = 0;
    unsafe = UnsafeReason::None;
    rig = {};
    previous_rig = {};
    rendered_views = {};
    sequence = 0;
    continuous = false;
    cut = false;
    diagnostics_id = 0;
    in_sequence = false;
    matched = 0;
    blended = 0;
    wrap_cuts = 0;
    viewport_cuts = 0;
    cameras.clear();
    camera_groups = 0;
    camera_few = 0;
    camera_split = 0;
    camera_far = 0;
    camera_split_pairs = 0;
    camera_split_inliers = 0;
    camera_split_runner_up = 0;
    camera_split_distance = 0.0;
    camera_split_runner_up_distance = 0.0;
    engine_views.clear();
    engine_cuts = InterpolationCameraSource::CutRule::Travel;
    engine_view.reset();
    view_pairs.clear();
    settled_meshes.clear();
    engine_step.reset();
    camera_engine = 0;
    camera_engine_agreed = 0;
    camera_engine_differed = 0;
    camera_estimate_off = 0;
    previous_vertices.clear();
    copied_vertices = 0;
    vertex_blended = 0;
    followers = 0;
    vertex_turns = 0;
    left_splits = 0;
    shape_changes = 0;
    layers = 0;
    settled_layers = 0;
    sprite_meshes = 0;
    meshes_followed = 0;
    copied_model_vertices = 0;
    rewritten = 0;
    rewritten_meshes.clear();
    copied_rewritten_vertices = 0;
    rewritten_meshes_blended = 0;
    boxed_vertices = 0;
    pivots = 0;
    jumps = 0;
    every_other_frame = 0;
    earlier.clear();
    points.clear();
    scoped_draws = 0;
    scopes_unbalanced = 0;
    named = 0;
    named_paired = 0;
    state_changes = 0;
    texture_passes = 0;
    keyed_passes = 0;
    reordered = 0;
    anchors = 0;
    anchors_moved = 0;
    characters = 0;
    character_parts = 0;
    character_pairs = 0;
    character_unplaced = 0;
    character_steps = 0;
    pieces = 0;
    mapped = 0;
    split_pieces = 0;
    detail_switches = 0;
    camera_locked = 0;
    turned_onto_itself = 0;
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
  // Frame::cameras: the game camera's rows see the scene from the replay's camera (-1: the
  // frame's).
  s8 camera = -1;
  // The draws' mirror the camera was turned into (DrawMirror).
  u8 mirror = 0;
  std::array<std::array<float, 4>, 4> game_projection{};
  std::array<std::array<float, 4>, 2> game_z{};
  std::array<std::array<float, 4>, 4> tracked_projection{};
  std::array<std::array<float, 4>, 2> tracked_z{};
};

// The matching of a sealed frame with the one before (MatchWithPrevious: the camera, the pairs,
// the blends) on a thread of its own: the video thread seals and goes on decoding the next frame
// (Sonic Adventure DX: 2.5 ms a frame, a tenth of the thread), and the replays of the frame wait
// for the match (in the request mailbox, polled between FIFO chunks).
class MatchWorker
{
public:
  ~MatchWorker() { Stop(); }

  // Runs the job on the worker (started on first use). Not while one runs: Wait() first.
  void Run(std::function<void()> job)
  {
    std::unique_lock<std::mutex> lock(m_mutex);
    if (!m_thread.joinable())
      m_thread = std::thread(&MatchWorker::Loop, this);
    m_job = std::move(job);
    m_busy.store(true, std::memory_order_release);
    m_cv.notify_all();
  }
  bool IsBusy() const { return m_busy.load(std::memory_order_acquire); }
  // Returns once the job is done (its writes visible).
  void Wait()
  {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_cv.wait(lock, [this] { return !m_busy.load(std::memory_order_acquire); });
  }
  void Stop()
  {
    {
      std::unique_lock<std::mutex> lock(m_mutex);
      m_cv.wait(lock, [this] { return !m_busy.load(std::memory_order_acquire); });
      m_quit = true;
      m_cv.notify_all();
    }
    if (m_thread.joinable())
      m_thread.join();
    m_quit = false;
  }

private:
  void Loop()
  {
    Common::SetCurrentThreadName("VR interpolation matcher");
    std::unique_lock<std::mutex> lock(m_mutex);
    while (true)
    {
      m_cv.wait(lock, [this] { return m_quit || m_busy.load(std::memory_order_acquire); });
      if (m_quit)
        return;
      const std::function<void()> job = std::move(m_job);
      lock.unlock();
      job();
      lock.lock();
      m_busy.store(false, std::memory_order_release);
      m_cv.notify_all();
    }
  }

  std::thread m_thread;
  std::mutex m_mutex;
  std::condition_variable m_cv;
  std::function<void()> m_job;
  std::atomic<bool> m_busy{false};
  bool m_quit = false;
};

// On a monitor (no headset): asks for a replay at the display's refresh rate, as the XR pacing
// thread does for every headset frame. The rate is the monitor's exact one, read from the system
// (119.88 Hz: a timer at 120 made one replay in a thousand wait for an extra refresh with V-Sync,
// and drew a tear line that crawled down the screen without it). It is a timer, not a wait for the
// vertical blank: with a variable refresh rate (G-SYNC) the display starts a refresh when a frame
// arrives, so waiting for its blank before drawing put the drawing and the scan-out in a row (69
// replays a second in Sonic Adventure DX at 4x); at a steady rate the display follows the replays.
// [Enhancements] FrameInterpolationRate: Auto, or 90, 120 or 144 Hz as a cap (PacerRate). The video
// thread takes the request at its next poll (between FIFO chunks) and presents the replay in the
// window.
class DesktopPacer
{
public:
  ~DesktopPacer() { Stop(); }

  // setting: the [Enhancements] FrameInterpolationRate value (FRAME_INTERPOLATION_AUTO or Hz).
  void Start(int setting)
  {
    if (m_thread.joinable() && setting == m_setting)
      return;
    Stop();
    m_setting = setting;
    m_quit.store(false, std::memory_order_release);
    m_thread = std::thread(&DesktopPacer::Loop, this);
  }
  void Stop()
  {
    if (!m_thread.joinable())
      return;
    m_quit.store(true, std::memory_order_release);
    m_thread.join();
    m_pending.store(false, std::memory_order_release);
  }
  bool IsRunning() const { return m_thread.joinable(); }
  int GetSetting() const { return m_setting; }
  bool HasRequest() const { return m_pending.load(std::memory_order_acquire); }
  bool TakeRequest() { return m_pending.exchange(false, std::memory_order_acq_rel); }
  // The ticks that found the previous request still waiting (the video thread was busy).
  u32 TakeLateCount() { return m_late.exchange(0, std::memory_order_relaxed); }
  // The replays asked for per second, and whether the display's own rate gave it.
  double GetRate() const { return m_rate_hz.load(std::memory_order_relaxed); }
  bool KnowsDisplay() const { return m_knows_display.load(std::memory_order_relaxed); }
  // When the last tick was due (ns on its clock): the playback clock takes its steps as the
  // display's (the video thread serves the request later, by a varying delay).
  u64 GetTickNs() const { return m_tick_ns.load(std::memory_order_acquire); }

private:
  void Loop()
  {
    Common::SetCurrentThreadName("Frame interpolation pacer");
    DisplayRefresh display;
    Common::PrecisionTimer timer;
    u64 checked_us = 0;
    double rate = 60.0;
    auto next = Clock::now();
    while (!m_quit.load(std::memory_order_acquire))
    {
      // The window can move to another monitor; the user can change the display's mode.
      const u64 now_us = Common::Timer::NowUs();
      if (checked_us == 0 || now_us - checked_us >= 250'000)
      {
        checked_us = now_us;
        const double display_hz = display.Get(GetRenderSurface());
        rate = PacerRate(m_setting, display_hz, GetHostRefreshRate());
        m_rate_hz.store(rate, std::memory_order_relaxed);
        m_knows_display.store(display_hz > 0.0, std::memory_order_relaxed);
      }
      next += std::chrono::nanoseconds(static_cast<s64>(1e9 / rate));
      // After a stall (a breakpoint, the system), no burst of ticks to catch up.
      const auto now = Clock::now();
      if (next < now)
        next = now;
      timer.SleepUntil(next);
      m_tick_ns.store(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           next.time_since_epoch())
                                           .count()),
                      std::memory_order_release);
      if (m_pending.exchange(true, std::memory_order_acq_rel))
        m_late.fetch_add(1, std::memory_order_relaxed);
      Core::System::GetInstance().GetFifo().WakeGpuThread();
    }
  }

  std::thread m_thread;
  std::atomic<bool> m_quit{false};
  std::atomic<bool> m_pending{false};
  std::atomic<u32> m_late{0};
  std::atomic<double> m_rate_hz{0.0};
  std::atomic<bool> m_knows_display{false};
  std::atomic<u64> m_tick_ns{0};
  int m_setting = 0;
};

// Where a replay goes.
enum class ReplayKind : u8
{
  // Drawn with the frame's own geometry blocks and dumped, not shown (no OpenXR session).
  SelfTest,
  // The headset, from the views of a headset frame.
  Headset,
  // The window on a monitor, at the chosen rate.
  Desktop,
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
  u64 camera_cuts = 0;
  u64 viewport_cuts = 0;
  // Viewports with a camera motion found, of those with draws to find it from.
  u64 cameras = 0;
  u64 camera_groups = 0;
  u64 camera_few = 0;
  u64 camera_split = 0;
  u64 camera_far = 0;
  u64 camera_engine = 0;
  u64 camera_engine_agreed = 0;
  u64 camera_engine_differed = 0;
  u64 camera_estimate_off = 0;
  u64 camera_split_pairs = 0;
  u64 camera_split_inliers = 0;
  u64 camera_split_runner_up = 0;
  double camera_split_distance = 0.0;
  double camera_split_runner_up_distance = 0.0;
  u64 vertex_blended = 0;
  u64 followers = 0;
  u64 vertex_turns = 0;
  u64 left_splits = 0;
  u64 pivots = 0;
  u64 shape_changes = 0;
  u64 layers = 0;
  u64 settled_layers = 0;
  u64 scoped_draws = 0;
  u64 scope_points = 0;
  u64 scopes_unbalanced = 0;
  u64 named = 0;
  u64 named_paired = 0;
  u64 state_changes = 0;
  u64 texture_passes = 0;
  u64 keyed_passes = 0;
  u64 reordered = 0;
  u64 anchors = 0;
  u64 anchors_moved = 0;
  u64 characters = 0;
  u64 character_parts = 0;
  u64 character_pairs = 0;
  u64 character_unplaced = 0;
  u64 character_steps = 0;
  u64 sprite_meshes = 0;
  u64 meshes_followed = 0;
  u64 rewritten = 0;
  u64 rewritten_meshes = 0;
  u64 jumps = 0;
  u64 every_other_frame = 0;
  u64 pieces = 0;
  u64 mapped = 0;
  u64 split_pieces = 0;
  u64 detail_switches = 0;
  u64 camera_locked = 0;
  u64 turned_onto_itself = 0;
  double weight_sum = 0.0;
  float weight_min = 1.0f;
  float weight_max = 0.0f;
  double match_us = 0.0;
  // Timing diagnostics: time between seals, and replays that found the frame fully shown (weight
  // clamped at 1).
  double seal_interval_min = 1e12;
  double seal_interval_max = 0.0;
  u32 held_at_one = 0;
  // Encode phases: the frame's draws, the XFB pass, the eye blit and submit (max over the window).
  double draws_us = 0.0, xfb_us = 0.0, submit_us = 0.0;
  double draws_us_max = 0.0, submit_us_max = 0.0;
  u64 vs_uploads = 0, gs_uploads = 0, vertex_uploads = 0;
  // Draws drawn with texture matrices that changed in use, and the matrices blended
  // (BlendTextureMatrices).
  u64 texture_blends = 0;
  u64 texture_matrices = 0;
  // Dual-texture post matrix rows blended with them (PostMatrixRowsToBlend).
  u64 post_rows = 0;
  // On a monitor: requests that waited for the display to show the previous replay
  // (DesktopPresentReady), and those of them drawn only after the next refresh's request.
  u32 display_waits = 0;
  u32 display_late = 0;
};

// A diagnostics sequence's request and sink, set from any thread (s_sequence_mutex); the video
// thread reads them again when the generation changes.
struct SequenceSetup
{
  DiagnosticsRequest request;
  DiagnosticsSink sink;
};
std::mutex s_sequence_mutex;
std::shared_ptr<const SequenceSetup> s_sequence_setup;
std::atomic<u64> s_sequence_generation{0};
// GetSealedFrames.
std::atomic<u64> s_sealed_frames{0};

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
  // On a monitor: no OpenXR session, replays at [Enhancements] FrameInterpolationRate in the
  // window (DesktopPacer).
  bool desktop = false;
  DesktopPacer pacer;
  // A frame is being recorded (from the seal before it).
  bool recording = false;
  bool emulation_running = true;
  bool sealed_valid = false;
  // The frame being recorded, the sealed one replays draw, and the one sealed before it (the
  // match's input while the match runs; recorded into next).
  std::array<Frame, 3> frames;
  Frame* recording_frame = &frames[0];
  Frame* sealed_frame = &frames[1];
  Frame* previous_frame = &frames[2];
  // The sealed frame's match runs on the worker (CompleteMatch); its seal time, for the clock.
  MatchWorker matcher;
  bool match_pending = false;
  u64 match_seal_us = 0;
  u64 match_duration_us = 0;
  u64 sequence = 0;
  u64 last_seal_us = 0;
  ReplayTargets targets;
  PlaybackClock clock;
  // The game's own timeline (PlaybackClock): the newest frame's blend window starts at scene_ns;
  // scene_seal_us is that frame's seal.
  u64 scene_ns = 0;
  u64 scene_seal_us = 0;
  Stats stats;
  // Families (RetainedDraw::family_id) of meshes the game builds itself whose vertex count changes
  // (particle systems), with the frame where it last changed.
  std::unordered_map<u64, u64> unstable_families;
  // The recent frames where a family's meshes lost their partners (a vertex count that changed),
  // newest last: a family is unstable when that happens often.
  std::unordered_map<u64, std::vector<u64>> family_changes;
  // Each viewport's camera travel (ViewportKey -> CameraTravel), to tell a cut from it.
  std::unordered_map<u64, CameraTravel> camera_travel;
  // The last match's meshes rewritten under a still matrix (Frame::rewritten_meshes), taken when
  // it completes: the frames recorded after it copy the vertices of those that moved.
  std::unordered_map<u64, u8> rewritten_meshes;
  // The batches of the draw recorded last whose vertices were not copied (CopyRewrittenVertices):
  // a batch cut after them can give the draw a listed mesh's identity. Their vertices stay in the
  // stream buffer, which keeps the frame being recorded.
  struct UncopiedPiece
  {
    const u8* vertices = nullptr;
    u32 vertex_count = 0;
  };
  std::vector<UncopiedPiece> uncopied_pieces;
  u64 last_dump_us = 0;
  u64 last_dump_sequence = 0;
  u32 dump_index = 0;
  // A replay's blended vertices before their upload (reused).
  std::vector<u8> vertex_scratch;
  // The GPU work of the last two replays. One replay may still be drawing when the next one is
  // queued: the GPU draws the game's frames between replays, so a replay often finishes after the
  // next headset frame's request although the GPU keeps up. A replay is not queued while the GPU
  // has not drawn the one before the last (the headset then shows the last image again), or the
  // video thread would wait for the eye images and slow the game down.
  std::array<u64, 2> replay_gpu_work{};
  // On a monitor: the pacer's request waits for the display to show the previous replay
  // (DesktopPresentReady), since the pacer tick it came with; the last look at the GPU.
  bool display_wait = false;
  u64 display_wait_tick_ns = 0;
  u64 display_poll_us = 0;
  // GPU overload: when the GPU cannot draw a replay per headset frame, the headset shows the
  // game's frames for a while (doubling while it lasts), then replays are tried again. Requests,
  // those that found the GPU busy, and the video thread's time in replays, in the current
  // one-second window. A runtime may block the image release until the GPU catches up (SteamVR
  // on D3D12): the replays then take the video thread's time instead of finding the GPU busy.
  u64 backoff_until_us = 0;
  u64 backoff_us = 0;
  // The game's speed measured during a backoff (-1: not yet): a game slower with the replays than
  // without them backs off; one as slow without them keeps them.
  double speed_without_replays = -1.0;
  // Until then the game's speed is not measured: the speed over the last second is meaningless
  // after a savestate load (the emulated clock jumped: -41103% in Metroid Prime 3), and a shader
  // reload or a new EFB stalls the game for reasons of their own.
  u64 speed_settles_us = 0;
  u64 overload_window_start_us = 0;
  u32 overload_window_requests = 0;
  u32 overload_window_busy = 0;
  u64 overload_window_replay_us = 0;
  // The matches completed in the window, their time on the worker.
  u64 overload_window_match_us = 0;
  // Pictures drawn faster than the headset shows them (FAST_FRAMES_SEALS): no replays until then.
  u64 fast_frames_until_us = 0;
  u64 fast_frames_window_start_us = 0;
  u32 fast_frames_seals = 0;
  // Diagnostics asked for (RequestDiagnostics) the frame tagged with diagnostics_id: ready once it
  // is the sealed frame, matched; drawn at the next ServiceReplayRequest.
  DiagnosticsRequest diagnostics;
  u64 diagnostics_id = 0;
  bool diagnostics_ready = false;
  // A diagnostics sequence (StartDiagnosticsSequence): its setup as last read (generation), the
  // sealed frame waiting for its diagnostics, the sequence number of the last frame given.
  std::shared_ptr<const SequenceSetup> sequence_setup;
  u64 sequence_generation = 0;
  bool sequence_ready = false;
  u64 sequence_last_given = 0;
};

State s_state;

// Published for any thread: the last diagnostics, the last statistics windows (newest last).
constexpr size_t STATS_WINDOWS_KEPT = 3;
std::mutex s_published_mutex;
std::shared_ptr<const FrameDiagnostics> s_published_diagnostics;
std::deque<std::string> s_stats_windows;
// Whether interpolation runs, or why not (UpdateActive).
std::string s_status = "not started";

void PublishDiagnostics(std::shared_ptr<const FrameDiagnostics> diagnostics)
{
  std::lock_guard lock(s_published_mutex);
  s_published_diagnostics = std::move(diagnostics);
}

void PublishDiagnosticsError(u64 id, std::string error, std::string summary = {})
{
  auto diagnostics = std::make_shared<FrameDiagnostics>();
  diagnostics->id = id;
  diagnostics->error = std::move(error);
  diagnostics->summary = std::move(summary);
  PublishDiagnostics(std::move(diagnostics));
}

// Diagnostics asked for a frame that goes before they are drawn.
void AbandonDiagnostics(const char* why)
{
  State& s = s_state;
  if (s.diagnostics_id != 0)
    PublishDiagnosticsError(s.diagnostics_id, why);
  s.diagnostics_id = 0;
  s.diagnostics_ready = false;
}

const char* ComputeInactiveReason(bool* self_test, bool* desktop)
{
  *self_test = false;
  *desktop = false;
  const bool session = g_openxr && g_openxr->IsSessionRunning() && g_openxr->GetSwapchain();
  if (!session && !g_ActiveConfig.VRSessionActive() && g_ActiveConfig.iFrameInterpolationRate != 0)
  {
    // On a monitor.
    *desktop = true;
    if (g_ActiveConfig.stereo_mode != StereoMode::Off)
      return "stereoscopy is on";
  }
  else if (!g_ActiveConfig.vr_frame_interpolation)
  {
    return "off";
  }
  else if (!session && g_ActiveConfig.vr_frame_interpolation_dump)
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
    return "this video backend cannot keep frames (it needs D3D12, or Vulkan without its "
           "recording worker)";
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
  const u64 now = Common::Timer::NowUs();
  // Frames drawn for the flat panel (VR::IsVRNativeFrames) have no eye images to replay.
  g_openxr->SetReplayAvailable(s.active && !s.self_test && s.sealed_valid && s.emulation_running &&
                               now >= s.backoff_until_us && now >= s.fast_frames_until_us &&
                               !IsVRNativeFrames());
}

// The sealed frame's match given up (the frames go): waits for the worker, accounts nothing.
void AbandonMatch()
{
  State& s = s_state;
  if (!s.match_pending)
    return;
  s.matcher.Wait();
  s.match_pending = false;
}

void ResetFrames()
{
  State& s = s_state;
  AbandonMatch();
  AbandonDiagnostics("The frames were dropped (a state load, a setting change, the video backend "
                     "stopped) before the diagnostics were drawn.");
  s.recording_frame->Reset();
  s.sealed_frame->Reset();
  s.previous_frame->Reset();
  s.sealed_valid = false;
  s.sequence_ready = false;
}

// The diagnostics sequence (StartDiagnosticsSequence) as last set, read again when it changed;
// nullptr when none runs.
const SequenceSetup* CurrentSequence()
{
  State& s = s_state;
  if (s_sequence_generation.load(std::memory_order_acquire) != s.sequence_generation)
  {
    std::lock_guard lock(s_sequence_mutex);
    s.sequence_setup = s_sequence_setup;
    s.sequence_generation = s_sequence_generation.load(std::memory_order_relaxed);
    s.sequence_last_given = 0;
  }
  return s.sequence_setup.get();
}

void BeginRecording()
{
  State& s = s_state;
  s.recording_frame->Reset();
  s.recording_frame->in_sequence = CurrentSequence() != nullptr;
  s.recording = true;
  g_vertex_manager->PrepareFrameRetention();
  g_vertex_manager->MarkRetainedFrameStart();
  // The first draw uploads every constant block again, inside the frame's retained data.
  VertexManagerBase::InvalidateConstants();
}

// How long the game's speed reading still covers time before now: its sample window (Dolphin's
// performance sample window) and half a second.
u64 SpeedWindowUs()
{
  return static_cast<u64>(std::max<s64>(g_ActiveConfig.iPerfSampleUSec, 0)) + 500'000;
}

void StopRecording()
{
  State& s = s_state;
  s.recording = false;
  ResetFrames();
  s.clock.Reset();
  s.scene_ns = 0;
  s.scene_seal_us = 0;
  // A new scene (a savestate, another game) gets its own chance: no GPU overload backoff.
  s.backoff_until_us = 0;
  s.backoff_us = 0;
  s.fast_frames_until_us = 0;
  s.fast_frames_seals = 0;
  s.speed_without_replays = -1.0;
  s.speed_settles_us = Common::Timer::NowUs() + SpeedWindowUs();
  if (g_vertex_manager)
    g_vertex_manager->ClearRetainedFrames();
  UpdateAvailability();
}

void UpdateActive()
{
  State& s = s_state;
  bool self_test = false, desktop = false;
  const char* reason = ComputeInactiveReason(&self_test, &desktop);
  const bool active = reason == nullptr;
  const int rate_setting = desktop ? g_ActiveConfig.iFrameInterpolationRate : 0;
  if (active != s.active || self_test != s.self_test || desktop != s.desktop ||
      (active && desktop && rate_setting != s.pacer.GetSetting()) ||
      (!active && reason != s.inactive_reason))
  {
    if (active && desktop && rate_setting == FRAME_INTERPOLATION_AUTO)
      INFO_LOG_FMT(OPENXR, "Frame interpolation: on, on a monitor at its refresh rate.");
    else if (active && desktop)
      INFO_LOG_FMT(OPENXR, "Frame interpolation: on, on a monitor at up to {} Hz.", rate_setting);
    else if (active)
      INFO_LOG_FMT(OPENXR, "VR frame interpolation: on{}.", self_test ? " (self-test)" : "");
    else if (s.active || g_ActiveConfig.vr_frame_interpolation || desktop)
      INFO_LOG_FMT(OPENXR, "Frame interpolation: inactive ({}).", reason);
    std::string status =
        !active   ? fmt::format("inactive ({})", reason) :
        desktop   ? (rate_setting == FRAME_INTERPOLATION_AUTO ?
                         std::string("on, on a monitor at its refresh rate") :
                         fmt::format("on, on a monitor at up to {} Hz", rate_setting)) :
        self_test ? std::string("on (self-test: no OpenXR session, dumps on)") :
                    std::string("on, in the headset");
    std::lock_guard lock(s_published_mutex);
    s_status = std::move(status);
  }
  s.inactive_reason = reason;
  if (self_test != s.self_test)
  {
    s.self_test = self_test;
    s.self_test_pending = false;
    UpdateAvailability();
  }
  // Frames recorded for the headset are not the monitor's (what is drawn in 3D, the eye rows).
  if (desktop != s.desktop)
  {
    if (s.active)
      StopRecording();
    s.desktop = desktop;
  }
  if (active && desktop)
  {
    s.pacer.Start(rate_setting);
  }
  else
  {
    s.pacer.Stop();
    s.display_wait = false;
  }
  if (active == s.active)
    return;
  s.active = active;
  Core::System::GetInstance().GetPerfMetrics().SetFrameInterpolationActive(active);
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

  const PlaybackClock::Diagnostics playback = s.clock.TakeDiagnostics();
  if (s.active)
  {
    // The clock's closest sample to each end of its blend window (none: 0).
    const auto RoomMs = [](s64 ns) {
      return ns == std::numeric_limits<s64>::max() ? 0.0 : static_cast<double>(ns) / 1e6;
    };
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
    std::string line = fmt::format(
        "sealed={} unsafe={}{} | replays={} failed={} unserved={} gpu_busy={} | weight "
        "avg={:.2f} min={:.2f} max={:.2f} | per frame: draws={} clears={} interpolable={:.0f} "
        "texture passes={:.1f} keyed passes={:.1f} matched={:.0f} blended={:.0f} vertex "
        "blends={:.1f} turned={:.1f} "
        "stretch last={} "
        "pivots={:.1f} "
        "shape "
        "changed={} reordered={} followers={:.1f} layers={:.1f} settled={:.1f} scoped={:.1f} "
        "points={:.1f} unbalanced scopes={} named={:.1f} paired within={:.1f} characters={:.1f} "
        "parts={:.1f} part pairs kept={} unplaced={} stepped={} anchors={:.1f} moved={:.1f} "
        "sprites={:.1f} meshes moved with a draw={:.1f} rewritten={:.1f} rewritten meshes={:.1f} "
        "jumps={} "
        "every other frame={} "
        "pieces={:.1f} same-matrix={:.1f} split pieces={:.1f} detail switches={:.1f} "
        "camera-locked={:.1f} turned onto "
        "itself={:.1f} "
        "state changed={} wrap cuts={} "
        "camera cuts={} "
        "viewport cuts={} "
        "cameras={}/{} (game {}: "
        "estimate agreed {} differed {}; far {}; "
        "none: {} estimate off, {} few pairs, {} split: pairs {:.0f} best {:.0f} at {:.0f} next "
        "{:.0f} at {:.0f}) match={:.3f}ms | encode avg={:.2f}ms max={:.2f}ms | retained KiB "
        "vtx={} idx={} ubo={} | drops={} | seal interval min={:.1f} max={:.1f}ms, "
        "frame={:.2f}ms, held at 1={} | playback room start={:.2f} end={:.2f}ms, shifted={} "
        "snapped={} irregular={} horizon={} | phases avg draws={:.2f} xfb={:.2f} "
        "submit={:.2f}ms, max draws={:.2f} submit={:.2f}ms | uploads per replay vs={:.0f} "
        "gs={:.0f} vertices={:.1f} textures={:.1f} blended={:.1f} post rows={:.1f}{}",
        st.sealed, st.unsafe, unsafe_reasons, st.replays, st.replays_failed, st.requests_unserved,
        st.gpu_busy, st.replays ? st.weight_sum / st.replays : 0.0,
        st.replays ? st.weight_min : 0.0f, st.weight_max, st.draws, st.clears,
        st.interpolable / frames, st.texture_passes / frames, st.keyed_passes / frames,
        st.matched / frames, st.blended / frames, st.vertex_blended / frames,
        st.vertex_turns / frames, st.left_splits, st.pivots / frames, st.shape_changes,
        st.reordered, st.followers / frames, st.layers / frames, st.settled_layers / frames,
        st.scoped_draws / frames, st.scope_points / frames, st.scopes_unbalanced, st.named / frames,
        st.named_paired / frames, st.characters / frames, st.character_parts / frames,
        st.character_pairs, st.character_unplaced, st.character_steps, st.anchors / frames,
        st.anchors_moved / frames, st.sprite_meshes / frames, st.meshes_followed / frames,
        st.rewritten / frames, st.rewritten_meshes / frames, st.jumps, st.every_other_frame,
        st.pieces / frames, st.mapped / frames, st.split_pieces / frames,
        st.detail_switches / frames, st.camera_locked / frames, st.turned_onto_itself / frames,
        st.state_changes, st.wrap_cuts, st.camera_cuts, st.viewport_cuts, st.cameras,
        st.camera_groups, st.camera_engine, st.camera_engine_agreed, st.camera_engine_differed,
        st.camera_far, st.camera_estimate_off, st.camera_few, st.camera_split,
        st.camera_split ? static_cast<double>(st.camera_split_pairs) / st.camera_split : 0.0,
        st.camera_split ? static_cast<double>(st.camera_split_inliers) / st.camera_split : 0.0,
        st.camera_split ? st.camera_split_distance / st.camera_split : 0.0,
        st.camera_split ? static_cast<double>(st.camera_split_runner_up) / st.camera_split : 0.0,
        st.camera_split ? st.camera_split_runner_up_distance / st.camera_split : 0.0,
        st.match_us / frames / 1000.0, st.replays ? st.encode_us / st.replays / 1000.0 : 0.0,
        st.encode_us_max / 1000.0, retained[0] / 1024, retained[1] / 1024, retained[2] / 1024,
        st.drops, st.seal_interval_min / 1000.0, st.seal_interval_max / 1000.0,
        static_cast<double>(s.clock.GetIntervalNs()) / 1e6, st.held_at_one,
        RoomMs(playback.min_from_start), RoomMs(playback.min_to_end), playback.shifted,
        playback.snapped, playback.display_irregular, playback.horizon_jumps,
        st.replays ? st.draws_us / st.replays / 1000.0 : 0.0,
        st.replays ? st.xfb_us / st.replays / 1000.0 : 0.0,
        st.replays ? st.submit_us / st.replays / 1000.0 : 0.0, st.draws_us_max / 1000.0,
        st.submit_us_max / 1000.0,
        st.replays ? static_cast<double>(st.vs_uploads) / st.replays : 0.0,
        st.replays ? static_cast<double>(st.gs_uploads) / st.replays : 0.0,
        st.replays ? static_cast<double>(st.vertex_uploads) / st.replays : 0.0,
        st.replays ? static_cast<double>(st.texture_blends) / st.replays : 0.0,
        st.replays ? static_cast<double>(st.texture_matrices) / st.replays : 0.0,
        st.replays ? static_cast<double>(st.post_rows) / st.replays : 0.0,
        s.desktop ?
            fmt::format(" | monitor {:.3f} Hz ({}{}), V-Sync {}, late ticks={}, waited for the "
                        "display={} (a refresh late {})",
                        s.pacer.GetRate(),
                        s.pacer.KnowsDisplay() ? "the display's rate" : "no display rate",
                        s.pacer.GetSetting() == FRAME_INTERPOLATION_AUTO ?
                            ", auto" :
                            fmt::format(", up to {} Hz", s.pacer.GetSetting()),
                        g_ActiveConfig.bVSyncActive ? "on" : "off", s.pacer.TakeLateCount(),
                        st.display_waits, st.display_late) :
            std::string());
    if (g_ActiveConfig.vr_frame_interpolation_log)
      INFO_LOG_FMT(OPENXR, "XRInterp: {}", line);
    // Kept for the diagnostics (GetStatusText), whether the log is on or not.
    std::lock_guard lock(s_published_mutex);
    s_stats_windows.push_back(std::move(line));
    while (s_stats_windows.size() > STATS_WINDOWS_KEPT)
      s_stats_windows.pop_front();
  }
  st = {};
  st.window_start_us = now;
}

// ---- Replay ----

// The axes a draw's view-space positions are flipped on before the eye rows (bit 0 X, bit 1 Y):
// the signs of the game projection's X and Y (GeometryShaderManager's stereoparams.xy: I-Ninja's
// and Mario Kart's mirror mode, Red Steel 2's Y-down view space).
u8 DrawMirror(const GeometryShaderConstants& gs)
{
  return (gs.stereoparams[0] < 0.0f ? 1 : 0) | (gs.stereoparams[1] < 0.0f ? 2 : 0);
}

// camera: the game camera between the frames (Frame::cameras at the replay's weight, applied to a
// draw's view-space positions), nullptr for the frame's own. mirror: the draw's (DrawMirror).
const EyeRowSet& GetEyeRows(std::vector<EyeRowSet>& cache, float units_per_meter,
                            const std::array<XREyeView, 2>& rendered,
                            const OpenXRManager::RigSnapshot& rig, s8 camera_index,
                            const Affine* camera, u8 mirror)
{
  if (!camera)
  {
    camera_index = -1;
    mirror = 0;
  }
  for (const EyeRowSet& rows : cache)
  {
    if (std::abs(rows.units_per_meter - units_per_meter) <= 0.0001f &&
        rows.camera == camera_index && rows.mirror == mirror)
    {
      return rows;
    }
  }
  EyeRowSet& rows = cache.emplace_back();
  rows.units_per_meter = units_per_meter;
  rows.camera = camera_index;
  rows.mirror = mirror;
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
  // The camera between the frames, after the draw's view space (row * K): the scene is lit and
  // fogged as in the frame, and seen from where the camera was at the replay's weight. The shader
  // mirrors the position before the rows (row * S * v), and K is a motion of the game's view
  // space: the rows take S * K * S (MirrorAffine). Without it a mirrored game's camera turned the
  // other way: each replay a camera step off, the picture smeared between two frames (I-Ninja).
  if (camera)
  {
    const Affine k = MirrorAffine(*camera, (mirror & 1) != 0, (mirror & 2) != 0);
    const auto transform = [&k](std::array<float, 4>& row) {
      const std::array<float, 4> src = row;
      for (int c = 0; c < 4; ++c)
      {
        row[c] = src[0] * k[c] + src[1] * k[4 + c] + src[2] * k[8 + c] + (c == 3 ? src[3] : 0.0f);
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
  const bool game_camera =
      (route > 0.5f && route < 1.5f) || route == GeometryShaderManager::VR_STEREO_SCENE_SCREEN;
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
    t.framebuffer = g_gfx->CreateEFBCompatibleFramebuffer(t.color.get(), t.depth.get());
    t.convert_framebuffer =
        g_gfx->CreateEFBCompatibleFramebuffer(t.convert_color.get(), t.depth.get());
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

Affine RowsToAffine(const float4* rows)
{
  return {rows[0][0], rows[0][1], rows[0][2], rows[0][3], rows[1][0], rows[1][1],
          rows[1][2], rows[1][3], rows[2][0], rows[2][1], rows[2][2], rows[2][3]};
}

void AffineToRows(const Affine& m, float4* rows)
{
  for (size_t r = 0; r < 3; ++r)
    rows[r] = {m[r * 4], m[r * 4 + 1], m[r * 4 + 2], m[r * 4 + 3]};
}

// m with its origin moved to a point of its model space (sign 1: m * translate(centre)), or back
// (sign -1): the same matrix for positions given from that point. A mesh far from its matrix's
// origin (vertices in world space under the camera's matrix) turns about its own centre this way.
Affine CentredAt(const Affine& m, const std::array<float, 3>& centre, float sign)
{
  Affine out = m;
  for (size_t r = 0; r < 3; ++r)
  {
    out[r * 4 + 3] +=
        sign * (m[r * 4] * centre[0] + m[r * 4 + 1] * centre[1] + m[r * 4 + 2] * centre[2]);
  }
  return out;
}

// The 3x3 of m times the normal matrix in three rows (their fourth values are kept).
void TransformNormalRows(const Affine& m, float4* rows)
{
  std::array<float4, 3> out;
  for (size_t r = 0; r < 3; ++r)
  {
    for (size_t c = 0; c < 3; ++c)
    {
      out[r][c] = m[r * 4] * rows[0][c] + m[r * 4 + 1] * rows[1][c] + m[r * 4 + 2] * rows[2][c];
    }
    out[r][3] = rows[r][3];
  }
  std::copy(out.begin(), out.end(), rows);
}

// What turns normal matrices with m: the inverse transpose of its 3x3 (identity when singular).
Affine NormalTransform(const Affine& m)
{
  Affine n = IDENTITY_AFFINE;
  if (const std::optional<Affine> inverse = InvertAffine(m))
  {
    for (size_t r = 0; r < 3; ++r)
    {
      for (size_t c = 0; c < 3; ++c)
        n[r * 4 + c] = (*inverse)[c * 4 + r];
    }
  }
  return n;
}

// The normal matrix rows a palette matrix at `row` uses (as the vertex shader reads them).
constexpr u32 NormalRow(u32 row)
{
  return row & 31;
}

// The draw's vertex block at weight (0 = the previous frame's partner, 1 = this frame): its own
// motion, in the current frame's view space (the camera's is in the eye rows, GetEyeRows).
void BlendVertexBlock(const Frame& frame, const RetainedDraw& draw, float weight,
                      const Affine* camera, VSBlock* out)
{
  *out = frame.vs_blocks[draw.vs_block];
  if (draw.blend == Blend::Proxy)
  {
    const Affine matrix = draw.proxy_moved ?
                              EvaluateAffinePair(draw.position_pair, draw.transform, weight) :
                              draw.transform;
    if (const std::optional<Affine> proxy =
            ProxyTransform(matrix, draw.transform, camera, draw.proxy_scale))
    {
      AffineToRows(*proxy, &out->posnormalmatrix[0]);
    }
    return;
  }
  if (draw.blend == Blend::Rigid)
  {
    AffineToRows(EvaluateAffinePair(draw.position_pair, draw.transform, weight),
                 &out->posnormalmatrix[0]);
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

  // A palette: rows blended coefficient by coefficient, once each (matrices may share normal
  // rows).
  const VSBlock& previous = frame.previous_vs_blocks[draw.previous_vs_block];
  u64 done_rows = 0;
  u32 done_normals = 0;
  for (u64 mask = draw.rows_mask; mask != 0; mask &= mask - 1)
  {
    const u32 row = static_cast<u32>(std::countr_zero(mask));
    if (row + 3 > 64 || (done_rows & (u64{7} << row)) != 0)
      continue;
    done_rows |= u64{7} << row;
    for (u32 k = 0; k < 3; ++k)
    {
      out->transformmatrices[row + k] =
          LerpRow(previous.transformmatrices[row + k], out->transformmatrices[row + k], weight);
    }
    const u32 normal_row = NormalRow(row);
    if (normal_row + 3 > 32 || (done_normals & (7u << normal_row)) != 0)
      continue;
    done_normals |= 7u << normal_row;
    for (u32 k = 0; k < 3; ++k)
    {
      out->normalmatrices[normal_row + k] = LerpRow(previous.normalmatrices[normal_row + k],
                                                    out->normalmatrices[normal_row + k], weight);
    }
  }
}

// On a monitor there are no eye rows: the camera between the frames goes into the draw's projection
// (P * K, as the eye rows take it in VR). K maps the frame's view space to the replay's.
void ApplyCameraToProjection(VSBlock* block, const Affine& k)
{
  const std::array<float4, 4> p = block->projection;
  for (size_t r = 0; r < 4; ++r)
  {
    for (size_t c = 0; c < 3; ++c)
      block->projection[r][c] = p[r][0] * k[c] + p[r][1] * k[4 + c] + p[r][2] * k[8 + c];
    block->projection[r][3] = p[r][0] * k[3] + p[r][1] * k[7] + p[r][2] * k[11] + p[r][3];
  }
}

// The constant blocks a replay uploaded last: the next draw reuses them when it would upload the
// same contents (draws of one model share a vertex block, and most geometry shader blocks repeat).
struct UploadCache
{
  const RetainedDraw* vs_draw = nullptr;
  // The camera its projection took, and the partner block its projection was blended with
  // (monitor).
  const Affine* vs_camera = nullptr;
  s32 vs_projection_partner = -1;
  s32 vs_texture_partner = -1;
  u64 vs_address = 0;
  GeometryShaderConstants gs{};
  u64 gs_address = 0;
};

// A mesh's copied vertices: those of a mesh the game transforms itself, else of a mesh it rewrites
// under one matrix (RetainedDraw::rewritten_vertices).
const std::vector<u8>& VerticesOf(const RetainedDraw& draw)
{
  return draw.cpu_vertices.empty() ? draw.rewritten_vertices : draw.cpu_vertices;
}

// Whether two draws blend into the same vertex block.
bool SameVertexBlend(const RetainedDraw& a, const RetainedDraw& b)
{
  if (a.vs_block != b.vs_block || a.blend != b.blend || a.rows_mask != b.rows_mask ||
      a.blend == Blend::Proxy)
  {
    return false;
  }
  if (!a.own_motions.empty() || !b.own_motions.empty())
    return false;
  if (a.blend == Blend::Palette)
    return a.previous_vs_block == b.previous_vs_block;
  return a.normal_blend == b.normal_blend &&
         std::memcmp(&a.position_pair, &b.position_pair, sizeof(AffinePair)) == 0 &&
         (!a.normal_blend || std::memcmp(&a.normal_pair, &b.normal_pair, sizeof(AffinePair)) == 0);
}

// The game's EFB copies a replay made again: draws sample the replay's.
using CopySubstitutions = std::vector<std::pair<const AbstractTexture*, AbstractTexture*>>;

// desktop: on a monitor, where the game's projection is drawn: blended with the partner's, then
// the camera between the frames applied to it (projection_camera, nullptr: none). In VR the eye
// rows take the camera.
void DrawRetained(const Frame& frame, const RetainedDraw& draw, const EyeRowSet* rows, float weight,
                  const Affine* camera, bool desktop, const Affine* projection_camera,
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
  // A vertex blend: the frame's vertices with their positions and normals blended, uploaded.
  u32 base_vertex = draw.base_vertex;
  bool vertices_uploaded = false;
  if (draw.blend == Blend::Vertices && weight < 1.0f &&
      draw.previous_vertices < frame.previous_vertices.size())
  {
    const PreviousVertices& previous = frame.previous_vertices[draw.previous_vertices];
    std::vector<u8>& vertices = s_state.vertex_scratch;
    vertices = VerticesOf(draw);
    const u32 stride = draw.vertex_stride;
    const float w = std::max(weight, 0.0f);
    const std::optional<VertexTurnAt> turn_at =
        previous.turn ? std::optional(EvaluateVertexTurn(*previous.turn, w)) : std::nullopt;
    const bool normals = draw.normal_offset >= 0 && !previous.normals.empty();
    for (u32 v = 0; v < draw.vertex_count; ++v)
    {
      u8* vertex = vertices.data() + v * stride;
      std::array<float, 3> p, before;
      std::memcpy(p.data(), vertex + draw.position_offset, sizeof(p));
      std::memcpy(before.data(), &previous.positions[v * 3], sizeof(before));
      if (turn_at)
      {
        p = TurnPosition(*previous.turn, *turn_at, before, p);
      }
      else
      {
        for (int r = 0; r < 3; ++r)
          p[r] = before[r] + (p[r] - before[r]) * w;
      }
      std::memcpy(vertex + draw.position_offset, p.data(), sizeof(p));
      if (normals)
      {
        std::array<float, 3> n, n_before;
        std::memcpy(n.data(), vertex + draw.normal_offset, sizeof(n));
        std::memcpy(n_before.data(), &previous.normals[v * 3], sizeof(n_before));
        if (turn_at)
        {
          n = TurnNormal(*turn_at, n_before, n);
        }
        else
        {
          for (int r = 0; r < 3; ++r)
            n[r] = n_before[r] + (n[r] - n_before[r]) * w;
        }
        std::memcpy(vertex + draw.normal_offset, n.data(), sizeof(n));
      }
    }
    u32 uploaded_vertex = 0, unused_index = 0;
    g_vertex_manager->UploadUtilityVertices(vertices.data(), stride, draw.vertex_count, nullptr, 0,
                                            &uploaded_vertex, &unused_index);
    base_vertex = uploaded_vertex;
    vertices_uploaded = true;
    ++s_state.stats.vertex_uploads;
  }
  g_vertex_manager->BindRetainedGXStreams(draw.vertex_stride);

  g_vertex_manager->BindRetainedConstants(0, draw.constants[0]);
  bool vertex_block_bound = false;
  const bool blended_block =
      draw.blend != Blend::None && draw.blend != Blend::Vertices && weight < 1.0f;
  const Affine* const block_camera = weight < 1.0f ? projection_camera : nullptr;
  const VSBlock* const partner_block =
      weight < 1.0f && draw.interpolable && draw.partner_vs_block >= 0 &&
              static_cast<size_t>(draw.partner_vs_block) < frame.previous_vs_blocks.size() ?
          &frame.previous_vs_blocks[draw.partner_vs_block] :
          nullptr;
  const VSBlock& own_block = frame.vs_blocks[draw.vs_block];
  const bool blended_projection =
      desktop && partner_block && partner_block->projection != own_block.projection;
  // Texture matrices that changed: a drop shadow projected onto the ground moves with its caster
  // (Sonic Adventure 2's: the road kept its frame's projection while the character was drawn
  // halfway). Projections of the position or normal only (BlendTextureMatrices): the texture
  // generations in use that IsSpatialTextureProjection, not the animations of a texture. An ST
  // matrix has two rows (the third is whatever follows it).
  u32 projective = 0, planar = 0;
  for (u32 g = 0; g < draw.tex_gens; ++g)
  {
    const u32 info = own_block.xfmem_pack1[g][0];
    projective |= (IsSpatialTextureProjection(info) ? 1u : 0u) << g;
    planar |= (IsPlanarTextureMatrix(info) ? 1u : 0u) << g;
  }
  const size_t texture_rows = static_cast<size_t>(draw.tex_gens) * 3;
  // The generations whose texture matrices blend, and the dual-texture post matrices they go
  // through, when those changed too (PostMatrixRowsToBlend).
  u32 texture_blend = 0;
  u64 post_rows = 0;
  if (partner_block && projective != 0)
  {
    for (u32 g = 0; g < draw.tex_gens; ++g)
    {
      const u32 matrix_rows = ((planar >> g) & 1) != 0 ? 2 : 3;
      if (((projective >> g) & 1) != 0 &&
          !std::equal(own_block.texmatrices.begin() + g * 3,
                      own_block.texmatrices.begin() + g * 3 + matrix_rows,
                      partner_block->texmatrices.begin() + g * 3))
      {
        texture_blend |= 1u << g;
      }
    }
    if (texture_blend != 0 && partner_block->xfmem_dualTexInfo != own_block.xfmem_dualTexInfo)
    {
      texture_blend = 0;
    }
    else if (texture_blend != 0 && own_block.xfmem_dualTexInfo != 0)
    {
      std::array<u32, 8> previous_info{}, current_info{};
      for (u32 g = 0; g < draw.tex_gens; ++g)
      {
        previous_info[g] = partner_block->xfmem_pack1[g][1];
        current_info[g] = own_block.xfmem_pack1[g][1];
      }
      post_rows = PostMatrixRowsToBlend(
          std::span(previous_info).first(draw.tex_gens),
          std::span(current_info).first(draw.tex_gens), partner_block->posttransformmatrices,
          own_block.posttransformmatrices, projective, &texture_blend);
    }
  }
  const bool blended_textures = texture_blend != 0;
  const s32 projection_partner = blended_projection ? draw.partner_vs_block : -1;
  const s32 texture_partner = blended_textures ? draw.partner_vs_block : -1;
  s_state.stats.texture_blends += blended_textures ? 1 : 0;
  // Pieces the game moved by rewriting their vertices: each is drawn with the draw's block and
  // its own matrix (below), so the block's contents are needed.
  const bool own_motions = !draw.own_motions.empty() && weight < 1.0f;
  VSBlock block;
  // The vertex block bound for the draw.
  u64 draw_block = draw.constants[1];
  if (blended_block || block_camera || blended_projection || blended_textures || own_motions)
  {
    if (cache.vs_draw && cache.vs_address != 0 && cache.vs_camera == block_camera &&
        cache.vs_projection_partner == projection_partner &&
        cache.vs_texture_partner == texture_partner && SameVertexBlend(*cache.vs_draw, draw))
    {
      g_vertex_manager->BindRetainedConstants(1, cache.vs_address);
      vertex_block_bound = true;
    }
    else
    {
      if (blended_block)
        BlendVertexBlock(frame, draw, weight, camera, &block);
      else
        block = frame.vs_blocks[draw.vs_block];
      if (blended_projection)
      {
        const float w = std::max(weight, 0.0f);
        for (size_t r = 0; r < 4; ++r)
        {
          for (size_t c = 0; c < 4; ++c)
          {
            const float from = partner_block->projection[r][c];
            block.projection[r][c] = from + (block.projection[r][c] - from) * w;
          }
        }
      }
      if (blended_textures)
      {
        s_state.stats.texture_matrices += BlendTextureMatrices(
            std::span(partner_block->texmatrices).first(texture_rows),
            std::span(block.texmatrices).first(texture_rows), texture_blend, planar, weight);
        s_state.stats.post_rows += std::popcount(post_rows);
        const float w = std::clamp(weight, 0.0f, 1.0f);
        for (u64 mask = post_rows; mask != 0; mask &= mask - 1)
        {
          const size_t r = static_cast<size_t>(std::countr_zero(mask));
          block.posttransformmatrices[r] =
              LerpRow(partner_block->posttransformmatrices[r], block.posttransformmatrices[r], w);
        }
      }
      if (block_camera)
        ApplyCameraToProjection(&block, *block_camera);
      const u64 address = g_vertex_manager->UploadRetainedConstants(1, &block, sizeof(block));
      vertex_block_bound = address != 0;
      if (vertex_block_bound)
        draw_block = address;
      cache.vs_draw = &draw;
      cache.vs_camera = block_camera;
      cache.vs_projection_partner = projection_partner;
      cache.vs_texture_partner = texture_partner;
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

  // A piece with a motion of its own (RetainedDraw::own_motions): the draw's block with the
  // piece's matrix at the weight. The others: the draw's block.
  bool piece_block_bound = false;
  const auto bind_piece_block = [&](u32 piece) {
    if (!own_motions)
      return;
    const auto own = std::ranges::find(draw.own_motions, piece, &RetainedDraw::OwnMotion::piece);
    if (own == draw.own_motions.end())
    {
      if (piece_block_bound)
        g_vertex_manager->BindRetainedConstants(1, draw_block);
      piece_block_bound = false;
      return;
    }
    VSBlock piece_block = block;
    const Affine matrix = CentredAt(
        EvaluateAffinePair(own->pair, CentredAt(draw.transform, own->centre, 1.0f), weight),
        own->centre, -1.0f);
    AffineToRows(matrix, &piece_block.posnormalmatrix[0]);
    if (g_vertex_manager->UploadRetainedConstants(1, &piece_block, sizeof(piece_block)) != 0)
    {
      piece_block_bound = true;
      ++s_state.stats.vs_uploads;
    }
  };
  bind_piece_block(0);
  g_gfx->DrawIndexed(draw.base_index, draw.num_indices, base_vertex);
  // The other pieces: the same vertex and geometry blocks, their own pixel blocks. Uploaded
  // vertices are all the pieces' in order.
  u32 uploaded_offset = draw.piece_vertices;
  for (u32 k = 0; k < draw.pieces.size(); ++k)
  {
    const RetainedDraw::Piece& piece = draw.pieces[k];
    g_vertex_manager->BindRetainedConstants(0, piece.pixel_constants);
    g_vertex_manager->BindRetainedConstants(2, piece.custom_pixel_constants);
    bind_piece_block(k + 1);
    g_gfx->DrawIndexed(piece.base_index, piece.num_indices,
                       vertices_uploaded ? base_vertex + uploaded_offset : piece.base_vertex);
    uploaded_offset += piece.vertex_count;
  }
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

// A replay drawn for the diagnostics (ServeDiagnostics): at its weight, from the frame's own head
// pose, read back instead of shown. Not counted in the statistics nor the playback clock.
struct DiagnosticReplay
{
  float weight = 1.0f;
  std::function<void(const AbstractTexture& xfb, const MathUtil::Rectangle<int>& rect)> read;
};

// request: the headset frame the replay is for; none in the self-test and the diagnostics.
bool EncodeReplay(const Frame& frame, ReplayKind kind, const OpenXRManager::ReplayRequest* request,
                  const DiagnosticReplay* diagnostic = nullptr)
{
  if (!frame.xfb || !EnsureTargets(frame))
    return false;
  ReplayTargets& t = s_state.targets;

  const bool headset = kind == ReplayKind::Headset && (request || diagnostic);
  const OpenXRManager::ReplayViews views =
      !headset   ? OpenXRManager::ReplayViews{} :
      diagnostic ? OpenXRManager::ReplayViews{frame.rendered_views, frame.rendered_views} :
                   g_openxr->PrepareReplayViews(request->views);
  // Where between the previous frame and this one the replay is (the self-test draws the frame):
  // the scene time its image shows (PlaybackClock), from the display time of the headset frame or
  // of the monitor pacer's tick.
  float weight = 1.0f;
  if (diagnostic)
  {
    weight = std::clamp(diagnostic->weight, 0.0f, 1.0f);
  }
  else if (kind != ReplayKind::SelfTest)
  {
    u64 display_ns = 0, period_ns = 0;
    if (headset)
    {
      display_ns = request->display_time > 0 ? static_cast<u64>(request->display_time) : 0;
      period_ns = static_cast<u64>(g_openxr->GetNativeDisplayPeriodMs() * 1e6);
    }
    else if (kind == ReplayKind::Desktop && s_state.pacer.IsRunning())
    {
      display_ns = s_state.pacer.GetTickNs();
      const double rate = s_state.pacer.GetRate();
      period_ns = rate > 0.0 ? static_cast<u64>(1e9 / rate) : 0;
    }
    PlaybackClock& clock = s_state.clock;
    const u64 scene = clock.SampleTime(display_ns, period_ns, Common::Timer::NowUs() * 1000);
    weight = InterpolationWeight(scene, clock.GetBoundaryNs(), clock.GetIntervalNs());
  }
  if (g_ActiveConfig.vr_frame_interpolation_debug_weight >= 0.0f && !diagnostic)
    weight = std::min(g_ActiveConfig.vr_frame_interpolation_debug_weight, 1.0f);
  if (!frame.continuous)
    weight = 1.0f;
  const OpenXRManager::RigSnapshot rig =
      frame.continuous ? BlendRig(frame.previous_rig, frame.rig, weight) : frame.rig;
  Stats& stats = s_state.stats;
  if (!diagnostic)
  {
    stats.weight_sum += weight;
    stats.weight_min = std::min(stats.weight_min, weight);
    stats.weight_max = std::max(stats.weight_max, weight);
    if (weight >= 1.0f && frame.continuous)
      ++stats.held_at_one;
  }
  // The game camera between the frames, per viewport.
  std::vector<Affine> cameras;
  if (weight < 1.0f)
  {
    cameras.reserve(frame.cameras.size());
    for (const CameraBlend& camera : frame.cameras)
      cameras.push_back(camera.Evaluate(weight));
  }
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
      // Back on the replay's EFB (the draws set their own viewport and scissor), then the copy
      // made readable, in the game's order (EndUtilityDrawing, then FinishedRendering). The
      // other order is valid Vulkan, but on NVIDIA (GTX 1080) the draws that sampled the copy
      // then lost Wario World's shadows until the command buffer was split.
      g_gfx->SetFramebuffer(framebuffer);
      target.texture->FinishedRendering();
      // A copy of the same texture later in the frame replaces this one.
      std::erase_if(substitutions, [&copy](const auto& s) { return s.first == copy.destination; });
      substitutions.emplace_back(copy.destination, target.texture.get());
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
      const Affine* camera = draw.camera >= 0 && static_cast<size_t>(draw.camera) < cameras.size() ?
                                 &cameras[draw.camera] :
                                 nullptr;
      // A proxy has the camera's motion in its vertex block.
      const bool camera_in_rows = draw.blend != Blend::Proxy;
      // On a monitor the camera goes into the projection instead of the eye rows.
      const Affine* const projection_camera =
          kind == ReplayKind::Desktop && camera_in_rows ? camera : nullptr;
      DrawRetained(frame, draw,
                   headset ? &GetEyeRows(row_cache, draw.units_per_meter, views.rendered, rig,
                                         camera_in_rows ? draw.camera : -1,
                                         camera_in_rows ? camera : nullptr, DrawMirror(draw.gs)) :
                             nullptr,
                   weight, camera, kind == ReplayKind::Desktop, projection_camera, upload_cache,
                   substitutions);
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
  bool published = false;
  if (diagnostic)
    diagnostic->read(*t.xfb, source_rect);
  else if (headset)
    published = g_presenter->SubmitOpenXRReplayFrame(t.xfb.get(), source_rect, views.submitted);
  else if (kind == ReplayKind::Desktop)
    published = g_presenter->PresentFrameInterpolationReplay(t.xfb.get(), source_rect);

  if (!diagnostic)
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

  // Debug: a replay and the game's frames side by side while the setting is on: one a second, or
  // with a fixed weight the first replay of every frame (the self-test is scheduled at the seal).
  if (diagnostic)
  {
    // Read back above.
  }
  else if (kind == ReplayKind::SelfTest)
  {
    DumpReplay(frame, *t.xfb);
  }
  else if (g_ActiveConfig.vr_frame_interpolation_dump)
  {
    const u64 now = Common::Timer::NowUs();
    const bool every_frame = g_ActiveConfig.vr_frame_interpolation_debug_weight >= 0.0f;
    if (every_frame ? frame.sequence != s_state.last_dump_sequence :
                      now - s_state.last_dump_us >= LOG_INTERVAL_US)
    {
      s_state.last_dump_us = now;
      s_state.last_dump_sequence = frame.sequence;
      DumpReplay(frame, *t.xfb);
    }
  }

  // Back to the game's frame: its framebuffer, viewport and scissor, and its constants.
  g_gfx->EndUtilityDrawing();
  VertexManagerBase::InvalidateConstants();
  g_vertex_manager->RestoreGXConstantBindings();
  return published || kind == ReplayKind::SelfTest || diagnostic;
}

// ---- Match ----

// The frame being sealed against the frame sealed before it: which draw each draw continues, and
// how it is blended (once per frame; replays only evaluate the prepared pairs).

// A draw's viewport: the draws of one camera share it (split screen: one per player).
u64 ViewportKey(const RetainedDraw& draw)
{
  const auto q = [](float v) { return static_cast<u64>(std::lround(v)) & 0xFFFF; };
  const AbstractGfx::ViewportAndScissor& vp = draw.viewport;
  const u64 key = q(vp.viewport_x) | q(vp.viewport_y) << 16 | q(vp.viewport_width) << 32 |
                  q(vp.viewport_height) << 48;
  // Passes into textures in one viewport: each its own camera (a cube map's faces).
  return draw.pass != 0 ? MixKeys(key, draw.pass) : key;
}

bool IsIdentity(const Affine& m)
{
  for (size_t i = 0; i < m.size(); ++i)
  {
    if (!(std::abs(m[i] - IDENTITY_AFFINE[i]) <= 1.0e-6f))
      return false;
  }
  return true;
}

// A draw whose vertices the game put in view space itself (an identity matrix): it moves with
// whatever it is attached to, not necessarily with the world, and does not tell the camera's
// motion.
bool IsViewSpaceMesh(const RetainedDraw& d)
{
  return d.rows_mask == 0 && IsIdentity(d.transform);
}

// Detect Skybox's verdict (GeometryShaderManager): the geometry shader drops the draw's
// translations, its own and the eye rows' (the head's and the camera blend's), so the sky stays
// around the camera.
bool IsSkybox(const RetainedDraw& d)
{
  return d.skybox;
}

// A draw's single position matrix (its own, or the only palette matrix its vertices use), or
// nullopt for a palette of several.
std::optional<Affine> SingleTransform(const Frame& f, const RetainedDraw& d)
{
  if (d.rows_mask == 0)
    return d.transform;
  if (std::popcount(d.rows_mask) != 1)
    return std::nullopt;
  const u32 row = static_cast<u32>(std::countr_zero(d.rows_mask));
  if (row + 3 > 64)
    return std::nullopt;
  return RowsToAffine(&f.vs_blocks[d.vs_block].transformmatrices[row]);
}

// Whether a mesh's copied vertices hold its positions.
bool HasPositions(const RetainedDraw& draw)
{
  return draw.vertex_count != 0 && draw.position_offset >= 0 &&
         draw.cpu_vertices.size() >= static_cast<size_t>(draw.vertex_count) * draw.vertex_stride;
}

// A mesh the game transforms itself (with its positions), for checking the game's camera by its
// vertices: look-alikes have the same pipeline, textures and vertex count.
ViewMesh ViewMeshOf(const RetainedDraw& d, u32 draw)
{
  return {.positions = d.cpu_vertices.data() + d.position_offset,
          .count = d.vertex_count,
          .stride = d.vertex_stride,
          .key = d.stable_id * 31 + d.vertex_count,
          .viewport = ViewportKey(d),
          .draw = draw};
}

// The float3 positions of a mesh's copied vertices (VerticesOf): x, y, z a vertex.
std::vector<float> PositionsOf(const RetainedDraw& draw)
{
  std::vector<float> positions(static_cast<size_t>(draw.vertex_count) * 3);
  for (u32 v = 0; v < draw.vertex_count; ++v)
  {
    std::memcpy(&positions[static_cast<size_t>(v) * 3],
                VerticesOf(draw).data() + static_cast<size_t>(v) * draw.vertex_stride +
                    draw.position_offset,
                3 * sizeof(float));
  }
  return positions;
}

// The draws the camera's motion is found from: one matrix, or a mesh the game transforms itself
// whose vertices were copied (Sonic Adventure 2 transforms its whole scene: the motion of a mesh's
// vertices is then the camera's when it stands still), and not a skybox.
bool ShowsCamera(const RetainedDraw& d)
{
  return d.interpolable && !d.texture_pass && std::popcount(d.rows_mask) <= 1 && !IsSkybox(d) &&
         d.proxy_scale == 0 && (!IsViewSpaceMesh(d) || !d.cpu_vertices.empty());
}

// A near-camera proxy drawn with its matrix, which would show the camera but for its vertices near
// it (the camera estimate takes its pair only as a copy of another draw's).
bool ProxyShowsCamera(const RetainedDraw& d)
{
  return d.interpolable && !d.texture_pass && std::popcount(d.rows_mask) <= 1 && !IsSkybox(d) &&
         d.proxy_scale > 0 && !IsViewSpaceMesh(d) && d.cpu_vertices.empty();
}

bool ShowsCameraOrProxy(const RetainedDraw& d)
{
  return ShowsCamera(d) || ProxyShowsCamera(d);
}

// The pieces of a small mesh the game moved by rewriting their vertices, under a matrix that is
// not theirs (FindMeshPieceMotions): each is given the motion its vertices made since the
// partner's on top of the matrix's, about its own centre (RetainedDraw::own_motions; the replay
// draws it with a matrix of its own). Auto Modellista lays its cars' shadows on the road in world
// space, one batch a car, all under the camera's matrix, which the scenery has too: moved with the
// world, a shadow was a car's step ahead of its car. Such a draw looks like a near-camera proxy
// (vertices near the camera, its matrix's origin far away), which is drawn where the frame has it
// in view: right behind a car the camera follows, a step ahead of one it watches go by. It is not
// drawn as one when every piece is accounted for (moved in one piece, or not at all: a parked
// car's); else it stays one, without motions. partner_transform: the partner's matrix in this
// frame's view space.
void PrepareOwnMotions(Frame& frame, RetainedDraw& draw, const RetainedDraw& partner,
                       const Affine& partner_transform, const TranslationGate& gate)
{
  // Another texture or state is another picture, not a mesh the game moved by its vertices: a
  // sprite's next pose has its own quad (Paper Mario's X-Nauts, 33 or 34 units wide, slid by half
  // the difference through the in-between frames). Lines and points are sparks: another spark's
  // piece is not this one's step (RetainedDraw::lines_or_points).
  if (draw.model_positions.empty() || partner.model_positions.empty() ||
      draw.model_positions == partner.model_positions || draw.family_id != partner.family_id ||
      draw.lines_or_points)
  {
    return;
  }
  // A draw's pieces among its positions (none when they do not add up).
  const auto pieces_of = [](const RetainedDraw& d) {
    std::vector<std::span<const float>> pieces;
    const std::span<const float> all = d.model_positions;
    size_t first = 0;
    const auto add = [&](u32 vertices) {
      const size_t count = static_cast<size_t>(vertices) * 3;
      if (first + count <= all.size())
        pieces.push_back(all.subspan(first, count));
      first += count;
    };
    add(d.piece_vertices);
    for (const RetainedDraw::Piece& piece : d.pieces)
      add(piece.vertex_count);
    if (first != all.size())
      pieces.clear();
    return pieces;
  };
  const std::vector<std::span<const float>> now = pieces_of(draw), before = pieces_of(partner);
  const MeshPieceMotions motions = FindMeshPieceMotions(now, before);
  const bool proxy = draw.proxy_scale > 0.0f;
  if (motions.moved.empty() || (proxy && motions.accounted != now.size()))
    return;
  for (const MeshPieceMotion& moved : motions.moved)
  {
    RetainedDraw::OwnMotion own;
    own.piece = moved.piece;
    own.centre = moved.centre;
    if (PrepareAffinePair(
            CentredAt(MultiplyAffine(partner_transform, moved.motion), moved.centre, 1.0f),
            CentredAt(draw.transform, moved.centre, 1.0f), gate, true, &own.pair))
    {
      draw.own_motions.push_back(own);
    }
    else if (proxy)
    {
      draw.own_motions.clear();
      return;
    }
  }
  if (draw.own_motions.empty())
    return;
  draw.proxy_scale = 0.0f;
  frame.rewritten += static_cast<u32>(draw.own_motions.size());
}

// What the match takes from the configuration (read on the video thread at the seal).
struct MatchOptions
{
  // The world's units per meter.
  float upm = 1.0f;
  // Diagnostics. [VR] FrameInterpolationCameraEstimate: the camera's motion estimated from the
  // draws where the game's own (a patch's) is not known; off: those draws blend their own matrices.
  bool camera_estimate = true;
  // [VR] FrameInterpolationVertexBlends: meshes the game transforms itself are blended vertex by
  // vertex; off: they are drawn as in the frame.
  bool vertex_blends = true;
  // [VR] FrameInterpolationLog: the counters only the XRInterp line shows are worked out.
  bool log = false;
};

// Adds a draw's matrix to the views found, grouped by matrix.
void AddViewDraw(std::vector<ViewDraws>* found, const Affine& matrix, u64 viewport)
{
  for (ViewDraws& v : *found)
  {
    if (SameView(matrix, v.view))
    {
      ++v.draws;
      if (std::ranges::find(v.viewports, viewport) == v.viewports.end())
        v.viewports.push_back(viewport);
      return;
    }
  }
  found->push_back({matrix, {viewport}, 1});
}

// The view most draws were drawn with, when at least two were.
std::optional<ViewDraws> MostViewDraws(const std::vector<ViewDraws>& found)
{
  const ViewDraws* best = nullptr;
  for (const ViewDraws& v : found)
  {
    if (!best || v.draws > best->draws)
      best = &v;
  }
  if (!best || best->draws < 2)
    return std::nullopt;
  return *best;
}

// A draw that may have the game camera's view as its matrix: one matrix, not a skybox, not a mesh
// the game transformed itself. Near-camera proxies too (RetainedDraw::proxy_scale): a level piece
// drawn with the view alone lies near the camera with the world's origin far away (Sonic Heroes'
// caves: walls 50 units away, the origin 31000).
bool CanShowView(const RetainedDraw& d)
{
  return d.interpolable && !d.texture_pass && std::popcount(d.rows_mask) <= 1 && !IsSkybox(d) &&
         d.cpu_vertices.empty();
}

// The frame's draws drawn with one of these views (a patch's reads of the game camera) as their
// matrix: RenderWare draws its level with the camera's view alone. Their own matrix (exactly what
// was drawn), their viewports, and how many.
std::optional<ViewDraws> FindViewDraws(const Frame& f, std::span<const Affine> views)
{
  if (views.empty())
    return std::nullopt;
  std::vector<ViewDraws> found;
  for (const RetainedDraw& d : f.draws)
  {
    if (!CanShowView(d))
      continue;
    const std::optional<Affine> matrix = SingleTransform(f, d);
    if (!matrix ||
        std::ranges::none_of(views, [&](const Affine& view) { return SameView(*matrix, view); }))
    {
      continue;
    }
    AddViewDraw(&found, *matrix, ViewportKey(d));
  }
  return MostViewDraws(found);
}

// The draws drawn with the frame's view are the world's own geometry, not near-camera proxies:
// the camera's motion places them (Sonic Heroes' cave floor jittered as proxies).
void ClearViewProxies(Frame& f)
{
  if (!f.engine_view)
    return;
  for (RetainedDraw& d : f.draws)
  {
    if (d.proxy_scale == 0.0f || !CanShowView(d))
      continue;
    const std::optional<Affine> matrix = SingleTransform(f, d);
    if (matrix && SameView(*matrix, f.engine_view->view))
      d.proxy_scale = 0.0f;
  }
}

// Whether two camera motions are the same, within the estimate's tolerance.
bool SameMotion(const Affine& a, const Affine& b, float translation_tolerance)
{
  float d2 = 0.0f, t2 = 0.0f;
  for (size_t r = 0; r < 3; ++r)
  {
    for (size_t c = 0; c < 3; ++c)
    {
      if (!(std::abs(a[r * 4 + c] - b[r * 4 + c]) <= 2.0e-3f))
        return false;
    }
    const float d = a[r * 4 + 3] - b[r * 4 + 3];
    d2 += d * d;
    t2 += b[r * 4 + 3] * b[r * 4 + 3];
  }
  const float limit = translation_tolerance + 1.0e-3f * std::sqrt(t2);
  return d2 <= limit * limit;
}

// The game camera's motion per viewport, from the one-matrix draws (or palettes using one matrix)
// that appear exactly once in both frames (static scenery agrees on it). Sets frame.cameras and
// each interpolable draw's camera, and returns each previous draw's motion (nullptr: none).
// rotations: the motions without their translation, for skyboxes (IsSkybox): they move with the
// camera, and the eye rows' translation that would take the camera's away is not applied to them.
// cut: set when a viewport's camera cut (IsCameraCut). The game's camera, when a patch reads it
// (Frame::engine_views), wins over the estimate from the draws in its viewport.
std::vector<const Affine*> FindCameraMotion(Frame& frame, Frame& previous,
                                            const MatchOptions& options,
                                            std::vector<Affine>* motions,
                                            std::vector<Affine>* rotations, bool* cut)
{
  const float upm = options.upm;
  std::vector<u64> keys;
  const auto group = [&keys](u64 key) {
    const auto it = std::ranges::find(keys, key);
    if (it != keys.end())
      return static_cast<size_t>(it - keys.begin());
    keys.push_back(key);
    return keys.size() - 1;
  };
  // Per identity kind (combined, geometry, stable, family): identity -> (count, index) of the draws
  // with one position matrix. The family last: Metroid Prime 3's level chunks change their
  // surfaces from frame to frame (Elysia: 21 of 37 chunks paired by their family alone, 3 by more,
  // too few to find the camera).
  using Census = std::array<std::unordered_map<u64, std::pair<u32, u32>>, 4>;
  // (Within its pass, for a pass told apart by its copy.)
  const auto id_of = [](const RetainedDraw& d, size_t kind) {
    const u64 id = kind == 0 ? d.combined_id :
                   kind == 1 ? d.geometry_id :
                   kind == 2 ? d.stable_id :
                               d.family_id;
    return id != 0 && d.pass != 0 ? MixKeys(id, d.pass) : id;
  };
  const auto census = [&id_of](const Frame& f, bool (*counted)(const RetainedDraw&)) {
    Census ids;
    for (u32 i = 0; i < f.draws.size(); ++i)
    {
      const RetainedDraw& d = f.draws[i];
      if (!counted(d))
        continue;
      for (size_t kind = 0; kind < ids.size(); ++kind)
      {
        const u64 id = id_of(d, kind);
        if (id == 0)
          continue;
        auto& entry = ids[kind][id];
        ++entry.first;
        entry.second = i;
      }
    }
    return ids;
  };
  // A draw's partner by the most specific identity unique in both frames (some games change a
  // draw's full identity every frame: Mario Kart Wii); a wrong pair disagrees with the camera.
  const auto partner_of = [&id_of, &previous](const RetainedDraw& d, const Census& current_ids,
                                              const Census& previous_ids) {
    const RetainedDraw* p = nullptr;
    for (size_t kind = 0; kind < current_ids.size() && !p; ++kind)
    {
      const u64 id = id_of(d, kind);
      if (id == 0 || current_ids[kind].at(id).first != 1)
        continue;
      const auto past = previous_ids[kind].find(id);
      if (past != previous_ids[kind].end() && past->second.first == 1)
        p = &previous.draws[past->second.second];
    }
    return p;
  };

  // The game's camera (vr.set_interpolation_camera) first: each frame's view, from the draws drawn
  // with it alone. The previous frame's from the views read until this seal (its own field has
  // passed: in single core a frame is sealed before the field that reads its camera); this
  // frame's from them too, or else from the draws whose partner had the previous view. Those
  // draws are then level geometry for the estimate and the blends too (ClearViewProxies).
  std::optional<Affine> engine_motion;
  if (!frame.engine_views.empty())
  {
    if (!previous.engine_view)
      previous.engine_view = FindViewDraws(previous, frame.engine_views);
    if (!frame.engine_view)
      frame.engine_view = FindViewDraws(frame, frame.engine_views);
    if (!frame.engine_view && previous.engine_view)
    {
      const Census previous_all = census(previous, CanShowView);
      const Census current_all = census(frame, CanShowView);
      std::vector<ViewDraws> found;
      for (const RetainedDraw& d : frame.draws)
      {
        if (!CanShowView(d))
          continue;
        const RetainedDraw* p = partner_of(d, current_all, previous_all);
        if (!p)
          continue;
        const std::optional<Affine> before = SingleTransform(previous, *p);
        if (!before || !SameView(*before, previous.engine_view->view))
          continue;
        if (const std::optional<Affine> now = SingleTransform(frame, d))
          AddViewDraw(&found, *now, ViewportKey(d));
      }
      frame.engine_view = MostViewDraws(found);
    }
    ClearViewProxies(previous);
    ClearViewProxies(frame);
    if (frame.engine_view && previous.engine_view)
    {
      if (const std::optional<Affine> inverse = InvertAffine(previous.engine_view->view))
      {
        // The camera's motion in view space, whatever viewport the frame is drawn in.
        engine_motion = MultiplyAffine(frame.engine_view->view, *inverse);
        for (const u64 viewport : frame.engine_view->viewports)
          group(viewport);
      }
    }
  }

  const Census previous_ids = census(previous, ShowsCamera);
  const Census current_ids = census(frame, ShowsCamera);
  std::vector<std::vector<std::pair<Affine, Affine>>> pairs;
  // The distance of each pair's draw from the camera (its matrix, or its vertices' centre).
  std::vector<std::vector<float>> distances;
  // The partners first. A mesh's vertex fit is slow (Sonic Adventure 2 has 140 such partners a
  // frame): at most MAX_FITS, spread over the frame (the estimate needs 8 that agree, and 30%).
  constexpr u32 MAX_FITS = 48;
  std::vector<std::pair<const RetainedDraw*, const RetainedDraw*>> partners;
  u32 fit_candidates = 0;
  for (const RetainedDraw& d : frame.draws)
  {
    if (!ShowsCamera(d))
      continue;
    const RetainedDraw* p = partner_of(d, current_ids, previous_ids);
    if (!p)
      continue;
    if (ViewportKey(*p) != ViewportKey(d))
      continue;
    if (!d.cpu_vertices.empty())
    {
      // The motion of its vertices, when they moved rigidly.
      if (p->cpu_vertices.empty() || p->vertex_count != d.vertex_count ||
          p->vertex_stride != d.vertex_stride || p->position_offset != d.position_offset)
      {
        continue;
      }
      ++fit_candidates;
    }
    partners.emplace_back(&d, p);
  }

  const u32 fit_stride = std::max<u32>(1, (fit_candidates + MAX_FITS - 1) / MAX_FITS);
  u32 fit_index = 0;
  frame.view_pairs.clear();
  for (const auto& [current_draw, p] : partners)
  {
    const RetainedDraw& d = *current_draw;
    const u64 key = ViewportKey(d);
    std::pair<Affine, Affine> pair;
    if (!d.cpu_vertices.empty())
    {
      if (fit_index++ % fit_stride != 0)
        continue;
      const float* t = &d.match_transform[0];
      const float distance = std::sqrt(t[3] * t[3] + t[7] * t[7] + t[11] * t[11]);
      const std::optional<Affine> fit =
          FitRigidMotion(PositionsOf(*p), PositionsOf(d), 0.002f * upm + 1.0e-3f * distance);
      if (!fit)
        continue;
      pair = {IDENTITY_AFFINE, *fit};
    }
    else
    {
      const std::optional<Affine> past_transform = SingleTransform(previous, *p);
      const std::optional<Affine> current_transform = SingleTransform(frame, d);
      if (!past_transform || !current_transform)
        continue;
      pair = {*past_transform, *current_transform};
      frame.view_pairs.push_back({*past_transform, *current_transform, key,
                                  static_cast<u32>(current_draw - frame.draws.data()),
                                  static_cast<u32>(p - previous.draws.data())});
    }
    const size_t g = group(key);
    if (pairs.size() <= g)
    {
      pairs.resize(g + 1);
      distances.resize(g + 1);
    }
    pairs[g].push_back(pair);
    const float* t = &d.match_transform[0];
    distances[g].push_back(std::sqrt(t[3] * t[3] + t[7] * t[7] + t[11] * t[11]));
  }
  pairs.resize(keys.size());
  distances.resize(keys.size());

  // Near-camera proxies whose matrices, in both frames, are exactly those of a draw above: one more
  // draw of that motion, not a new one. Metroid Prime 3 draws its level with one matrix whose
  // origin is 500 units away: next to a wall, 20 of Elysia's 27 pieces lie ten times closer than
  // that and are proxies. The 8 pairs left were too few for the estimate, no camera was found,
  // and the proxies, moved by their matrix's motion scaled down, opened cracks between the floor
  // and the walls. (Rogue Leader's engine glows share their ship's matrix: they add to its motion.)
  if (std::ranges::any_of(frame.draws, ProxyShowsCamera))
  {
    const auto pair_key = [](const Affine& before, const Affine& now) {
      u64 key = 0;
      for (const Affine* m : {&before, &now})
      {
        for (const float v : *m)
          key = MixKeys(key, std::bit_cast<u32>(v));
      }
      return key;
    };
    std::vector<std::unordered_set<u64>> shown(pairs.size());
    for (size_t g = 0; g < pairs.size(); ++g)
    {
      for (const auto& [before, now] : pairs[g])
        shown[g].insert(pair_key(before, now));
    }
    const Census previous_all = census(previous, ShowsCameraOrProxy);
    const Census current_all = census(frame, ShowsCameraOrProxy);
    for (const RetainedDraw& d : frame.draws)
    {
      if (!ProxyShowsCamera(d))
        continue;
      const RetainedDraw* p = partner_of(d, current_all, previous_all);
      if (!p || ViewportKey(*p) != ViewportKey(d))
        continue;
      const auto it = std::ranges::find(keys, ViewportKey(d));
      if (it == keys.end())
        continue;
      const size_t g = static_cast<size_t>(it - keys.begin());
      const std::optional<Affine> before = SingleTransform(previous, *p);
      const std::optional<Affine> now = SingleTransform(frame, d);
      if (!before || !now || !shown[g].contains(pair_key(*before, *now)))
        continue;
      pairs[g].emplace_back(*before, *now);
      const float* t = &d.match_transform[0];
      distances[g].push_back(std::sqrt(t[3] * t[3] + t[7] * t[7] + t[11] * t[11]));
    }
  }

  // The game's camera from the draws drawn with a view alone, checked against the level pieces:
  // at least three pairs must have moved by it exactly. The matrix a patch reads at a field can be
  // another pass's (Sonic Adventure DX's Mystic Ruins), drawn by a few draws too, and the motion
  // between it and the camera's view is nonsense (hundreds of units, a quarter turn).
  if (engine_motion && frame.view_pairs.size() >= 3)
  {
    u32 support = 0;
    for (const ViewPair& pair : frame.view_pairs)
      support += SameView(pair.now, MultiplyAffine(*engine_motion, pair.before)) ? 1 : 0;
    if (support < 3)
    {
      engine_motion.reset();
      frame.engine_view.reset();
    }
  }
  // No draw with the view alone (Sonic Adventure DX draws each level piece as the view times its
  // own transform): the motion between two views read that the level pieces moved by exactly.
  // When this frame's view is not read yet (single core: its field comes after its seal), the
  // previous frame's is: the draws that moved by the previous step's motion stayed put in the
  // world, and the motion they share now is the camera's.
  if (!engine_motion && !frame.engine_views.empty())
  {
    // Meshes the game transforms itself count too, by their vertices: their identity changes with
    // them every frame, so few have a partner (Sonic Adventure 2 draws much of Pyramid Cave so).
    std::vector<ViewMesh> meshes_before, meshes_now;
    for (const Frame* f : {&previous, &frame})
    {
      for (u32 i = 0; i < f->draws.size(); ++i)
      {
        const RetainedDraw& d = f->draws[i];
        if (ShowsCamera(d) && !d.cpu_vertices.empty() && HasPositions(d))
          (f == &frame ? meshes_now : meshes_before).push_back(ViewMeshOf(d, i));
      }
    }
    std::optional<ViewsMotion> found =
        MotionBetweenViews(frame.engine_views, frame.view_pairs, meshes_before, meshes_now);
    if (!found)
    {
      if (std::optional<ViewsMotion> before =
              MotionBetweenViews(frame.engine_views, previous.view_pairs))
      {
        std::ranges::sort(before->draws);
        std::vector<const ViewPair*> settled;
        for (const ViewPair& pair : frame.view_pairs)
        {
          if (std::ranges::binary_search(before->draws, pair.partner))
            settled.push_back(&pair);
        }
        found = SharedMotion(settled);
        if (found)
          found->view = MultiplyAffine(found->motion, before->view);
      }
    }
    // The same with meshes the game transforms itself: the previous frame's that moved by its
    // camera, onto their look-alikes now (Sonic Adventure 2's tunnels in Pyramid Cave).
    if (!found && previous.engine_view && !previous.settled_meshes.empty())
    {
      std::vector<ViewMesh> settled;
      for (const u32 i : previous.settled_meshes)
      {
        if (HasPositions(previous.draws[i]))
          settled.push_back(ViewMeshOf(previous.draws[i], i));
      }
      found = SharedMeshMotion(settled, meshes_now, previous.engine_step.value_or(IDENTITY_AFFINE));
      if (found)
        found->view = MultiplyAffine(found->motion, previous.engine_view->view);
    }
    if (found)
    {
      engine_motion = found->motion;
      for (const u32 draw : found->draws)
      {
        if (!frame.draws[draw].cpu_vertices.empty())
          frame.settled_meshes.push_back(draw);
      }
      frame.engine_view = ViewDraws{found->view, std::move(found->viewports), found->support};
    }
  }

  frame.engine_step = engine_motion;

  // Each viewport's motion, and its blend for the replays.
  std::vector<s8> camera_of_group(keys.size(), -1);
  motions->assign(keys.size(), Affine{});
  rotations->assign(keys.size(), Affine{});
  frame.camera_groups = static_cast<u32>(keys.size());
  std::vector<size_t> cut_groups;
  for (size_t g = 0; g < keys.size() && frame.cameras.size() < 127; ++g)
  {
    CameraEstimateReport report;
    std::optional<CameraMotion> estimate;
    const float tolerance = 0.02f * std::max(upm, 0.0001f);
    bool from_engine = false;
    if (engine_motion && std::ranges::find(frame.engine_view->viewports, keys[g]) !=
                             frame.engine_view->viewports.end())
    {
      from_engine = true;
      // The game's camera. What the estimate finds from the draws, for the log.
      estimate = CameraMotion{*engine_motion, 0};
      ++frame.camera_engine;
      if (options.camera_estimate && options.log)
      {
        const std::optional<CameraMotion> guess =
            EstimateCameraMotion(pairs[g], tolerance, nullptr, distances[g]);
        if (guess && SameMotion(guess->motion, *engine_motion, tolerance))
          ++frame.camera_engine_agreed;
        else
          ++frame.camera_engine_differed;
      }
    }
    else if (options.camera_estimate)
    {
      const auto travel = s_state.camera_travel.find(keys[g]);
      const Affine* continued = travel != s_state.camera_travel.end() ?
                                    ContinuedTravel(travel->second, frame.sequence) :
                                    nullptr;
      estimate = EstimateCameraMotion(pairs[g], tolerance, &report, distances[g], continued);
      if (estimate && report.far_world)
        ++frame.camera_far;
    }
    else
    {
      ++frame.camera_estimate_off;
      s_state.camera_travel.erase(keys[g]);
      continue;
    }
    CameraBlend blend;
    if (!estimate || !blend.Prepare(estimate->motion))
    {
      if (report.pairs < 8)
      {
        ++frame.camera_few;
      }
      else
      {
        ++frame.camera_split;
        frame.camera_split_pairs += report.pairs;
        frame.camera_split_inliers += report.inliers;
        frame.camera_split_runner_up += report.runner_up;
        frame.camera_split_distance += report.distance;
        frame.camera_split_runner_up_distance += report.runner_up_distance;
      }
      s_state.camera_travel.erase(keys[g]);
      continue;
    }
    std::vector<float>& d = distances[g];
    float scene_distance = 0.0f;
    if (!d.empty())
    {
      std::nth_element(d.begin(), d.begin() + d.size() / 2, d.end());
      scene_distance = d[d.size() / 2];
    }
    CameraTravel& travel = s_state.camera_travel[keys[g]];
    // The game's camera, whose patch says it starts and stops abruptly: its motion is exact, and
    // only a jump is a cut (Skies of Arcadia's battle camera swoops in, its turn halving every
    // frame, or starts a sweep from still: the travel rule took three frames of each for cuts).
    if (from_engine && frame.engine_cuts == InterpolationCameraSource::CutRule::Jumps)
    {
      travel.sequence = frame.sequence;
      travel.motion = estimate->motion;
      travel.cuts = 0;
      travel.tentative = false;
      if (IsCameraJump(estimate->motion, scene_distance))
      {
        cut_groups.push_back(g);
        continue;
      }
      (*motions)[g] = estimate->motion;
      Affine& rotation = (*rotations)[g];
      rotation = estimate->motion;
      rotation[3] = rotation[7] = rotation[11] = 0.0f;
      camera_of_group[g] = static_cast<s8>(frame.cameras.size());
      frame.cameras.push_back(blend);
      continue;
    }
    if (AdvanceCameraTravel(travel, estimate->motion, frame.sequence, scene_distance))
    {
      cut_groups.push_back(g);
      continue;
    }
    (*motions)[g] = estimate->motion;
    Affine& rotation = (*rotations)[g];
    rotation = estimate->motion;
    rotation[3] = rotation[7] = rotation[11] = 0.0f;
    camera_of_group[g] = static_cast<s8>(frame.cameras.size());
    frame.cameras.push_back(blend);
  }
  // A viewport whose camera cut: the frame's cut when it holds the scene (the most draws). Another
  // pass is drawn as in the frame, alone: Super Mario Sunshine renders 24 draws to a texture with a
  // camera that steps 150 units every 40 frames, and the whole picture went without its blends for
  // two frames each time, with the playback clock started again.
  if (!cut_groups.empty())
  {
    std::vector<u32> draws_of(keys.size(), 0);
    for (const RetainedDraw& d : frame.draws)
    {
      const auto it = std::ranges::find(keys, ViewportKey(d));
      if (d.interpolable && it != keys.end())
        ++draws_of[it - keys.begin()];
    }
    const u32 most = std::ranges::max(draws_of);
    *cut = std::ranges::any_of(cut_groups, [&](size_t g) { return draws_of[g] >= most; });
    if (!*cut)
    {
      for (RetainedDraw& d : frame.draws)
      {
        const auto it = std::ranges::find(keys, ViewportKey(d));
        if (d.interpolable && it != keys.end() &&
            Common::Contains(cut_groups, static_cast<size_t>(it - keys.begin())))
        {
          d.interpolable = false;
        }
      }
      frame.viewport_cuts = static_cast<u32>(cut_groups.size());
    }
  }
  for (RetainedDraw& d : frame.draws)
  {
    if (!d.interpolable || d.texture_pass)
      continue;
    const auto it = std::ranges::find(keys, ViewportKey(d));
    if (it != keys.end())
      d.camera = camera_of_group[it - keys.begin()];
  }
  std::vector<const Affine*> previous_motion(previous.draws.size(), nullptr);
  for (size_t i = 0; i < previous.draws.size(); ++i)
  {
    const RetainedDraw& d = previous.draws[i];
    if (!d.interpolable || d.texture_pass)
      continue;
    const auto it = std::ranges::find(keys, ViewportKey(d));
    if (it != keys.end() && camera_of_group[it - keys.begin()] >= 0)
    {
      previous_motion[i] =
          IsSkybox(d) ? &(*rotations)[it - keys.begin()] : &(*motions)[it - keys.begin()];
    }
  }
  return previous_motion;
}

// The previous frame's matrices in the current frame's view space (motion * matrix), so the
// pairing and the blends see only the draws' own motion: its vertex blocks' matrices that its
// interpolable draws use (once each), and their transforms and predictions.
void RebasePrevious(Frame& previous, std::span<const Affine* const> motion,
                    std::vector<Affine>* transforms, std::vector<Affine>* predictions)
{
  transforms->resize(previous.draws.size());
  predictions->resize(previous.draws.size());
  std::vector<u64> rows_done(previous.vs_blocks.size(), 0);
  std::vector<u32> normals_done(previous.vs_blocks.size(), 0);
  std::vector<u8> one_matrix_done(previous.vs_blocks.size(), 0);
  for (size_t i = 0; i < previous.draws.size(); ++i)
  {
    const RetainedDraw& d = previous.draws[i];
    (*transforms)[i] = d.transform;
    (*predictions)[i] = d.predicted;
    const Affine* m = motion[i];
    if (!m)
      continue;
    (*transforms)[i] = MultiplyAffine(*m, d.transform);
    (*predictions)[i] = MultiplyAffine(*m, d.predicted);
    const Affine normal = NormalTransform(*m);
    VSBlock& block = previous.vs_blocks[d.vs_block];
    if (d.rows_mask == 0)
    {
      if (one_matrix_done[d.vs_block] == 0)
      {
        one_matrix_done[d.vs_block] = 1;
        AffineToRows(MultiplyAffine(*m, RowsToAffine(&block.posnormalmatrix[0])),
                     &block.posnormalmatrix[0]);
        TransformNormalRows(normal, &block.posnormalmatrix[3]);
      }
      continue;
    }
    for (u64 mask = d.rows_mask; mask != 0; mask &= mask - 1)
    {
      const u32 row = static_cast<u32>(std::countr_zero(mask));
      if (row + 3 > 64 || (rows_done[d.vs_block] & (u64{7} << row)) != 0)
        continue;
      rows_done[d.vs_block] |= u64{7} << row;
      AffineToRows(MultiplyAffine(*m, RowsToAffine(&block.transformmatrices[row])),
                   &block.transformmatrices[row]);
      const u32 normal_row = NormalRow(row);
      if (normal_row + 3 > 32 || (normals_done[d.vs_block] & (7u << normal_row)) != 0)
        continue;
      normals_done[d.vs_block] |= 7u << normal_row;
      TransformNormalRows(normal, &block.normalmatrices[normal_row]);
    }
  }
}

// All the pieces' indices.
u32 TotalIndices(const RetainedDraw& draw)
{
  u32 total = draw.num_indices;
  for (const RetainedDraw::Piece& piece : draw.pieces)
    total += piece.num_indices;
  return total;
}

// A view-space mesh against its partner: the same vertices (count, stride, layout), the previous
// ones taken into the current camera (motion, nullptr: none). Unmoved meshes are left to the
// camera; false when it cannot be blended. A mesh the game rewrites under a matrix still in the
// world (BlendRewrittenMesh) is blended in its model space, the same in both frames (no motion).
bool PrepareVertexBlend(Frame& frame, RetainedDraw& draw, const RetainedDraw& partner,
                        const Affine* motion, float upm)
{
  const std::vector<u8>& now_data = VerticesOf(draw);
  const std::vector<u8>& before_data = VerticesOf(partner);
  if (before_data.size() != now_data.size() || partner.vertex_count != draw.vertex_count ||
      partner.vertex_stride != draw.vertex_stride || TotalIndices(partner) != TotalIndices(draw) ||
      partner.position_offset != draw.position_offset ||
      partner.normal_offset != draw.normal_offset)
  {
    draw.note = Note::VertexLayout;
    return false;
  }
  const Affine& m = motion ? *motion : IDENTITY_AFFINE;
  const u32 stride = draw.vertex_stride;
  // A rewritten mesh is compared in its model space, without the camera's motion: only the float
  // precision of its coordinates (world coordinates far from the origin: Crash's are 190 units
  // out) is noise.
  const bool model_space = draw.cpu_vertices.empty();
  // Whether a vertex moved: float noise of the camera's motion grows with the distance (0.025 at
  // 1000 units). Most meshes stay where the camera puts them.
  const float still_tolerance2 = model_space ? 1.0e-12f : 1.0e-8f;
  bool moved = false;
  for (u32 v = 0; v < draw.vertex_count && !moved; ++v)
  {
    float p[3], c[3];
    std::memcpy(p, before_data.data() + v * stride + draw.position_offset, sizeof(p));
    std::memcpy(c, now_data.data() + v * stride + draw.position_offset, sizeof(c));
    float step2 = 0.0f, distance2 = 0.0f;
    for (int r = 0; r < 3; ++r)
    {
      const float q = m[r * 4] * p[0] + m[r * 4 + 1] * p[1] + m[r * 4 + 2] * p[2] + m[r * 4 + 3];
      step2 += (q - c[r]) * (q - c[r]);
      distance2 += c[r] * c[r];
    }
    // NaN: moved (refused below).
    moved = !(step2 <= still_tolerance2 * std::max(1.0f, distance2));
  }
  if (!moved)
  {
    draw.note = Note::VertexStill;
    return true;
  }
  const Affine n = NormalTransform(m);
  PreviousVertices previous;
  previous.positions.resize(static_cast<size_t>(draw.vertex_count) * 3);
  if (draw.normal_offset >= 0)
    previous.normals.resize(previous.positions.size());
  // The vertices' mean step, and the mesh's mean radius around its centre: a view-space mesh's
  // match_transform has it (UpdateVertexCentre); a rewritten mesh's is found in its model space.
  double step_sum = 0.0, radius_sum = 0.0;
  std::array<float, 3> centre = {draw.match_transform[3], draw.match_transform[7],
                                 draw.match_transform[11]};
  if (draw.cpu_vertices.empty())
  {
    std::array<double, 3> sum{};
    for (u32 v = 0; v < draw.vertex_count; ++v)
    {
      float c[3];
      std::memcpy(c, now_data.data() + v * stride + draw.position_offset, sizeof(c));
      for (int r = 0; r < 3; ++r)
        sum[r] += c[r];
    }
    for (int r = 0; r < 3; ++r)
      centre[r] = static_cast<float>(sum[r] / draw.vertex_count);
  }
  for (u32 v = 0; v < draw.vertex_count; ++v)
  {
    float p[3], c[3];
    std::memcpy(p, before_data.data() + v * stride + draw.position_offset, sizeof(p));
    std::memcpy(c, now_data.data() + v * stride + draw.position_offset, sizeof(c));
    float step2 = 0.0f, radius2 = 0.0f;
    for (int r = 0; r < 3; ++r)
    {
      const float q = m[r * 4] * p[0] + m[r * 4 + 1] * p[1] + m[r * 4 + 2] * p[2] + m[r * 4 + 3];
      if (!std::isfinite(q) || !std::isfinite(c[r]))
      {
        draw.note = Note::VerticesTooFar;
        return false;
      }
      previous.positions[v * 3 + r] = q;
      step2 += (q - c[r]) * (q - c[r]);
      radius2 += (c[r] - centre[r]) * (c[r] - centre[r]);
    }
    step_sum += std::sqrt(step2);
    radius_sum += std::sqrt(radius2);
    if (draw.normal_offset >= 0)
    {
      float a[3];
      std::memcpy(a, before_data.data() + v * stride + draw.normal_offset, sizeof(a));
      for (int r = 0; r < 3; ++r)
        previous.normals[v * 3 + r] = n[r * 4] * a[0] + n[r * 4 + 1] * a[1] + n[r * 4 + 2] * a[2];
    }
  }
  const std::vector<float> now = PositionsOf(draw);
  // The same vertices in another order, in place (Crazy Gadget's lit floor bars, which the game
  // lists anew as the lights cycle): still, drawn where the camera puts it.
  {
    const float distance =
        std::sqrt(centre[0] * centre[0] + centre[1] * centre[1] + centre[2] * centre[2]);
    // In model space, within float precision: a dense mesh that moved little has its vertices
    // near others of the previous frame (Crash's head, 2000 vertices, 0.04 units a frame on a
    // slow platform, came out listed anew in place, 0.04 units off).
    const float tolerance = model_space ?
                                2.0e-5f * distance + 1.0e-4f :
                                0.002f * std::max(upm, 1.0f) + 2.0e-4f * distance + 1.0e-3f;
    if (ReorderedInPlace(now, previous.positions, tolerance))
    {
      ++frame.reordered;
      draw.note = Note::Reordered;
      return true;
    }
  }
  // Vertices that went further than the mesh is wide around its centre (the centre's own step
  // aside) are another mesh's: a wrong pair, not a deformation. Drawn as in the frame.
  float centre_step2 = 0.0f;
  {
    float previous_centre[3] = {};
    for (u32 v = 0; v < draw.vertex_count; ++v)
    {
      for (int r = 0; r < 3; ++r)
        previous_centre[r] += previous.positions[v * 3 + r];
    }
    for (int r = 0; r < 3; ++r)
    {
      const float d = previous_centre[r] / static_cast<float>(draw.vertex_count) - centre[r];
      centre_step2 += d * d;
    }
  }
  if (!(step_sum <=
        (std::sqrt(centre_step2) + radius_sum / draw.vertex_count) * draw.vertex_count + 1.0e-3))
  {
    draw.note = Note::VerticesTooFar;
    return false;
  }
  // Vertices that jumped: a particle's slot given to a new particle (its previous position put
  // where the others' step takes it), or a shape built anew every frame (Sonic Adventure 2's
  // shield: no blend, it then moves with what it touches).
  if (!SettleJumpedVertices(now, previous.positions))
  {
    draw.note = Note::VerticesJumped;
    return false;
  }
  // Its shape changed (SA2B VR: a shield built anew in another shape each frame): blended vertex
  // by vertex it was torn apart; it follows what it surrounds instead.
  if (ShapeChanged(now, previous.positions))
  {
    ++frame.shape_changes;
    draw.note = Note::ShapeChanged;
    return false;
  }
  previous.turn = FitVertexTurn(previous.positions, now);
  frame.vertex_turns += previous.turn ? 1 : 0;
  draw.blend = Blend::Vertices;
  draw.note = Note::VertexBlend;
  draw.previous_vertices = static_cast<u32>(frame.previous_vertices.size());
  frame.previous_vertices.push_back(std::move(previous));
  ++frame.vertex_blended;
  return true;
}

// The identities a match remembers as rewritten meshes (Frame::rewritten_meshes: one or two a
// mesh), and the matches after which one found in place is copied again, to see whether it moves
// now.
constexpr size_t MAX_REWRITTEN_MESHES = 512;
constexpr u8 REWRITTEN_STILL_RECHECK = 30;

// A mesh made of separate quads only (four vertices in each of its pieces): particles. Crash
// Bandicoot's Tornado Alley draws its leaves in the wind one to 128 to a draw, in the world, and
// which leaf a draw holds shifts from one frame to the next as leaves come and go: a draw's partner
// held its neighbours, 4 to 20 units away, and the vertex blend swept them through the camera.
bool IsQuadParticles(const RetainedDraw& d)
{
  return d.piece_vertices == 4 && std::ranges::all_of(d.pieces, [](const RetainedDraw::Piece& p) {
           return p.vertex_count == 4;
         });
}

// A draw whose matrix is still in the world (it moved with the camera alone) and whose vertices
// changed (another geometry identity than its partner's): the game moved the mesh in the world by
// rewriting its vertices. Crash Bandicoot: The Wrath of Cortex skins Crash in world space under the
// camera's matrix: drawn as in the frame, his body stayed where the camera between the frames put
// his new vertices, a step behind a camera that followed him (32 pixels on the bonus platform), and
// juddered. Its vertices, copied once it was seen rewritten (CopyRewrittenVertices: from the frame
// after the match that saw it), are blended in its model space: the world's in both frames. The
// verdict, moved or not, goes to the next match: a mesh rewritten in place (its texture coordinates
// scrolled) is not copied again for REWRITTEN_STILL_RECHECK frames.
void BlendRewrittenMesh(Frame& frame, const Frame& previous, RetainedDraw& draw,
                        const RetainedDraw& partner, bool vertex_blends, float upm)
{
  // Lines and points keep the game's frame (RetainedDraw::lines_or_points).
  if (draw.lines_or_points && draw.geometry_id != partner.geometry_id)
  {
    draw.note = Note::LineParticles;
    return;
  }
  // Quad particles keep the motions of their pieces (PrepareOwnMotions), as a mesh the game moved
  // by its vertices.
  if (draw.geometry_id == 0 || partner.geometry_id == 0 ||
      draw.geometry_id == partner.geometry_id || !draw.interpolable || draw.rows_mask != 0 ||
      draw.sprites || IsQuadParticles(draw) ||
      frame.rewritten_meshes.size() >= MAX_REWRITTEN_MESHES)
  {
    return;
  }
  // Moved until its vertices tell, or as the last match found: the matches since it was found in
  // place (0: moved).
  u8 still_for = 0;
  auto known = previous.rewritten_meshes.find(draw.first_batch_stable_id);
  if (known == previous.rewritten_meshes.end())
    known = previous.rewritten_meshes.find(draw.stable_id);
  if (known != previous.rewritten_meshes.end() && known->second != 0)
    still_for = known->second >= REWRITTEN_STILL_RECHECK ? 0 : static_cast<u8>(known->second + 1);
  if (vertex_blends && !draw.rewritten_vertices.empty() && !partner.rewritten_vertices.empty())
  {
    if (PrepareVertexBlend(frame, draw, partner, nullptr, upm) && draw.blend == Blend::Vertices)
    {
      draw.note = Note::RewrittenMesh;
      // Not a near-camera proxy: its vertices are blended where they are. Nor moved by the
      // motions of its pieces (PrepareOwnMotions) on top: a piece of 12 vertices at Crash's mouth
      // went a step back twice and left a hole in his jaw.
      draw.proxy_scale = 0.0f;
      frame.rewritten -= static_cast<u32>(draw.own_motions.size());
      draw.own_motions.clear();
      ++frame.rewritten_meshes_blended;
    }
    still_for = draw.note == Note::VertexStill || draw.note == Note::Reordered ? 1 : 0;
  }
  // By its first batch's identity, which the recorder knows first, and by its own: a draw of
  // several batches has it once they all joined, whether they were cut there or not
  // (CopyRewrittenVertices).
  frame.rewritten_meshes.emplace(draw.first_batch_stable_id, still_for);
  frame.rewritten_meshes.emplace(draw.stable_id, still_for);
}

// Meshes the game moved itself that no pair placed (a vertex count that changed: a mouth's
// shapes, the flame of Shadow's air shoes; a family left unstable; a refused pair) take the steps
// of the vertex-blended meshes they touch (FollowNearestBlended). Drawn as in their frame, they
// stayed where the camera put them while the character around them was drawn between its two
// frames: in Sonic Adventure 2 the head came through the face (the muzzle), and the shoes' flame
// ran ahead of Shadow at speed. placed: the draws a pair blended or found still in the world.
//
// Layers (SA2B VR's MarkLayers): three to 64 small meshes of one shape (pipeline state, vertex
// count, topology) at one place, each with two others centred within three quarters of its size: a
// shield's bands, which the game moves round the dome from frame to frame, so a band's partner is
// often the band that was elsewhere, and its own blend swept it across the dome. They lead nothing,
// and keep their own blend only when it takes the step of what they surround (within a quarter of
// their size); else they move in one piece by that step, or by that of the nearest layer of their
// group that has one. Only meshes as small as followers (2 m across): level pieces side by side
// (SA2's Hidden Base sand, Crazy Gadget's walls) took the step of a mech's jet flame or a spin
// ball.
void FollowBlendedMeshes(Frame& frame, const std::vector<bool>& placed, float upm)
{
  // A follower's vertices against the blended vertices near it, at most (about 2 ms), and all the
  // followers' in a frame: Sonic Adventure 2's Chaos fights have a hundred followers, whose search
  // took 7 ms a frame, on the game's own thread in single core.
  constexpr u64 MAX_FOLLOW_TESTS = 1u << 21;
  constexpr size_t MIN_LAYERS = 3;
  constexpr size_t MAX_LAYERS = 64;
  constexpr float LAYER_REACH = 0.75f;
  constexpr float LAYER_STEP = 0.25f;
  u64 tests_left = MAX_FOLLOW_TESTS;
  // Followers are a character's parts: at most a meter in half-size (SA2B VR: 40 units). Without a
  // known scale, no limit.
  const float max_radius = upm > 1.0f ? upm : 0.0f;

  struct Layer
  {
    u64 shape = 0;
    std::array<float, 3> centre{};
    float size = 0.0f;
    std::optional<std::array<float, 3>> step;
  };
  std::unordered_map<u32, Layer> layers;
  if (max_radius > 0.0f)
  {
    std::unordered_map<u64, std::vector<u32>> by_shape;
    std::unordered_map<u32, Layer> candidates;
    for (u32 i = 0; i < frame.draws.size(); ++i)
    {
      const RetainedDraw& d = frame.draws[i];
      if (!d.interpolable || d.sprites || d.lines_or_points || d.proxy_scale > 0.0f ||
          d.shape_id == 0 || d.vertex_count < 8 || !IsViewSpaceMesh(d) || !HasPositions(d))
      {
        continue;
      }
      std::array<float, 3> low, high;
      float radius;
      MeshBox(PositionsOf(d), &low, &high, &radius);
      if (!(radius <= max_radius))
        continue;
      Layer layer;
      // One effect's layers: of one object when a VR patch tells which.
      const u64 scope = ScopeKey(d);
      layer.shape = scope != 0 ? MixKeys(scope, d.shape_id) : d.shape_id;
      layer.size = 2.0f * radius;
      for (size_t c = 0; c < 3; ++c)
        layer.centre[c] = 0.5f * (low[c] + high[c]);
      candidates.emplace(i, layer);
      by_shape[layer.shape].push_back(i);
    }
    for (const auto& [shape, members] : by_shape)
    {
      if (members.size() < MIN_LAYERS || members.size() > MAX_LAYERS)
        continue;
      for (const u32 a : members)
      {
        const Layer& la = candidates[a];
        u32 neighbours = 0;
        for (const u32 b : members)
        {
          const Layer& lb = candidates[b];
          float d2 = 0.0f;
          for (size_t c = 0; c < 3; ++c)
            d2 += (la.centre[c] - lb.centre[c]) * (la.centre[c] - lb.centre[c]);
          const float reach = LAYER_REACH * la.size;
          neighbours += b != a && d2 <= reach * reach ? 1 : 0;
        }
        if (neighbours >= 2)
          layers.emplace(a, la);
      }
    }
  }

  std::vector<u32> leaders;
  for (u32 i = 0; i < frame.draws.size(); ++i)
  {
    const RetainedDraw& d = frame.draws[i];
    if (d.blend == Blend::Vertices && d.previous_vertices < frame.previous_vertices.size() &&
        HasPositions(d) &&
        frame.previous_vertices[d.previous_vertices].positions.size() ==
            static_cast<size_t>(d.vertex_count) * 3 &&
        !layers.contains(i))
    {
      leaders.push_back(i);
    }
  }
  if (leaders.empty())
    return;
  std::vector<std::vector<float>> leader_positions;
  leader_positions.reserve(leaders.size());
  std::vector<BlendedMesh> meshes(leaders.size());
  for (size_t l = 0; l < leaders.size(); ++l)
  {
    const RetainedDraw& d = frame.draws[leaders[l]];
    leader_positions.push_back(PositionsOf(d));
    BlendedMesh& mesh = meshes[l];
    mesh.now = leader_positions.back();
    mesh.before = frame.previous_vertices[d.previous_vertices].positions;
    MeshBox(mesh.now, &mesh.low, &mesh.high, &mesh.radius);
  }
  const auto step_of = [](std::span<const float> now, std::span<const float> before) {
    return std::array<float, 3>{now[0] - before[0], now[1] - before[1], now[2] - before[2]};
  };
  std::vector<std::pair<u32, std::vector<float>>> followers;
  // Layers their own pair blended whose blend does not take the step of what they surround: moved
  // in one piece by it.
  std::vector<std::pair<u32, std::array<float, 3>>> settled;
  for (u32 i = 0; i < frame.draws.size(); ++i)
  {
    const RetainedDraw& d = frame.draws[i];
    const auto layer = layers.find(i);
    const bool own_blend = layer != layers.end() && placed[i] && d.blend == Blend::Vertices &&
                           d.previous_vertices < frame.previous_vertices.size();
    if (!own_blend &&
        (!d.interpolable || placed[i] || d.blend != Blend::None || d.proxy_scale > 0.0f ||
         d.sprites || d.lines_or_points || !IsViewSpaceMesh(d) || !HasPositions(d)))
    {
      continue;
    }
    const std::vector<float> now = PositionsOf(d);
    u64 tests = 0;
    std::optional<std::vector<float>> before =
        FollowNearestBlended(now, meshes, tests_left, &tests, max_radius);
    tests_left -= std::min(tests, tests_left);
    if (!before)
      continue;
    const std::array<float, 3> step = step_of(now, *before);
    if (layer != layers.end())
      layer->second.step = step;
    if (!own_blend)
    {
      followers.emplace_back(i, std::move(*before));
      continue;
    }
    if (!(MedianStepOff(now, frame.previous_vertices[d.previous_vertices].positions, step) <=
          LAYER_STEP * layer->second.size))
    {
      settled.emplace_back(i, step);
    }
  }
  // A layer that found no step of its own takes that of the nearest layer of its group that has
  // one, within its size.
  for (auto& [i, layer] : layers)
  {
    const RetainedDraw& d = frame.draws[i];
    const bool own_blend = placed[i] && d.blend == Blend::Vertices &&
                           d.previous_vertices < frame.previous_vertices.size();
    if (layer.step || (!own_blend && (placed[i] || d.blend != Blend::None)))
      continue;
    const Layer* nearest = nullptr;
    float nearest_d2 = layer.size * layer.size;
    for (const auto& [j, other] : layers)
    {
      if (j == i || other.shape != layer.shape || !other.step)
        continue;
      float d2 = 0.0f;
      for (size_t c = 0; c < 3; ++c)
        d2 += (layer.centre[c] - other.centre[c]) * (layer.centre[c] - other.centre[c]);
      if (d2 <= nearest_d2)
      {
        nearest_d2 = d2;
        nearest = &other;
      }
    }
    if (!nearest)
      continue;
    const std::array<float, 3> step = *nearest->step;
    const std::vector<float> now = PositionsOf(d);
    if (own_blend)
    {
      if (!(MedianStepOff(now, frame.previous_vertices[d.previous_vertices].positions, step) <=
            LAYER_STEP * layer.size))
      {
        settled.emplace_back(i, step);
      }
      continue;
    }
    std::vector<float> before(now.size());
    for (size_t v = 0; v + 2 < now.size(); v += 3)
    {
      for (size_t c = 0; c < 3; ++c)
        before[v + c] = now[v + c] - step[c];
    }
    followers.emplace_back(i, std::move(before));
  }
  // Applied after the search: the meshes above point into frame.previous_vertices.
  for (const auto& [i, step] : settled)
  {
    RetainedDraw& d = frame.draws[i];
    d.note = Note::Layer;
    PreviousVertices& previous = frame.previous_vertices[d.previous_vertices];
    const std::vector<float> now = PositionsOf(d);
    for (size_t v = 0; v + 2 < now.size(); v += 3)
    {
      for (size_t c = 0; c < 3; ++c)
        previous.positions[v + c] = now[v + c] - step[c];
    }
    // In one piece: not turned, its normals the frame's.
    previous.turn.reset();
    previous.normals.clear();
    ++frame.settled_layers;
  }
  for (auto& [i, before] : followers)
  {
    RetainedDraw& d = frame.draws[i];
    PreviousVertices previous;
    previous.positions = std::move(before);
    d.blend = Blend::Vertices;
    d.note = Note::Follower;
    d.previous_vertices = static_cast<u32>(frame.previous_vertices.size());
    frame.previous_vertices.push_back(std::move(previous));
    ++frame.followers;
  }
  frame.layers += static_cast<u32>(layers.size());
}

// Whether a matrix did not move between the frames once the camera is taken out (float noise
// only): the eye rows then place it, and its vertex block stays the frame's.
bool Unmoved(const float* a, const float* b)
{
  float linear = 0.0f, linear_size = 1.0f, translation = 0.0f, translation_size = 1.0f;
  for (size_t r = 0; r < 3; ++r)
  {
    for (size_t c = 0; c < 3; ++c)
    {
      linear = std::max(linear, std::abs(a[r * 4 + c] - b[r * 4 + c]));
      linear_size = std::max(linear_size, std::abs(b[r * 4 + c]));
    }
    translation = std::max(translation, std::abs(a[r * 4 + 3] - b[r * 4 + 3]));
    translation_size = std::max(translation_size, std::abs(b[r * 4 + 3]));
  }
  // NaN fails.
  return linear <= 1.0e-4f * linear_size && translation <= 1.0e-4f * translation_size;
}

// A matrix's motion between the frames, from the draws whose pair placed it: current -> previous
// (in the current camera's view space), the closest pair kept. The parts of a node are drawn with
// one matrix: a part whose mesh changes every frame (a face's expression, a fist, a thruster's
// flame) has no partner of its own, or a wrong one, and moves with the others.
class MatrixMotions
{
public:
  void Add(const Affine& current, const Affine& previous)
  {
    const double distance = AffineDistanceSquared(previous, current);
    if (!std::isfinite(distance))
      return;
    Entry& e = m_entries[Key(current)];
    if (e.distance < 0.0 || distance < e.distance)
      e = {current, previous, distance};
  }
  // The previous matrix of `current`, and how far it moved.
  const std::pair<Affine, double>* Find(const Affine& current)
  {
    const auto it = m_entries.find(Key(current));
    if (it == m_entries.end() || it->second.current != current)
      return nullptr;
    m_found = {it->second.previous, it->second.distance};
    return &m_found;
  }

private:
  struct Entry
  {
    Affine current{};
    Affine previous{};
    double distance = -1.0;
  };
  static u64 Key(const Affine& m)
  {
    u64 h = 0xCBF29CE484222325ull;
    for (const float v : m)
      h = (h ^ std::bit_cast<u32>(v)) * 0x100000001B3ull;
    return h;
  }
  std::unordered_map<u64, Entry> m_entries;
  std::pair<Affine, double> m_found;
};

// The previous matrices of a palette draw's slots, when the game loaded other objects into them
// (FindMovedPaletteSlots). Fills `remapped`, the partner's block with its rows moved, and returns
// true then.
bool RemapPaletteSlots(const VSBlock& previous, const VSBlock& current, u64 rows_mask,
                       VSBlock* remapped)
{
  std::array<u32, 64> starts{};
  size_t count = 0;
  for (u64 mask = rows_mask; mask != 0; mask &= mask - 1)
  {
    const u32 row = static_cast<u32>(std::countr_zero(mask));
    // Matrices that overlap cannot move apart.
    if (row + 3 > 64 || (count > 0 && row < starts[count - 1] + 3))
      return false;
    starts[count++] = row;
  }
  if (count < 2)
    return false;
  std::array<Affine, 64> before{}, now{};
  for (size_t i = 0; i < count; ++i)
  {
    before[i] = RowsToAffine(&previous.transformmatrices[starts[i]]);
    now[i] = RowsToAffine(&current.transformmatrices[starts[i]]);
  }
  std::array<u32, 64> slot{};
  if (!FindMovedPaletteSlots(std::span(before).first(count), std::span(now).first(count),
                             std::span(slot).first(count)))
  {
    return false;
  }
  *remapped = previous;
  for (size_t i = 0; i < count; ++i)
  {
    const u32 source = starts[slot[i]];
    for (u32 k = 0; k < 3; ++k)
      remapped->transformmatrices[starts[i] + k] = previous.transformmatrices[source + k];
    const u32 to = NormalRow(starts[i]), from = NormalRow(source);
    if (to + 3 <= 32 && from + 3 <= 32)
    {
      for (u32 k = 0; k < 3; ++k)
        remapped->normalmatrices[to + k] = previous.normalmatrices[from + k];
    }
  }
  return true;
}

// The point a pair turns about: of the matrix's origin and its mesh's centre (RetainedDraw::pivot),
// the one that moved less between the two frames. A wheel spinning far from its origin moves its
// centre with the boat and swings its origin around it; a hand turning about the elbow, its origin,
// moves its origin less.
std::array<float, 3> PairPivot(const Affine& before, const Affine& now,
                               const std::array<float, 3>& centre)
{
  if (centre == std::array<float, 3>{})
    return centre;
  const Affine a = AtPivot(before, centre), b = AtPivot(now, centre);
  float origin_step = 0.0f, centre_step = 0.0f;
  for (size_t r = 0; r < 3; ++r)
  {
    origin_step += (now[r * 4 + 3] - before[r * 4 + 3]) * (now[r * 4 + 3] - before[r * 4 + 3]);
    centre_step += (b[r * 4 + 3] - a[r * 4 + 3]) * (b[r * 4 + 3] - a[r * 4 + 3]);
  }
  return centre_step < origin_step ? centre : std::array<float, 3>{};
}

// Whether a one-matrix draw is back where a draw that looks the same was two frames ago
// (previous.earlier, taken into this frame's view space by motion), its partner in the previous
// frame another one (BackWhereItWas). All at the pair's pivot (partner_transform too).
// tests_left: the frame's budget of earlier draws compared (moving look-alikes by the hundred
// would compare each with all).
bool ShownEveryOtherFrame(const Frame& previous, const RetainedDraw& draw,
                          const Affine& partner_transform, const std::array<float, 3>& pivot,
                          const Affine* motion, float upm, u32& tests_left)
{
  const Affine current = AtPivot(draw.transform, pivot);
  // Not a step: nothing to compare (rings turning in place).
  if (!BackWhereItWas(partner_transform, current, current, upm))
    return false;
  const auto [first, last] =
      std::ranges::equal_range(previous.earlier, EarlierKey(draw), {}, &EarlierDraw::key);
  for (auto it = first; it != last && tests_left > 0; ++it, --tests_left)
  {
    const Affine earlier =
        AtPivot(motion ? MultiplyAffine(*motion, it->transform) : it->transform, pivot);
    if (BackWhereItWas(partner_transform, earlier, current, upm))
      return true;
  }
  return false;
}

// The passes into textures: the draws whose viewport lies in the rectangle of a later EFB copy to a
// texture smaller than the picture (before the next full clear; the first such copy ends a draw's
// pass).
// - Orthographic draws with a matrix of their own (native_orthographic) are blended by their two
//   matrices (RetainedDraw::texture_pass). Skyward Sword renders Link from the light into a 256x256
//   corner, copies it, and projects it onto the ground with a texture matrix that replays blend:
//   kept as in the frame, the silhouette had moved within the light's view (the camera lags Link),
//   and the shadow jittered when he ran sideways. Blended by its own two matrices, it takes the
//   halfway pose in the light's view, which the halfway projection on the ground expects.
// - Passes that share a viewport with another pass of the frame are told apart by their copy
//   (RetainedDraw::pass): each is its own camera, and its draws pair only within it. Need for Speed
//   Carbon renders three 64x64 faces of the car's reflection map a frame, two always the same and
//   the third one of four in turn: as one camera, the face in turn blended with another face (the
//   reflections flickered), and its estimate failed one frame in four, which cut the whole frame.
void MarkTexturePasses(Frame& frame)
{
  frame.texture_passes = 0;
  frame.keyed_passes = 0;
  if (!frame.xfb || frame.copies.empty())
    return;
  const MathUtil::Rectangle<int>& picture = frame.xfb->resolve_rect;
  const double picture_area = static_cast<double>(picture.GetWidth()) * picture.GetHeight();
  // The draws since the last full clear that no copy took yet, and each draw's copy.
  std::vector<u32> pending;
  std::vector<s32> copy_of(frame.draws.size(), -1);
  for (const Command& command : frame.commands)
  {
    if (command.kind == CommandKind::FullClear)
    {
      pending.clear();
    }
    else if (command.kind == CommandKind::Draw)
    {
      pending.push_back(command.index);
    }
    else if (command.kind == CommandKind::Copy)
    {
      const MathUtil::Rectangle<int>& rect = frame.copies[command.index].resolve_rect;
      if (static_cast<double>(rect.GetWidth()) * rect.GetHeight() >= 0.9 * picture_area)
        continue;
      std::erase_if(pending, [&](u32 index) {
        RetainedDraw& d = frame.draws[index];
        const AbstractGfx::ViewportAndScissor& vp = d.viewport;
        const float x0 = std::min(vp.viewport_x, vp.viewport_x + vp.viewport_width);
        const float x1 = std::max(vp.viewport_x, vp.viewport_x + vp.viewport_width);
        const float y0 = std::min(vp.viewport_y, vp.viewport_y + vp.viewport_height);
        const float y1 = std::max(vp.viewport_y, vp.viewport_y + vp.viewport_height);
        constexpr float SLACK = 1.0f;
        if (x0 < rect.left - SLACK || y0 < rect.top - SLACK || x1 > rect.right + SLACK ||
            y1 > rect.bottom + SLACK)
        {
          return false;
        }
        copy_of[index] = static_cast<s32>(command.index);
        if (d.native_orthographic && !IsViewSpaceMesh(d))
        {
          d.texture_pass = true;
          d.interpolable = true;
          ++frame.texture_passes;
        }
        return true;
      });
    }
  }

  // The copies of each viewport's passes (ViewportKey: no draw has a pass yet).
  std::vector<std::pair<u64, u32>> passes;
  for (size_t i = 0; i < frame.draws.size(); ++i)
  {
    if (copy_of[i] < 0)
      continue;
    const std::pair<u64, u32> pass{ViewportKey(frame.draws[i]), frame.copies[copy_of[i]].address};
    if (!Common::Contains(passes, pass))
      passes.push_back(pass);
  }
  if (passes.size() < 2)
    return;
  for (size_t i = 0; i < frame.draws.size(); ++i)
  {
    if (copy_of[i] < 0)
      continue;
    const u64 viewport = ViewportKey(frame.draws[i]);
    if (std::ranges::count(passes, viewport, &std::pair<u64, u32>::first) < 2)
      continue;
    // Copies are 32-byte aligned: bit 0 keeps the key from being 0.
    frame.draws[i].pass = frame.copies[copy_of[i]].address | 1;
  }
  for (const auto& [viewport, address] : passes)
  {
    frame.keyed_passes +=
        std::ranges::count(passes, viewport, &std::pair<u64, u32>::first) >= 2 ? 1 : 0;
  }
}

// Returns false when the frame does not continue the previous one (a camera cut).
// The identity two paired draws share (diagnostics), as MatchFrames tries them.
// The index counts of a draw's pieces: its first batch, then RetainedDraw::pieces.
std::vector<u32> PieceIndexCounts(const RetainedDraw& d)
{
  std::vector<u32> counts{d.num_indices};
  for (const RetainedDraw::Piece& piece : d.pieces)
    counts.push_back(piece.num_indices);
  return counts;
}

// The draw number of a draw's last piece.
u32 LastPieceDrawIndex(const RetainedDraw& d)
{
  return d.pieces.empty() ? d.draw_index : d.pieces.back().draw_index;
}

// Dolphin records the batches of one state and one matrix as one draw (ContinueLastDraw). A part
// whose matrix differs by a hair in one frame only is a draw of its own there, and the draw of the
// other pieces pairs with the whole of the other frame's. Draw i, without a partner, was such a
// piece when it comes right after (or right before) a placed draw whose partner holds the pieces
// it lacks there, with the same pipeline, family and index counts. Returns that neighbour (its
// partner holds the piece) and the piece's draw number in the previous frame.
struct SplitPiece
{
  size_t neighbour = 0;
  u32 previous_draw_index = 0;
};
std::optional<SplitPiece> SplitPieceOf(const Frame& frame, const Frame& previous,
                                       const std::vector<s32>& match,
                                       const std::vector<bool>& placed, size_t i)
{
  const RetainedDraw& draw = frame.draws[i];
  const std::vector<u32> own = PieceIndexCounts(draw);
  for (const bool after : {true, false})
  {
    if (after ? i == 0 : i + 1 >= frame.draws.size())
      continue;
    const size_t n = after ? i - 1 : i + 1;
    if (match[n] < 0 || !placed[n])
      continue;
    const RetainedDraw& neighbour = frame.draws[n];
    const RetainedDraw& partner = previous.draws[match[n]];
    // Drawn one after the other, with the partner's state.
    const bool next = after ? draw.draw_index == LastPieceDrawIndex(neighbour) + 1 :
                              neighbour.draw_index == LastPieceDrawIndex(draw) + 1;
    if (!next || draw.pipeline != partner.pipeline || draw.vertex_stride != partner.vertex_stride ||
        draw.family_id == 0 || draw.family_id != partner.family_id || neighbour.rows_mask != 0 ||
        partner.rows_mask != 0)
    {
      continue;
    }
    // The partner's pieces: the neighbour's, then this draw's (or the reverse).
    const std::vector<u32> theirs = PieceIndexCounts(neighbour);
    const std::vector<u32> whole = PieceIndexCounts(partner);
    if (whole.size() < theirs.size() + own.size())
      continue;
    const size_t first = after ? theirs.size() : whole.size() - theirs.size() - own.size();
    const size_t neighbour_first = after ? 0 : whole.size() - theirs.size();
    if (!std::equal(own.begin(), own.end(), whole.begin() + first) ||
        !std::equal(theirs.begin(), theirs.end(), whole.begin() + neighbour_first))
    {
      continue;
    }
    return SplitPiece{.neighbour = n,
                      .previous_draw_index =
                          first == 0 ? partner.draw_index : partner.pieces[first - 1].draw_index};
  }
  return std::nullopt;
}

PairedBy PairedByOf(const RetainedDraw& a, const RetainedDraw& b)
{
  const auto same = [](u64 x, u64 y) { return x != 0 && x == y; };
  return same(a.combined_id, b.combined_id) ? PairedBy::Combined :
         same(a.geometry_id, b.geometry_id) ? PairedBy::Geometry :
         same(a.stable_id, b.stable_id)     ? PairedBy::Stable :
         same(a.family_id, b.family_id)     ? PairedBy::Family :
         same(a.shape_id, b.shape_id)       ? PairedBy::Shape :
         same(a.mesh_id, b.mesh_id)         ? PairedBy::Mesh :
         same(a.form_id, b.form_id)         ? PairedBy::Form :
                                              PairedBy::Other;
}

// Meshes the game rewrites in the world under the camera's matrix (BlendRewrittenMesh) too large
// for a box (MeasureModelBox) all sit at the world's origin for the pairing: the knights of Crash
// Bandicoot's Wizards and Lizards draw their parts with the same materials, and a knight's torso
// took another knight's, 13 units away, as its partner (its vertex blend swept it off its body).
// The centre of its copied vertices places such a draw when every draw without a box of its stable
// identity (material and size) has its copy in both frames; else the origin places them all, the
// same point in both frames (Crash's head, cut in two batches in one frame and not copied there,
// lost its partner when its previous frame placed it at its centre). For each draw of a frame, its
// centre in its model space, or none.
using CopiedCentres = std::vector<std::optional<std::array<float, 3>>>;
std::array<CopiedCentres, 2> FindCopiedCentres(const Frame& previous, const Frame& frame)
{
  const auto without_box = [](const RetainedDraw& d) {
    return d.interpolable && !d.model_box && d.rows_mask == 0 && d.cpu_vertices.empty();
  };
  const auto copied = [](const RetainedDraw& d) {
    return d.position_offset >= 0 && d.vertex_count != 0 &&
           d.rewritten_vertices.size() >= static_cast<size_t>(d.vertex_count) * d.vertex_stride;
  };
  std::unordered_map<u64, bool> all_copied;
  for (const Frame* f : {&previous, &frame})
  {
    for (const RetainedDraw& d : f->draws)
    {
      if (!without_box(d))
        continue;
      const auto [it, added] = all_copied.emplace(d.stable_id, copied(d));
      it->second = it->second && copied(d);
    }
  }
  std::array<CopiedCentres, 2> centres;
  for (size_t k = 0; k < 2; ++k)
  {
    const Frame& f = k == 0 ? previous : frame;
    centres[k].resize(f.draws.size());
    for (size_t i = 0; i < f.draws.size(); ++i)
    {
      const RetainedDraw& d = f.draws[i];
      if (!without_box(d) || !all_copied[d.stable_id])
        continue;
      std::array<double, 3> sum{};
      for (u32 v = 0; v < d.vertex_count; ++v)
      {
        float p[3];
        std::memcpy(p,
                    d.rewritten_vertices.data() + static_cast<size_t>(v) * d.vertex_stride +
                        d.position_offset,
                    sizeof(p));
        for (size_t r = 0; r < 3; ++r)
          sum[r] += p[r];
      }
      std::array<float, 3> centre;
      for (size_t r = 0; r < 3; ++r)
        centre[r] = static_cast<float>(sum[r] / d.vertex_count);
      centres[k][i] = centre;
    }
  }
  return centres;
}

bool MatchWithPrevious(Frame& frame, Frame& previous, const MatchOptions& options)
{
  const float upm = options.upm;
  // A draw moving more than 3 m in one frame near the camera is a cut.
  const TranslationGate gate{3.0f * std::max(upm, 0.0001f), 0.25f};

  // The camera's motion, and the previous frame seen from the current camera.
  std::vector<Affine> motions, rotations;
  bool cut = false;
  const std::vector<const Affine*> previous_motion =
      FindCameraMotion(frame, previous, options, &motions, &rotations, &cut);
  // Diagnostics: each draw before the rules below decide its blend.
  for (RetainedDraw& d : frame.draws)
  {
    d.note = !d.interpolable                                   ? Note::NotInterpolable :
             d.scope.kind == InterpolationScopes::Kind::Anchor ? Note::Anchor :
             cut                                               ? Note::Cut :
                                                                 Note::NoPartner;
  }
  if (cut)
  {
    // Shown as it is: blending across a cut draws the scene between two shots.
    frame.cut = true;
    frame.cameras.clear();
    for (RetainedDraw& d : frame.draws)
      d.camera = -1;
    return false;
  }
  std::vector<Affine> previous_transforms, previous_predictions;
  RebasePrevious(previous, previous_motion, &previous_transforms, &previous_predictions);
  for (size_t i = 0; i < previous.draws.size(); ++i)
  {
    const RetainedDraw& d = previous.draws[i];
    if (d.interpolable && d.rows_mask == 0 && !IsViewSpaceMesh(d) && d.stable_id != 0)
      frame.earlier.push_back({EarlierKey(d), previous_transforms[i]});
  }
  std::ranges::sort(frame.earlier, {}, &EarlierDraw::key);
  // What the pairing compares (a view-space mesh: the centre of its vertices).
  std::vector<Affine> previous_match(previous.draws.size());
  for (size_t i = 0; i < previous.draws.size(); ++i)
  {
    const RetainedDraw& d = previous.draws[i];
    previous_match[i] =
        d.cpu_vertices.empty() ? previous_transforms[i] :
        previous_motion[i]     ? MultiplyAffine(*previous_motion[i], d.match_transform) :
                                 d.match_transform;
  }

  // The game objects (InterpolationScopes) that drew in both frames: their draws are named, paired
  // only among their own object's draws (SA2B VR's draw scopes). Not an object new in one of them
  // (a task the game creates for one frame): its draws are paired by their looks, as without.
  std::unordered_set<u64> named_scopes;
  {
    std::unordered_set<u64> previous_scopes;
    for (const RetainedDraw& d : previous.draws)
    {
      if (const u64 key = ScopeKey(d); key != 0 && d.interpolable)
        previous_scopes.insert(key);
    }
    for (const RetainedDraw& d : frame.draws)
    {
      if (const u64 key = ScopeKey(d); key != 0 && d.interpolable && previous_scopes.contains(key))
        named_scopes.insert(key);
    }
  }
  // The step of a game object's point (InterpolationScopes, world space) between the frames, in
  // this frame's view space through the game's view (the interpolation camera: frame.engine_view,
  // which the caller checks). Not past 1.6 m a 1/60 s (SA2B VR: 64 units), for a frame of up to
  // two: a teleport.
  const auto point_step =
      [&frame, upm](const std::array<float, 3>& before,
                    const std::array<float, 3>& now) -> std::optional<std::array<float, 3>> {
    const Affine& view = frame.engine_view->view;
    std::array<float, 3> step{};
    float length2 = 0.0f;
    for (size_t r = 0; r < 3; ++r)
    {
      for (size_t k = 0; k < 3; ++k)
        step[r] += view[r * 4 + k] * (now[k] - before[k]);
      length2 += step[r] * step[r];
    }
    if (!(std::sqrt(length2) <= 2.0f * 1.6f * std::max(upm, 0.0001f)))
      return std::nullopt;
    return step;
  };
  // The player characters (InterpolationScopes: the patch marks a player's own task with its
  // position, and the tasks that descend from it with it as owner), with their step.
  struct Character
  {
    u32 id = 0;
    std::array<float, 3> step{};
  };
  std::vector<Character> characters;
  if (frame.engine_view)
  {
    for (const InterpolationScopes::Point& point : frame.points)
    {
      if (point.scope.kind != InterpolationScopes::Kind::Player ||
          std::ranges::any_of(characters,
                              [&](const Character& c) { return c.id == point.scope.id; }))
      {
        continue;
      }
      const auto before = std::ranges::find_if(previous.points, [&](const auto& p) {
        return p.scope.kind == InterpolationScopes::Kind::Player && p.scope.id == point.scope.id;
      });
      if (before == previous.points.end())
        continue;
      if (const auto step = point_step(before->position, point.position))
        characters.push_back({point.scope.id, *step});
    }
  }
  frame.characters = static_cast<u32>(characters.size());
  // The character a draw is a part of: drawn by its task or one that descends from it.
  const auto character_of = [&characters](const RetainedDraw& d) -> const Character* {
    if (d.scope.owner == 0)
      return nullptr;
    const auto it =
        std::ranges::find_if(characters, [&](const Character& c) { return c.id == d.scope.owner; });
    return it != characters.end() ? &*it : nullptr;
  };
  for (const RetainedDraw& d : frame.draws)
    frame.character_parts += d.interpolable && character_of(d) ? 1 : 0;

  const auto make_entries = [&named_scopes](const Frame& f, const std::vector<Affine>* transforms,
                                            const std::vector<Affine>* predictions,
                                            const CopiedCentres& centres) {
    std::vector<MatchEntry> entries(f.draws.size());
    for (size_t i = 0; i < f.draws.size(); ++i)
    {
      const RetainedDraw& d = f.draws[i];
      MatchEntry& e = entries[i];
      // Effects drawn around a point of their own: placed by it, never paired.
      if (!d.interpolable || d.scope.kind == InterpolationScopes::Kind::Anchor)
        continue;
      e.combined = d.combined_id;
      e.geometry = d.geometry_id;
      e.stable = d.stable_id;
      // A mesh the game transforms itself is blended vertex by vertex, with a partner that has as
      // many vertices: not paired by its family across sizes (Skies of Arcadia draws Vyse's legs
      // in pieces of one material; a piece took the partner of another piece of its leg, and
      // neither was blended).
      e.family = d.cpu_vertices.empty() ? d.family_id : 0;
      // Meshes the game transforms itself only: their textures may be animated, and their vertex
      // count and topology say more than a matrix draw's.
      e.shape = IsViewSpaceMesh(d) ? d.shape_id : 0;
      e.mesh = d.mesh_id;
      e.form = d.form_id;
      e.place_shape = d.shape_id;
      if (const u64 scope = ScopeKey(d); scope != 0 && named_scopes.contains(scope))
      {
        // Within its object every identity holds, and its shape whatever its textures (a piece
        // of Crazy Gadget's Artificial Chaos cycles its water through 13), matrix draws too: the
        // object rules out the look-alikes everywhere else.
        e.named = true;
        const auto in_scope = [scope](u64 key) { return key != 0 ? MixKeys(scope, key) : 0; };
        e.combined = in_scope(e.combined);
        e.geometry = in_scope(e.geometry);
        e.stable = in_scope(e.stable);
        e.family = in_scope(e.family);
        e.shape = in_scope(d.shape_id);
        e.mesh = in_scope(e.mesh);
        e.form = in_scope(e.form);
        e.place_shape = in_scope(e.place_shape);
      }
      // A pass into a texture told apart by its copy: its draws pair only within it (a cube map's
      // faces show the same buildings).
      if (d.pass != 0)
      {
        const auto in_pass = [&d](u64 key) { return key != 0 ? MixKeys(key, d.pass) : 0; };
        e.combined = in_pass(e.combined);
        e.geometry = in_pass(e.geometry);
        e.stable = in_pass(e.stable);
        e.family = in_pass(e.family);
        e.shape = in_pass(e.shape);
        e.mesh = in_pass(e.mesh);
        e.form = in_pass(e.form);
        e.place_shape = in_pass(e.place_shape);
      }
      e.indexed = d.rows_mask != 0;
      e.rows_mask = d.rows_mask;
      e.rows = f.vs_blocks[d.vs_block].transformmatrices.data();
      // A one-matrix draw turned about its mesh's centre is where that centre is (its matrix's
      // origin swings around it); a rewritten mesh too large for a box, where its copied vertices
      // are (FindCopiedCentres).
      const std::array<float, 3> point = centres[i] ? *centres[i] : d.pivot;
      e.transform = AtPivot(transforms ? (*transforms)[i] : d.match_transform, point);
      e.predicted = AtPivot(predictions ? (*predictions)[i] : d.predicted, point);
      e.has_prediction = d.has_prediction;
    }
    return entries;
  };
  const std::array<CopiedCentres, 2> copied_centres = FindCopiedCentres(previous, frame);
  std::vector<MatchEntry> previous_entries =
      make_entries(previous, &previous_match, &previous_predictions, copied_centres[0]);
  std::vector<MatchEntry> current_entries =
      make_entries(frame, nullptr, nullptr, copied_centres[1]);
  // Locked to the camera past the gate: a one-matrix draw where a draw of its mesh was in view
  // space, while the camera's motion took that one further than the gate. Mario Power Tennis's
  // versus screen draws the two players in front of the camera, which flies 42 units a frame over
  // the court behind them: their heads, on matrices of their own, found no partner, or one of the
  // other player's. Paired before the others, the nearest within the close reach in view space,
  // and blended there (in_view). Only previous draws the camera's motion moved past the gate are
  // looked at: none in most frames.
  // By its mesh first, then by its material (stable) between draws whose vertices are new in each
  // frame (a mesh the game deforms or writes again every frame): Mario Kart Wii's kart, which the
  // chase camera holds within a unit in view space while a cannon throws both 480 units a frame
  // (4.8 m at the cockpit patch's 100 units per meter: past the 3 m gate). Its pieces pair by
  // their material only, and found no partner through the whole flight: in each in-between
  // picture they stood where the frame had them in the world, the kart ahead of its driver, who
  // was locked to the camera.
  std::vector<s32> in_view(frame.draws.size(), -1);
  {
    const TranslationGate tight{gate.base / 6.0f, gate.relative / 6.0f};
    const auto at_point = [](const Affine& m, const RetainedDraw& d,
                             const std::optional<std::array<float, 3>>& centre) {
      const Affine at = AtPivot(m, centre ? *centre : d.pivot);
      return std::array<float, 3>{at[3], at[7], at[11]};
    };
    const auto distance2 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
      return (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) +
             (a[2] - b[2]) * (a[2] - b[2]);
    };
    std::vector<u32> moved;
    for (u32 p = 0; p < previous.draws.size(); ++p)
    {
      const RetainedDraw& d = previous.draws[p];
      if (previous_entries[p].indexed || !previous_motion[p] || IsViewSpaceMesh(d))
        continue;
      const std::optional<std::array<float, 3>>& centre = copied_centres[0][p];
      if (!gate.Allows(at_point(d.transform, d, centre),
                       at_point(previous_transforms[p], d, centre)))
      {
        moved.push_back(p);
      }
    }
    std::vector<bool> taken(previous.draws.size(), false);
    // One round: the moved draws by their previous_key (0: not in this round), paired with the
    // current draws of the same current_key closer in view space than world_reach2 (squared).
    const auto pair_in_view = [&](const auto& previous_key, const auto& current_key,
                                  const auto& world_reach2) {
      std::vector<std::pair<u64, u32>> moved_away;
      for (const u32 p : moved)
      {
        const u64 key = taken[p] ? 0 : previous_key(p);
        if (key != 0)
          moved_away.emplace_back(key, p);
      }
      if (moved_away.empty())
        return;
      std::ranges::sort(moved_away);
      // Scenery the camera swept past (a field of grass clumps alike) is no part riding with the
      // camera: a mesh with more than a few such draws is left to the pairing below, which also
      // keeps this from comparing every look-alike with every other.
      constexpr size_t MAX_LOOK_ALIKES = 8;
      {
        size_t kept = 0;
        for (size_t start = 0; start < moved_away.size();)
        {
          size_t end = start + 1;
          while (end < moved_away.size() && moved_away[end].first == moved_away[start].first)
            ++end;
          if (end - start <= MAX_LOOK_ALIKES)
          {
            for (size_t k = start; k < end; ++k)
              moved_away[kept++] = moved_away[k];
          }
          start = end;
        }
        moved_away.resize(kept);
      }
      for (u32 i = 0; i < frame.draws.size(); ++i)
      {
        const RetainedDraw& d = frame.draws[i];
        const u64 key = in_view[i] >= 0 ? 0 : current_key(i);
        if (key == 0 || d.camera < 0 || IsViewSpaceMesh(d))
          continue;
        const std::array<float, 3> now = at_point(d.transform, d, copied_centres[1][i]);
        const float reach2 = world_reach2(i, key);
        s32 best = -1;
        double best_distance = std::numeric_limits<double>::infinity();
        for (auto it = std::ranges::lower_bound(moved_away, std::pair<u64, u32>{key, 0});
             it != moved_away.end() && it->first == key; ++it)
        {
          const u32 p = it->second;
          const RetainedDraw& before = previous.draws[p];
          const std::optional<std::array<float, 3>>& centre = copied_centres[0][p];
          const std::array<float, 3> was = at_point(before.transform, before, centre);
          if (taken[p] || !tight.Allows(was, now) || !(distance2(was, now) < reach2) ||
              gate.Allows(at_point(previous_transforms[p], before, centre), now))
          {
            continue;
          }
          const double distance = AffineDistanceSquared(before.transform, d.transform);
          if (distance < best_distance)
          {
            best_distance = distance;
            best = static_cast<s32>(p);
          }
        }
        if (best < 0)
          continue;
        in_view[i] = best;
        taken[best] = true;
        // Out of the pairing below.
        for (MatchEntry* e : {&current_entries[i], &previous_entries[best]})
        {
          e->combined = e->geometry = e->stable = e->family = 0;
          e->shape = e->mesh = e->form = e->place_shape = 0;
        }
      }
    };
    if (!moved.empty())
    {
      // The previous draws by material, before the first round takes its pairs out.
      std::vector<std::pair<u64, u32>> by_material;
      for (u32 p = 0; p < previous_entries.size(); ++p)
      {
        if (!previous_entries[p].indexed && previous_entries[p].stable != 0)
          by_material.emplace_back(previous_entries[p].stable, p);
      }
      std::ranges::sort(by_material);
      const auto mesh_key = [](const MatchEntry& e) -> u64 {
        return e.indexed ? 0 : e.geometry != 0 ? e.geometry : e.combined;
      };
      pair_in_view([&](u32 p) { return mesh_key(previous_entries[p]); },
                   [&](u32 i) { return mesh_key(current_entries[i]); },
                   [](u32, u64) { return std::numeric_limits<float>::infinity(); });
      // By material: only a draw whose vertices the other frame does not draw (a still object
      // keeps its vertices), and closer to where it was in view space than to any look-alike
      // where the pairing below expects the previous frame's draws. The cannon's billboards, a
      // row of them about 450 units apart drawn again each frame, while the camera flew 495
      // units a frame: each one was in view space 45 units from where the next one had been, and
      // stuck to the camera in between, where it stood still in the world. The kart's front
      // wheel, as it was thrown: its rear wheel's expected place 289 units away, inside the
      // gate, where it was in view space under a unit.
      std::unordered_set<u64> previous_geometry, current_geometry;
      for (const RetainedDraw& d : previous.draws)
        previous_geometry.insert(d.geometry_id);
      for (const RetainedDraw& d : frame.draws)
        current_geometry.insert(d.geometry_id);
      const auto material_key = [](const MatchEntry& e, const RetainedDraw& d,
                                   const std::unordered_set<u64>& other_frame) -> u64 {
        return e.indexed || d.geometry_id == 0 || other_frame.contains(d.geometry_id) ? 0 :
                                                                                        e.stable;
      };
      pair_in_view(
          [&](u32 p) {
            return material_key(previous_entries[p], previous.draws[p], current_geometry);
          },
          [&](u32 i) {
            return material_key(current_entries[i], frame.draws[i], previous_geometry);
          },
          [&](u32 i, u64 key) {
            const Affine& at = current_entries[i].transform;
            const std::array<float, 3> now{at[3], at[7], at[11]};
            float nearest2 = std::numeric_limits<float>::infinity();
            for (auto it = std::ranges::lower_bound(by_material, std::pair<u64, u32>{key, 0});
                 it != by_material.end() && it->first == key; ++it)
            {
              const MatchEntry& e = previous_entries[it->second];
              const Affine& from = e.has_prediction ? e.predicted : e.transform;
              const std::array<float, 3> expected{from[3], from[7], from[11]};
              if (gate.Allows(expected, now))
                nearest2 = std::min(nearest2, distance2(expected, now));
            }
            return nearest2;
          });
    }
  }
  std::vector<s32> match = MatchFrames(previous_entries, current_entries, gate);
  for (size_t i = 0; i < match.size(); ++i)
  {
    if (in_view[i] >= 0)
      match[i] = in_view[i];
  }
  for (size_t i = 0; i < current_entries.size(); ++i)
  {
    frame.named += current_entries[i].named ? 1 : 0;
    frame.named_paired += current_entries[i].named && match[i] >= 0 ? 1 : 0;
    if (match[i] >= 0)
    {
      RetainedDraw& d = frame.draws[i];
      const RetainedDraw& partner = previous.draws[match[i]];
      d.partner = match[i];
      d.partner_draw_index = partner.draw_index;
      d.paired_by = PairedByOf(d, partner);
      frame.state_changes += d.mesh_id != 0 && d.mesh_id == partner.mesh_id &&
                                     d.stable_id != partner.stable_id &&
                                     d.family_id != partner.family_id ?
                                 1 :
                                 0;
    }
  }

  // The meshes made of sprites facing the camera: particles (RetainedDraw::sprites).
  for (RetainedDraw& d : frame.draws)
  {
    d.sprites =
        d.interpolable && IsViewSpaceMesh(d) && HasPositions(d) &&
        IsSpriteMesh(d.cpu_vertices.data() + d.position_offset, d.vertex_count, d.vertex_stride);
    frame.sprite_meshes += d.sprites ? 1 : 0;
  }

  // Meshes the game builds itself whose vertex count keeps changing (particle systems): a family
  // left with a mesh without a partner in both frames, in at least 8 of the last 30 frames. Blended
  // vertex by vertex only in the frames where the count holds, they would jump in the others: for a
  // while they keep their frame's vertices. Not at the first change: Skies of Arcadia draws Vyse's
  // legs in pieces of one material and cuts a leg anew every 10 to 30 frames, which left both legs
  // unblended all the time.
  constexpr u64 UNSTABLE_FRAMES = 60;
  constexpr u64 CHANGE_WINDOW = 30;
  constexpr size_t UNSTABLE_CHANGES = 8;
  {
    std::vector<u64> unmatched_families;
    for (size_t i = 0; i < frame.draws.size(); ++i)
    {
      const RetainedDraw& d = frame.draws[i];
      if (match[i] < 0 && d.interpolable && IsViewSpaceMesh(d))
        unmatched_families.push_back(d.family_id);
    }
    if (!unmatched_families.empty())
    {
      std::vector<bool> previous_matched(previous.draws.size(), false);
      for (const s32 m : match)
      {
        if (m >= 0)
          previous_matched[m] = true;
      }
      for (size_t i = 0; i < previous.draws.size(); ++i)
      {
        const RetainedDraw& d = previous.draws[i];
        if (!previous_matched[i] && d.interpolable && IsViewSpaceMesh(d) &&
            std::ranges::find(unmatched_families, d.family_id) != unmatched_families.end())
        {
          std::vector<u64>& changes = s_state.family_changes[d.family_id];
          if (changes.empty() || changes.back() != frame.sequence)
            changes.push_back(frame.sequence);
          std::erase_if(changes, [&frame](u64 sequence) {
            return frame.sequence - sequence >= CHANGE_WINDOW;
          });
          if (changes.size() >= UNSTABLE_CHANGES)
            s_state.unstable_families[d.family_id] = frame.sequence;
        }
      }
    }
    std::erase_if(s_state.unstable_families, [&frame](const auto& entry) {
      return frame.sequence - entry.second >= UNSTABLE_FRAMES;
    });
    std::erase_if(s_state.family_changes, [&frame](const auto& entry) {
      return entry.second.empty() || frame.sequence - entry.second.back() >= CHANGE_WINDOW;
    });
  }

  u32 matched = 0, blended = 0;
  MatrixMotions motions_of_matrices;
  // Palette blocks with their slots moved (RemapPaletteSlots), after the previous frame's blocks in
  // Frame::previous_vs_blocks.
  std::vector<VSBlock> remapped_blocks;
  const u32 remapped_base = static_cast<u32>(previous.vs_blocks.size());
  // The draws their own pair placed (blended, or still in the world).
  std::vector<bool> placed(frame.draws.size(), false);
  // The draws still in the world with the same vertices: ordinary geometry, even near the camera
  // with their matrix's origin far away (not a near-camera proxy).
  std::vector<bool> in_world(frame.draws.size(), false);
  // The draws their own pair left where they were in the world.
  std::vector<bool> still(frame.draws.size(), false);
  // Earlier draws compared to find those shown every other frame, at most.
  u32 earlier_tests_left = 1u << 16;
  for (size_t i = 0; i < frame.draws.size(); ++i)
  {
    if (match[i] < 0)
      continue;
    ++matched;
    RetainedDraw& draw = frame.draws[i];
    const RetainedDraw& partner = previous.draws[match[i]];
    draw.partner_vs_block = static_cast<s32>(partner.vs_block);
    // In the current camera's view space.
    const Affine& partner_transform = previous_transforms[match[i]];
    const VSBlock& block = frame.vs_blocks[draw.vs_block];
    const VSBlock& partner_block = previous.vs_blocks[partner.vs_block];
    // A mesh the game moved itself: blended vertex by vertex, or drawn as in the frame where the
    // camera puts it (its matrix is the same identity in both frames).
    if (IsViewSpaceMesh(draw))
    {
      // Particles keep the game's frame. Their vertices are not the same particles from one frame
      // to the next, even when their count holds (a slot goes to another particle), and nothing
      // tells which is which: Sonic Adventure 2's spores and explosions were blended by index in
      // one frame, matched by place in the next and followed a character in the third, each
      // putting them elsewhere in between. (Matching each sprite with the nearest one of the
      // previous frame was an option until 2026-11-29: it flickered or stretched them where the
      // match was wrong.)
      if (draw.sprites)
      {
        draw.note = Note::Sprites;
        continue;
      }
      if (draw.lines_or_points)
      {
        draw.note = Note::LineParticles;
        continue;
      }
      if (!options.vertex_blends || draw.cpu_vertices.empty())
      {
        draw.note = Note::NoVertices;
      }
      else if (s_state.unstable_families.contains(draw.family_id))
      {
        draw.note = Note::UnstableFamily;
      }
      else if (PrepareVertexBlend(frame, draw, partner, previous_motion[match[i]], upm))
      {
        ++blended;
        placed[i] = true;
      }
      continue;
    }
    if (draw.rows_mask == 0 && in_view[i] >= 0)
    {
      // Paired in view space (above): locked to the camera, blended there without the camera's
      // motion; its pieces the game moved by their vertices from where they were in view space.
      PrepareOwnMotions(frame, draw, partner, partner.transform, gate);
      draw.camera = -1;
      draw.camera_locked = true;
      ++blended;
      placed[i] = true;
      ++frame.camera_locked;
      draw.note = Note::CameraLocked;
      const std::optional<Affine> undo =
          previous_motion[match[i]] ? InvertAffine(*previous_motion[match[i]]) : std::nullopt;
      if (!undo || Unmoved(partner.transform.data(), draw.transform.data()) ||
          !PrepareAffinePair(partner.transform, draw.transform, gate, true, &draw.position_pair,
                             PairPivot(partner.transform, draw.transform, draw.pivot)))
      {
        continue;
      }
      // The partner's normal rows were taken into this frame's view space with its matrix: back.
      std::array<float4, 3> partner_rows = {partner_block.posnormalmatrix[3],
                                            partner_block.posnormalmatrix[4],
                                            partner_block.posnormalmatrix[5]};
      TransformNormalRows(NormalTransform(*undo), partner_rows.data());
      Affine normal{}, partner_normal{};
      for (size_t r = 0; r < 3; ++r)
      {
        for (size_t c = 0; c < 3; ++c)
        {
          normal[r * 4 + c] = block.posnormalmatrix[3 + r][c];
          partner_normal[r * 4 + c] = partner_rows[r][c];
        }
      }
      draw.normal_blend = PrepareAffinePair(partner_normal, normal, gate, false, &draw.normal_pair);
      draw.blend = Blend::Rigid;
      draw.note = Note::CameraLockedBlend;
      continue;
    }
    if (draw.rows_mask == 0)
    {
      // A partner the game built in view space predicts its centre, not a matrix.
      const bool partner_predicted = partner.has_prediction && !IsViewSpaceMesh(partner);
      // Its pieces the game moved by their vertices: on top of what its matrix does below.
      PrepareOwnMotions(frame, draw, partner, partner_transform, gate);
      // The rules below follow the pair's pivot (a wheel spinning far from its matrix's origin:
      // its mesh's centre), the same point in both frames.
      const std::array<float, 3> pivot = PairPivot(partner_transform, draw.transform, draw.pivot);
      const Affine partner_at = AtPivot(partner_transform, pivot);
      const Affine current_at = AtPivot(draw.transform, pivot);
      // A looping animation back at its start: drawn as in the frame, and no prediction from it.
      if (partner_predicted && draw.geometry_id != 0 && draw.geometry_id == partner.geometry_id &&
          IsAnimationWrap(partner_at, AtPivot(previous_predictions[match[i]], pivot), current_at))
      {
        ++frame.wrap_cuts;
        draw.note = Note::Wrap;
        continue;
      }
      // Still in the world: the camera's motion alone (the eye rows).
      if (draw.camera >= 0 && Unmoved(partner_transform.data(), draw.transform.data()))
      {
        draw.predicted = draw.transform;
        draw.has_prediction = true;
        ++blended;
        placed[i] = true;
        still[i] = true;
        in_world[i] = draw.geometry_id != 0 && draw.geometry_id == partner.geometry_id;
        motions_of_matrices.Add(draw.transform, partner_transform);
        draw.note = Note::Still;
        BlendRewrittenMesh(frame, previous, draw, partner, options.vertex_blends, upm);
        continue;
      }
      // Locked to the camera: the same matrix in both frames' view space while the camera moved (a
      // sun or a lens flare the game places in front of the camera each frame, a HUD drawn in
      // perspective). Drawn in view space, without the camera's motion; the pieces the game moved
      // by their vertices from where they were in view space. Moved with the camera and back, it
      // lands where it was only up to rounding: Sonic Adventure DX's sun lies on the near plane
      // (4e-5 inside it in depth), and a camera running 1.2 units a frame clipped it in the
      // replays.
      if (draw.camera >= 0 && Unmoved(partner.transform.data(), draw.transform.data()))
      {
        frame.rewritten -= static_cast<u32>(draw.own_motions.size());
        draw.own_motions.clear();
        PrepareOwnMotions(frame, draw, partner, partner.transform, gate);
        draw.camera = -1;
        draw.camera_locked = true;
        ++blended;
        placed[i] = true;
        draw.note = Note::CameraLocked;
        ++frame.camera_locked;
        continue;
      }
      // Turned onto itself: the matrix turned the mesh by one of its symmetries, the same picture
      // (Wario World's glowing panels, a square and its flames a quarter turn every other frame).
      // Blended, it spun through the in-between frames. Still in the world.
      if (draw.camera >= 0 && !draw.model_positions.empty() &&
          draw.model_positions == partner.model_positions &&
          TurnedOntoItself(draw.model_positions, partner_transform, draw.transform))
      {
        draw.predicted = draw.transform;
        draw.has_prediction = true;
        ++blended;
        placed[i] = true;
        still[i] = true;
        in_world[i] = draw.geometry_id != 0 && draw.geometry_id == partner.geometry_id;
        draw.note = Note::TurnedOntoItself;
        ++frame.turned_onto_itself;
        continue;
      }
      // A draw still in the world a frame ago does not jump half a meter: this is another piece
      // that looks the same (a barrier that came into view paired with one that left it: Sonic
      // Adventure 2's Radical Highway). One that slid steadily does not jump far off its course:
      // the game sent it back to its start, or gave its slot to another one (Mad Space's scan
      // lines). A partner without a step of its own (it had just appeared: brought in by the
      // culling as the camera turned) counts as still (SA2B VR: Weapons Bed's ring shadows paired
      // 180 units apart). Drawn as in the frame. Off course, without a prediction for the next
      // one; from a partner that had just appeared, with this step as its prediction: a fast draw
      // that just came into view blends from the next frame (without it, it had no step again
      // then, and was refused every frame).
      // A partner locked to the camera was on its course where it was in view space: Rogue
      // Leader's cloud tunnel, drawn around the camera 9 to 74 units away with the camera's
      // rotation, is locked while the camera flies straight and turns as the camera does. Taken
      // for still in the world, it jumped off course by the camera's step (3.8 units), and was
      // drawn as in the frame with the camera's in-between motion: 3 units off at a quarter of the
      // way, its clouds 59 levels off both frames.
      const Affine partner_course = AtPivot(partner.camera_locked ? partner.transform :
                                            partner_predicted     ? previous_predictions[match[i]] :
                                                                    partner_transform,
                                            pivot);
      // A partner without a step of its own was still in the world, or it rode with the camera,
      // where it was in view space: Need for Speed Carbon's car, which the camera follows at 100
      // mph (2 units a frame, half a meter is 1.5), after a frame that was not paired (the one
      // before it overflowed the retained buffers). Taken for still in the world, it jumped off
      // course by the camera's step and was drawn as if it stood in the world: a quarter of the
      // way, the camera three quarters of a step behind, it was drawn a step ahead.
      const Affine view_course = AtPivot(partner.transform, pivot);
      // A character's part paired within its object (InterpolationScopes): its own part in both
      // frames, not refused (a fast swing; the spin-dash ball charging in place, back where it was
      // two frames ago).
      const bool part = current_entries[i].named && character_of(draw) != nullptr;
      const bool jumped = draw.camera >= 0 &&
                          JumpedOffCourse(partner_at, partner_course, current_at, upm) &&
                          (partner_predicted || partner.camera_locked ||
                           JumpedOffCourse(view_course, view_course, current_at, upm));
      // Nor does a draw that did not turn swing its mesh about the point it stays at (Sonic
      // Adventure 2's Meteor Herd: its arena's wall is four quarters of one mesh, a quarter turn
      // apart about the arena's centre, each lit by the lights near it; with the camera moving, a
      // quarter whose lighting changed paired with its neighbour that had that lighting, and swung
      // across the arena, a hole in the wall where it had been). The pivot, its origin, did not
      // move.
      std::array<float, 3> centre{};
      for (size_t k = 0; k < 3; ++k)
        centre[k] = 0.5f * (draw.model_low[k] + draw.model_high[k]) - pivot[k];
      const bool swung = !jumped && draw.camera >= 0 && draw.model_box &&
                         SwungOffCourse(partner_at, partner_course, current_at, centre, upm) &&
                         (partner_predicted || partner.camera_locked ||
                          SwungOffCourse(view_course, view_course, current_at, centre, upm));
      const bool off_course = jumped || swung;
      frame.character_pairs += off_course && part ? 1 : 0;
      if (off_course && !part)
      {
        if (!partner_predicted)
        {
          draw.predicted = ExtrapolateAffine(partner_transform, draw.transform);
          draw.has_prediction = true;
        }
        ++frame.jumps;
        draw.note = Note::Jump;
        continue;
      }
      // Back where a draw that looks the same was two frames ago: the game draws it every other
      // frame, and its partner is another one (Security Hall's lasers, half of them a frame: the
      // blend swept each across the room). Drawn as in the frame, as the game shows it. Not a draw
      // that continues the step its partner was blended along: Double Dash's rear tyres are where
      // the front ones were two frames ago whenever the kart moves half its wheelbase a frame
      // (about 55 units), and they stepped at the game's rate while the kart accelerated through
      // that speed. A step its partner was refused for is no course: Security Hall's beams stand
      // evenly spaced in rows, and a beam paired with one of the other half can land where that
      // pair's jump points.
      const bool continues = partner.blend == Blend::Rigid &&
                             ContinuesCourse(partner_at, partner_course, current_at, upm);
      if (draw.camera >= 0 && !part && !continues &&
          ShownEveryOtherFrame(previous, draw, partner_at, pivot, previous_motion[match[i]], upm,
                               earlier_tests_left))
      {
        ++frame.every_other_frame;
        draw.note = Note::EveryOtherFrame;
        continue;
      }
      if (!PrepareAffinePair(partner_transform, draw.transform, gate, true, &draw.position_pair,
                             pivot))
      {
        draw.note = Note::TooFar;
        continue;
      }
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
      draw.note = Note::Rigid;
      frame.left_splits += draw.position_pair.left ? 1 : 0;
      frame.pivots += pivot != std::array<float, 3>{} ? 1 : 0;
      draw.predicted = ExtrapolateAffine(partner_transform, draw.transform);
      draw.has_prediction = true;
      ++blended;
      placed[i] = true;
      motions_of_matrices.Add(draw.transform, partner_transform);
      continue;
    }

    // A palette: every matrix its vertices use must blend, or the mesh would tear. Its slots'
    // previous matrices: the partner's, or moved to the slots they went to.
    VSBlock remapped;
    const bool slots_moved = RemapPaletteSlots(partner_block, block, draw.rows_mask, &remapped);
    const VSBlock& previous_rows = slots_moved ? remapped : partner_block;
    bool rows_ok = true;
    for (u64 mask = draw.rows_mask; mask != 0 && rows_ok; mask &= mask - 1)
    {
      const u32 row = static_cast<u32>(std::countr_zero(mask));
      if (row + 3 > 64)
      {
        rows_ok = false;
        break;
      }
      rows_ok = CanLerpMatrixRows(std::span(previous_rows.transformmatrices).subspan(row, 3),
                                  std::span(block.transformmatrices).subspan(row, 3), gate);
    }
    if (!rows_ok)
    {
      // Locked to the camera: its matrices where they were in view space while the camera moved
      // further than the gate (Mario Power Tennis's versus screen draws the two players in front of
      // the camera, which flies 42 units a frame over the court behind them). Refused, they were
      // drawn as in the frame with the camera's in-between motion, the players a camera step off
      // and out of the picture. Blended in view space, without the camera's motion.
      const Affine* const motion = previous_motion[match[i]];
      const std::optional<Affine> undo =
          draw.camera >= 0 && motion ? InvertAffine(*motion) : std::nullopt;
      if (!undo)
      {
        draw.note = Note::PaletteTooFar;
        continue;
      }
      VSBlock rows_in_view = previous_rows;
      const Affine undo_normal = NormalTransform(*undo);
      u64 rows_done = 0;
      u32 normals_done = 0;
      bool locked = true, rows_unmoved = true;
      for (u64 mask = draw.rows_mask; mask != 0 && locked; mask &= mask - 1)
      {
        const u32 row = static_cast<u32>(std::countr_zero(mask));
        if (row + 3 > 64)
        {
          locked = false;
          break;
        }
        if ((rows_done & (u64{7} << row)) == 0)
        {
          rows_done |= u64{7} << row;
          AffineToRows(MultiplyAffine(*undo, RowsToAffine(&rows_in_view.transformmatrices[row])),
                       &rows_in_view.transformmatrices[row]);
        }
        const u32 normal_row = NormalRow(row);
        if (normal_row + 3 <= 32 && (normals_done & (7u << normal_row)) == 0)
        {
          normals_done |= 7u << normal_row;
          TransformNormalRows(undo_normal, &rows_in_view.normalmatrices[normal_row]);
        }
        locked = CanLerpMatrixRows(std::span(rows_in_view.transformmatrices).subspan(row, 3),
                                   std::span(block.transformmatrices).subspan(row, 3), gate);
        rows_unmoved =
            rows_unmoved && Unmoved(RowsToAffine(&rows_in_view.transformmatrices[row]).data(),
                                    RowsToAffine(&block.transformmatrices[row]).data());
      }
      if (!locked)
      {
        draw.note = Note::PaletteTooFar;
        continue;
      }
      draw.camera = -1;
      draw.camera_locked = true;
      ++frame.camera_locked;
      ++blended;
      placed[i] = true;
      draw.note = Note::PaletteCameraLocked;
      if (rows_unmoved)
        continue;
      draw.blend = Blend::Palette;
      draw.previous_vs_block = remapped_base + static_cast<u32>(remapped_blocks.size());
      remapped_blocks.push_back(rows_in_view);
      continue;
    }
    bool unmoved = draw.camera >= 0;
    for (u64 mask = draw.rows_mask; mask != 0; mask &= mask - 1)
    {
      const u32 row = static_cast<u32>(std::countr_zero(mask));
      const Affine previous_matrix = RowsToAffine(&previous_rows.transformmatrices[row]);
      const Affine current_matrix = RowsToAffine(&block.transformmatrices[row]);
      motions_of_matrices.Add(current_matrix, previous_matrix);
      unmoved = unmoved && Unmoved(previous_matrix.data(), current_matrix.data());
    }
    ++blended;
    placed[i] = true;
    if (unmoved)
    {
      draw.note = Note::PaletteStill;
      continue;
    }
    draw.blend = Blend::Palette;
    draw.note = Note::Palette;
    if (slots_moved)
    {
      draw.previous_vs_block = remapped_base + static_cast<u32>(remapped_blocks.size());
      remapped_blocks.push_back(remapped);
    }
    else
    {
      draw.previous_vs_block = partner.vs_block;
    }
  }

  // The parts of a node: one matrix, one motion. A draw its own pair did not place, or placed
  // further than another draw with the same matrix, moves as that draw does.
  for (size_t i = 0; i < frame.draws.size(); ++i)
  {
    RetainedDraw& draw = frame.draws[i];
    if (!draw.interpolable || IsViewSpaceMesh(draw))
      continue;
    if (draw.rows_mask == 0)
    {
      const std::pair<Affine, double>* motion = motions_of_matrices.Find(draw.transform);
      if (!motion)
        continue;
      if (placed[i])
      {
        const Affine& own = previous_transforms[match[i]];
        if (AffineDistanceSquared(own, draw.transform) <= motion->second ||
            AffineDistanceSquared(own, motion->first) <= 1.0e-10)
        {
          continue;
        }
      }
      const Affine previous_matrix = motion->first;
      draw.blend = Blend::None;
      draw.normal_blend = false;
      if (draw.camera >= 0 && Unmoved(previous_matrix.data(), draw.transform.data()))
      {
        draw.predicted = draw.transform;
        draw.has_prediction = true;
        in_world[i] = true;
      }
      else if (PrepareAffinePair(previous_matrix, draw.transform, gate, true, &draw.position_pair,
                                 PairPivot(previous_matrix, draw.transform, draw.pivot)))
      {
        draw.blend = Blend::Rigid;
        draw.predicted = ExtrapolateAffine(previous_matrix, draw.transform);
        draw.has_prediction = true;
      }
      ++frame.mapped;
      draw.note = Note::SameMatrix;
      continue;
    }
    // A palette without a blend of its own: its slots' matrices, when all moved with other draws.
    if (placed[i])
      continue;
    const VSBlock& block = frame.vs_blocks[draw.vs_block];
    VSBlock synthesized = block;
    bool found = true, unmoved = draw.camera >= 0;
    for (u64 mask = draw.rows_mask; mask != 0 && found; mask &= mask - 1)
    {
      const u32 row = static_cast<u32>(std::countr_zero(mask));
      const Affine current_matrix = RowsToAffine(&block.transformmatrices[row]);
      const std::pair<Affine, double>* motion =
          row + 3 <= 64 ? motions_of_matrices.Find(current_matrix) : nullptr;
      found = motion != nullptr;
      if (!found)
        break;
      AffineToRows(motion->first, &synthesized.transformmatrices[row]);
      unmoved = unmoved && Unmoved(motion->first.data(), current_matrix.data());
    }
    if (!found)
      continue;
    ++frame.mapped;
    draw.note = Note::SameMatrix;
    if (unmoved)
      continue;
    draw.blend = Blend::Palette;
    draw.previous_vs_block = remapped_base + static_cast<u32>(remapped_blocks.size());
    remapped_blocks.push_back(synthesized);
  }
  // A piece split off its draw (SplitPieceOf): it moves from its matrix in the previous frame, the
  // one it shared there with the pieces of the draw next to it. Paper Mario draws Mario as paper
  // parts a unit or two apart in depth on one matrix; his cap bobs, and in a frame where its matrix
  // left the head's it had no partner: drawn where the frame put it while the head was drawn
  // between the frames, the head came in front of it.
  for (size_t i = 0; i < frame.draws.size(); ++i)
  {
    RetainedDraw& draw = frame.draws[i];
    if (match[i] >= 0 || placed[i] || !draw.interpolable || draw.rows_mask != 0 ||
        draw.note != Note::NoPartner || IsViewSpaceMesh(draw))
    {
      continue;
    }
    const std::optional<SplitPiece> split = SplitPieceOf(frame, previous, match, placed, i);
    if (!split)
      continue;
    const s32 partner_index = match[split->neighbour];
    const RetainedDraw& partner = previous.draws[partner_index];
    const Affine& previous_matrix = previous_transforms[partner_index];
    const std::array<float, 3> pivot = PairPivot(previous_matrix, draw.transform, draw.pivot);
    if (draw.camera >= 0 && Unmoved(previous_matrix.data(), draw.transform.data()))
    {
      draw.predicted = draw.transform;
      draw.has_prediction = true;
    }
    else if (PrepareAffinePair(previous_matrix, draw.transform, gate, true, &draw.position_pair,
                               pivot))
    {
      const VSBlock& block = frame.vs_blocks[draw.vs_block];
      const VSBlock& partner_block = previous.vs_blocks[partner.vs_block];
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
      draw.predicted = ExtrapolateAffine(previous_matrix, draw.transform);
      draw.has_prediction = true;
    }
    else
    {
      continue;
    }
    placed[i] = true;
    draw.note = Note::SplitPiece;
    draw.partner = partner_index;
    draw.partner_draw_index = split->previous_draw_index;
    draw.paired_by = PairedBy::Piece;
    ++frame.split_pieces;
  }
  // Objects the game switched to another level of detail (PairSwitchedObjects). F-Zero GX's red
  // ship in a replay, ten draws in one frame, six with other identities in the next: none paired,
  // it was drawn where its frame put it while its flames and glows blended from where it had been,
  // a white flame beside it. Its new draws move from the matrix of the previous frame's draws. An
  // object is the one-matrix draws on one matrix; only one none of whose draws paired, and one of
  // the previous frame none of whose draws has a successor (a partial switch is the same-matrix
  // rule's).
  {
    struct Object
    {
      u64 key = 0;
      std::vector<u32> draws;
      bool whole = true;
    };
    const auto key_of = [](const Affine& m, s32 camera) {
      u64 key = 0xCBF29CE484222325ull ^ static_cast<u64>(static_cast<u32>(camera));
      for (const float v : m)
        key = (key ^ std::bit_cast<u32>(v)) * 0x100000001B3ull;
      return key;
    };
    const auto one_matrix = [](const RetainedDraw& d) {
      return d.interpolable && d.rows_mask == 0 && d.camera >= 0 && !IsViewSpaceMesh(d);
    };
    const auto unpaired = [&](size_t i) {
      return match[i] < 0 && !placed[i] && frame.draws[i].note == Note::NoPartner;
    };
    // The objects on the matrices of this frame's unpaired draws and of the previous frame's draws
    // without a successor: most frames have none or a few, so only they are gathered.
    const auto objects_of = [](std::vector<u64> keys) {
      std::sort(keys.begin(), keys.end());
      keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
      std::vector<Object> objects(keys.size());
      for (size_t o = 0; o < keys.size(); ++o)
        objects[o].key = keys[o];
      return objects;
    };
    const auto object_at = [](std::vector<Object>& objects, u64 key) -> Object* {
      const auto it = std::lower_bound(objects.begin(), objects.end(), key,
                                       [](const Object& o, u64 k) { return o.key < k; });
      return it != objects.end() && it->key == key ? &*it : nullptr;
    };
    std::vector<u64> new_keys;
    for (size_t i = 0; i < frame.draws.size(); ++i)
    {
      if (unpaired(i) && one_matrix(frame.draws[i]))
        new_keys.push_back(key_of(frame.draws[i].transform, frame.draws[i].camera));
    }
    std::vector<bool> succeeded;
    std::vector<u64> gone_keys;
    if (!new_keys.empty())
    {
      succeeded.assign(previous.draws.size(), false);
      for (const s32 k : match)
      {
        if (k >= 0)
          succeeded[k] = true;
      }
      for (size_t k = 0; k < previous.draws.size(); ++k)
      {
        if (!succeeded[k] && one_matrix(previous.draws[k]))
          gone_keys.push_back(key_of(previous.draws[k].transform, previous.draws[k].camera));
      }
    }
    if (!gone_keys.empty())
    {
      std::vector<Object> now_objects = objects_of(std::move(new_keys));
      for (size_t i = 0; i < frame.draws.size(); ++i)
      {
        const RetainedDraw& d = frame.draws[i];
        if (!one_matrix(d))
          continue;
        if (Object* object = object_at(now_objects, key_of(d.transform, d.camera)))
        {
          object->draws.push_back(static_cast<u32>(i));
          object->whole = object->whole && unpaired(i);
        }
      }
      std::vector<Object> before_objects = objects_of(std::move(gone_keys));
      for (size_t k = 0; k < previous.draws.size(); ++k)
      {
        const RetainedDraw& d = previous.draws[k];
        if (!one_matrix(d))
          continue;
        if (Object* object = object_at(before_objects, key_of(d.transform, d.camera)))
        {
          object->draws.push_back(static_cast<u32>(k));
          object->whole = object->whole && !succeeded[k];
        }
      }
      std::vector<size_t> now_ids, before_ids;
      std::vector<Affine> now_at, before_at;
      for (size_t o = 0; o < now_objects.size(); ++o)
      {
        if (now_objects[o].whole)
        {
          now_ids.push_back(o);
          now_at.push_back(frame.draws[now_objects[o].draws[0]].transform);
        }
      }
      for (size_t o = 0; o < before_objects.size() && !now_ids.empty(); ++o)
      {
        if (!before_objects[o].whole)
          continue;
        const u32 k = before_objects[o].draws[0];
        before_ids.push_back(o);
        before_at.push_back(previous.draws[k].has_prediction ? previous_predictions[k] :
                                                               previous_transforms[k]);
      }
      const std::vector<s32> pairs = PairSwitchedObjects(now_at, before_at, gate);
      for (size_t n = 0; n < pairs.size(); ++n)
      {
        if (pairs[n] < 0)
          continue;
        const u32 partner_index = before_objects[before_ids[pairs[n]]].draws[0];
        const RetainedDraw& partner = previous.draws[partner_index];
        const Affine& previous_matrix = previous_transforms[partner_index];
        const VSBlock& partner_block = previous.vs_blocks[partner.vs_block];
        for (const u32 i : now_objects[now_ids[n]].draws)
        {
          RetainedDraw& draw = frame.draws[i];
          const std::array<float, 3> pivot = PairPivot(previous_matrix, draw.transform, draw.pivot);
          if (Unmoved(previous_matrix.data(), draw.transform.data()))
          {
            draw.predicted = draw.transform;
            draw.has_prediction = true;
          }
          else if (PrepareAffinePair(previous_matrix, draw.transform, gate, true,
                                     &draw.position_pair, pivot))
          {
            const VSBlock& block = frame.vs_blocks[draw.vs_block];
            Affine normal{}, partner_normal{};
            for (size_t r = 0; r < 3; ++r)
            {
              for (size_t c = 0; c < 3; ++c)
              {
                normal[r * 4 + c] = block.posnormalmatrix[3 + r][c];
                partner_normal[r * 4 + c] = partner_block.posnormalmatrix[3 + r][c];
              }
            }
            draw.normal_blend =
                PrepareAffinePair(partner_normal, normal, gate, false, &draw.normal_pair);
            draw.blend = Blend::Rigid;
            draw.predicted = ExtrapolateAffine(previous_matrix, draw.transform);
            draw.has_prediction = true;
          }
          else
          {
            continue;
          }
          placed[i] = true;
          draw.note = Note::DetailSwitch;
          draw.partner = static_cast<s32>(partner_index);
          draw.partner_draw_index = partner.draw_index;
          draw.paired_by = PairedBy::Detail;
          ++frame.detail_switches;
        }
      }
    }
  }
  // A draw moved in one piece by a step (view space): a mesh the game transforms itself through
  // previous vertices, a one-matrix draw as its matrix translated back.
  const auto move_in_one_piece = [&](RetainedDraw& d, const std::array<float, 3>& step) {
    if (IsViewSpaceMesh(d))
    {
      if (!options.vertex_blends || !HasPositions(d))
        return false;
      PreviousVertices before;
      before.positions = PositionsOf(d);
      for (size_t v = 0; v + 2 < before.positions.size(); v += 3)
      {
        for (size_t k = 0; k < 3; ++k)
          before.positions[v + k] -= step[k];
      }
      d.blend = Blend::Vertices;
      d.previous_vertices = static_cast<u32>(frame.previous_vertices.size());
      frame.previous_vertices.push_back(std::move(before));
      return true;
    }
    if (d.rows_mask != 0)
      return false;
    Affine before = d.transform;
    for (size_t k = 0; k < 3; ++k)
      before[k * 4 + 3] -= step[k];
    if (!PrepareAffinePair(before, d.transform, gate, true, &d.position_pair))
      return false;
    d.blend = Blend::Rigid;
    d.normal_blend = false;
    d.own_motions.clear();
    return true;
  };

  // Effects drawn around a point of their own (InterpolationScopes anchors: Sonic Adventure 2's
  // shield bands, drawn at the shield's point that follows Sonic, or kept where they were spawned
  // for their few frames on Tails' mech; the invincibility stars): not paired (their rings turn
  // every frame, so no blend of their vertices holds, and pieces of one effect look alike), moved
  // in one piece by their point's step, the same piece's in the previous frame (its part is its
  // age: a task the game reuses for a new piece is not the same piece). A piece that just appeared
  // takes the step of one seen before at the same point (Sonic's bands share the shield's): drawn
  // as in its frame, it would be a fraction of a step ahead of them. Otherwise (no game view) where
  // the camera puts them. Placed either way: a character's rules and followers left them a fraction
  // of a step off their place, which they took back each frame (the shields shook).
  {
    const auto tiny = [upm](const std::array<float, 3>& step) {
      return !(step[0] * step[0] + step[1] * step[1] + step[2] * step[2] >=
               1e-8f * std::max(upm * upm, 1e-8f));
    };
    // The steps of the pieces seen in the previous frame, by their point now; the pieces that
    // just appeared, with their point.
    std::vector<std::pair<std::array<float, 3>, std::array<float, 3>>> known;
    std::vector<std::pair<u32, std::array<float, 3>>> new_pieces;
    for (size_t i = 0; i < frame.draws.size(); ++i)
    {
      RetainedDraw& d = frame.draws[i];
      if (!d.interpolable || d.scope.kind != InterpolationScopes::Kind::Anchor || d.camera < 0)
        continue;
      ++frame.anchors;
      placed[i] = true;
      if (!frame.engine_view)
        continue;
      const auto now = std::ranges::find_if(
          frame.points, [&d](const InterpolationScopes::Point& p) { return p.scope == d.scope; });
      if (now == frame.points.end())
        continue;
      const auto before =
          std::ranges::find_if(previous.points, [&d](const InterpolationScopes::Point& p) {
            const u16 age = static_cast<u16>(d.scope.part - p.scope.part);
            return p.scope.kind == InterpolationScopes::Kind::Anchor && p.scope.id == d.scope.id &&
                   (age == 1 || age == 2);
          });
      if (before == previous.points.end())
      {
        new_pieces.emplace_back(static_cast<u32>(i), now->position);
        continue;
      }
      const auto step = point_step(before->position, now->position);
      if (!step)
        continue;
      known.emplace_back(now->position, *step);
      if (!tiny(*step) && move_in_one_piece(d, *step))
      {
        ++frame.anchors_moved;
        d.note = Note::AnchorMoved;
      }
    }
    for (const auto& [i, point] : new_pieces)
    {
      const auto it =
          std::ranges::find_if(known, [&point](const auto& k) { return k.first == point; });
      if (it != known.end() && !tiny(it->second) && move_in_one_piece(frame.draws[i], it->second))
      {
        ++frame.anchors_moved;
        frame.draws[i].note = Note::AnchorMoved;
      }
    }
  }

  if (options.vertex_blends)
    FollowBlendedMeshes(frame, placed, upm);
  // A character's parts that nothing placed (a refused vertex blend, a part that just appeared or
  // that no follower took: the spin-dash ball and body drawn in turns, a shield's leftovers) move
  // in one piece by its step (SA2B VR's GiveCharacterSteps). Drawn as in their frame they would
  // stay a fraction of a step ahead of the character.
  for (size_t i = 0; i < frame.draws.size() && !characters.empty(); ++i)
  {
    RetainedDraw& d = frame.draws[i];
    if (!d.interpolable || placed[i] || d.blend != Blend::None || d.camera < 0 ||
        d.proxy_scale > 0.0f)
    {
      continue;
    }
    const Character* c = character_of(d);
    if (!c)
      continue;
    const float length =
        std::sqrt(c->step[0] * c->step[0] + c->step[1] * c->step[1] + c->step[2] * c->step[2]);
    if (length > 0.0125f * std::max(upm, 0.0001f))
      ++frame.character_unplaced;
    if (!(length >= 1e-4f * std::max(upm, 0.0001f)))
      continue;
    if (move_in_one_piece(d, c->step))
    {
      ++frame.character_steps;
      d.note = Note::CharacterStep;
    }
  }
  // Meshes the game builds in view space that moved with the draw they touch (SpriteFollowStep):
  // F-Zero GX's engine glows and flames, quads built behind the ship every frame. Sprites keep
  // their frame, and a flame quad (not facing the camera) found no partner: drawn as in their
  // frame they stayed where the camera puts them, in the world, while the ship was drawn between
  // its two frames (at top speed over its cockpit). Moved in one piece by the step of a one-matrix
  // draw that blended (its own pair or its node's matrix). Only meshes nothing placed, as small as
  // followers (a meter in half-size).
  std::vector<u32> unplaced_meshes;
  for (size_t i = 0; i < frame.draws.size() && options.vertex_blends; ++i)
  {
    const RetainedDraw& d = frame.draws[i];
    if (d.interpolable && !placed[i] && d.blend == Blend::None && d.camera >= 0 &&
        static_cast<size_t>(d.camera) < frame.cameras.size() && IsViewSpaceMesh(d) &&
        HasPositions(d))
    {
      unplaced_meshes.push_back(static_cast<u32>(i));
    }
  }
  if (!unplaced_meshes.empty())
  {
    std::vector<std::vector<SpriteLeader>> leaders(frame.cameras.size());
    // An object's draws with one matrix are one leader: their boxes together.
    std::unordered_map<u64, size_t> leader_of_matrix;
    bool any_leader = false;
    for (const RetainedDraw& d : frame.draws)
    {
      if (!d.interpolable || d.blend != Blend::Rigid || d.rows_mask != 0 || !d.model_box ||
          d.proxy_scale > 0.0f || d.camera < 0 || static_cast<size_t>(d.camera) >= leaders.size())
      {
        continue;
      }
      constexpr float INF = std::numeric_limits<float>::infinity();
      SpriteLeader leader;
      leader.low = {INF, INF, INF};
      leader.high = {-INF, -INF, -INF};
      for (u32 corner = 0; corner < 8; ++corner)
      {
        const std::array<float, 3> p = {(corner & 1) ? d.model_high[0] : d.model_low[0],
                                        (corner & 2) ? d.model_high[1] : d.model_low[1],
                                        (corner & 4) ? d.model_high[2] : d.model_low[2]};
        for (size_t r = 0; r < 3; ++r)
        {
          const float v = d.transform[r * 4] * p[0] + d.transform[r * 4 + 1] * p[1] +
                          d.transform[r * 4 + 2] * p[2] + d.transform[r * 4 + 3];
          leader.low[r] = std::min(leader.low[r], v);
          leader.high[r] = std::max(leader.high[r], v);
        }
      }
      leader.now = d.transform;
      leader.before = EvaluateAffinePair(d.position_pair, d.transform, 0.0f);
      std::vector<SpriteLeader>& list = leaders[d.camera];
      u64 key = 0xCBF29CE484222325ull ^ static_cast<u64>(d.camera);
      for (const float v : leader.now)
        key = (key ^ std::bit_cast<u32>(v)) * 0x100000001B3ull;
      for (const float v : leader.before)
        key = (key ^ std::bit_cast<u32>(v)) * 0x100000001B3ull;
      const auto [it, inserted] = leader_of_matrix.try_emplace(key, list.size());
      if (!inserted && it->second < list.size() && list[it->second].now == leader.now &&
          list[it->second].before == leader.before)
      {
        SpriteLeader& same = list[it->second];
        for (size_t r = 0; r < 3; ++r)
        {
          same.low[r] = std::min(same.low[r], leader.low[r]);
          same.high[r] = std::max(same.high[r], leader.high[r]);
        }
        continue;
      }
      if (!inserted)
        it->second = list.size();
      list.push_back(leader);
      any_leader = true;
    }
    // The previous frame's meshes by their looks (pipeline state and textures): their centres in
    // this frame's view space, their numbers, and their pieces' centres once a draw needs them.
    struct LookAlikes
    {
      std::vector<std::array<float, 3>> centres;
      std::vector<u32> draws;
      std::vector<std::array<float, 3>> pieces;
      bool pieces_found = false;
    };
    std::unordered_map<u64, LookAlikes> previous_meshes;
    for (size_t k = 0; k < previous.draws.size() && any_leader; ++k)
    {
      const RetainedDraw& d = previous.draws[k];
      if (d.interpolable && d.family_id != 0 && IsViewSpaceMesh(d) && HasPositions(d))
      {
        const Affine& m = previous_match[k];
        LookAlikes& family = previous_meshes[d.family_id];
        family.centres.push_back({m[3], m[7], m[11]});
        family.draws.push_back(static_cast<u32>(k));
      }
    }
    const float max_radius = upm > 1.0f ? upm : 0.0f;
    // The particles of one draw that may follow one by one.
    constexpr size_t MAX_FOLLOWED_PIECES = 256;
    // A draw's vertex counts by piece (the whole draw when it has one).
    const auto piece_counts = [](const RetainedDraw& d) {
      std::vector<u32> counts;
      counts.reserve(d.pieces.size() + 1);
      counts.push_back(d.pieces.empty() ? d.vertex_count : d.piece_vertices);
      for (const RetainedDraw::Piece& piece : d.pieces)
        counts.push_back(piece.vertex_count);
      return counts;
    };
    // The previous frame's pieces of a family's meshes, their centres in this frame's view space.
    const auto pieces_of = [&](LookAlikes& family) -> const std::vector<std::array<float, 3>>& {
      if (family.pieces_found)
        return family.pieces;
      family.pieces_found = true;
      for (const u32 k : family.draws)
      {
        const RetainedDraw& d = previous.draws[k];
        if (d.pieces.size() >= MAX_FOLLOWED_PIECES)
          continue;
        const Affine* m = previous_motion[k];
        for (const MeshPieceSpan& piece : SplitMeshPieces(PositionsOf(d), piece_counts(d)))
        {
          std::array<float, 3> at = piece.centre;
          if (m)
          {
            for (size_t r = 0; r < 3; ++r)
            {
              at[r] = (*m)[r * 4] * piece.centre[0] + (*m)[r * 4 + 1] * piece.centre[1] +
                      (*m)[r * 4 + 2] * piece.centre[2] + (*m)[r * 4 + 3];
            }
          }
          family.pieces.push_back(at);
        }
      }
      return family.pieces;
    };
    for (const u32 i : unplaced_meshes)
    {
      if (!any_leader)
        break;
      RetainedDraw& d = frame.draws[i];
      const auto look_alikes = previous_meshes.find(d.family_id);
      if (look_alikes == previous_meshes.end())
        continue;
      const std::vector<float> positions = PositionsOf(d);
      std::array<float, 3> low, high;
      float radius;
      MeshBox(positions, &low, &high, &radius);
      if (max_radius == 0.0f || radius <= max_radius)
      {
        const std::array<float, 3> centre = {d.match_transform[3], d.match_transform[7],
                                             d.match_transform[11]};
        const std::optional<std::array<float, 3>> step =
            SpriteFollowStep(centre, radius, look_alikes->second.centres, leaders[d.camera]);
        if (step && move_in_one_piece(d, *step))
        {
          ++frame.meshes_followed;
          d.note = Note::MeshFollowed;
          continue;
        }
      }
      // Particles drawn one to a draw, which Dolphin merged as pieces of one: F-Zero GX's smoke
      // puffs, nine along an engine's flame, wider together than the ship. Kept in the world, they
      // came at a replay camera that flies ahead of the ship, looking back at it, through the
      // in-between frames (1.8 units from it at 25 %, 6 in the frames): giant white columns over
      // the ship. Each piece follows on its own, the previous frame's pieces its look-alikes; those
      // that moved with nothing (a trail's puffs) stay. Only particles (sprites, or quads turned
      // in view space: the trail's dust), not a mesh Dolphin cut into batches: one mesh.
      if (!(d.sprites || IsQuadParticles(d)) || d.pieces.empty() ||
          d.pieces.size() >= MAX_FOLLOWED_PIECES)
      {
        continue;
      }
      // The leaders a piece may touch: a piece's centre is in the batch's box, and a leader reaches
      // as far as its diagonal (SpriteFollowStep).
      std::vector<SpriteLeader> nearby;
      for (const SpriteLeader& leader : leaders[d.camera])
      {
        float diagonal2 = 0.0f;
        for (size_t c = 0; c < 3; ++c)
          diagonal2 += (leader.high[c] - leader.low[c]) * (leader.high[c] - leader.low[c]);
        const float diagonal = std::sqrt(diagonal2);
        bool touches = true;
        for (size_t c = 0; c < 3 && touches; ++c)
          touches = high[c] >= leader.low[c] - diagonal && low[c] <= leader.high[c] + diagonal;
        if (touches)
          nearby.push_back(leader);
      }
      if (nearby.empty())
        continue;
      const std::vector<std::array<float, 3>>& piece_look_alikes = pieces_of(look_alikes->second);
      if (piece_look_alikes.empty())
        continue;
      PreviousVertices before;
      for (const MeshPieceSpan& piece : SplitMeshPieces(positions, piece_counts(d)))
      {
        if (max_radius > 0.0f && !(piece.radius <= max_radius))
          continue;
        const std::optional<std::array<float, 3>> step =
            SpriteFollowStep(piece.centre, piece.radius, piece_look_alikes, nearby);
        if (!step)
          continue;
        if (before.positions.empty())
          before.positions = positions;
        for (size_t v = piece.first; v < piece.first + piece.count; ++v)
        {
          for (size_t k = 0; k < 3; ++k)
            before.positions[v * 3 + k] -= (*step)[k];
        }
      }
      if (before.positions.empty())
        continue;
      d.blend = Blend::Vertices;
      d.previous_vertices = static_cast<u32>(frame.previous_vertices.size());
      frame.previous_vertices.push_back(std::move(before));
      ++frame.meshes_followed;
      d.note = Note::PiecesFollowed;
    }
  }
  // Where each mesh the game builds in view space goes in the next frame at the same step (the mean
  // step of its vertices, whatever gave it: its own pair, a follower's, a character's): the next
  // frame pairs it from there, as a one-matrix draw from its extrapolated matrix. Without it, a
  // mesh faster than a close partner's reach (F-Zero GX's flames, 5.6 units a frame at top speed)
  // was paired by the shape alone: a flame took the other engine's flame (it flickers, and the
  // other's shape was closer), or a glow's partner, and was drawn beside the ship.
  for (RetainedDraw& d : frame.draws)
  {
    if (d.blend != Blend::Vertices || !IsViewSpaceMesh(d) ||
        d.previous_vertices >= frame.previous_vertices.size() || !HasPositions(d))
    {
      continue;
    }
    const std::vector<float>& before = frame.previous_vertices[d.previous_vertices].positions;
    if (before.empty() || before.size() != static_cast<size_t>(d.vertex_count) * 3)
      continue;
    std::array<double, 3> sum{};
    for (size_t v = 0; v + 2 < before.size(); v += 3)
    {
      for (size_t k = 0; k < 3; ++k)
        sum[k] += before[v + k];
    }
    Affine predicted = d.match_transform;
    for (size_t k = 0; k < 3; ++k)
    {
      const double centre_before = sum[k] / static_cast<double>(d.vertex_count);
      predicted[k * 4 + 3] = static_cast<float>(2.0 * d.match_transform[k * 4 + 3] - centre_before);
    }
    if (std::ranges::all_of(predicted, [](float v) { return std::isfinite(v); }))
    {
      d.predicted = predicted;
      d.has_prediction = true;
    }
  }

  // A still draw with the matrix of geometry still in the world is geometry too, whatever its
  // vertices: Metroid Prime 3 draws its level with one matrix, and a level chunk whose surfaces
  // change from frame to frame pairs by its family, with another geometry id (0.75 chunks a frame
  // in Elysia, each a proxy that lost most of the camera's translation while Samus walked). A glow
  // rebuilt each frame on a ship keeps the ship's matrix, which moves.
  for (size_t i = 0; i < frame.draws.size(); ++i)
  {
    if (!still[i] || in_world[i] || frame.draws[i].proxy_scale <= 0.0f)
      continue;
    for (size_t j = 0; j < frame.draws.size(); ++j)
    {
      if (in_world[j] && frame.draws[j].transform == frame.draws[i].transform)
      {
        in_world[i] = true;
        break;
      }
    }
  }
  // Near-camera proxies: their matrix's motion (its own pair, or none: the camera's) scaled down.
  // Not a mesh still in the world: the camera's motion alone moves it (scaled down, Sonic Heroes'
  // level chunks lagged behind the camera and the rest of the level).
  for (size_t i = 0; i < frame.draws.size(); ++i)
  {
    RetainedDraw& draw = frame.draws[i];
    if (draw.proxy_scale <= 0.0f || draw.rows_mask != 0)
      continue;
    if (in_world[i])
    {
      draw.proxy_scale = 0.0f;
      continue;
    }
    draw.proxy_moved = draw.blend == Blend::Rigid;
    draw.normal_blend = false;
    draw.blend = draw.camera >= 0 || draw.proxy_moved ? Blend::Proxy : Blend::None;
    if (draw.blend == Blend::Proxy)
      draw.note = Note::Proxy;
  }
  frame.matched = matched;
  frame.blended = blended;
  frame.previous_rig = previous.rig;
  // The palettes read the previous frame's blocks; it is released after this seal. Swapped, not
  // moved: the previous frame records the next one, and its buffer keeps its capacity (moved
  // away, it grew again from nothing every frame: 16 MB copied a frame in Sonic Adventure DX).
  std::swap(frame.previous_vs_blocks, previous.vs_blocks);
  previous.vs_blocks.clear();
  frame.previous_vs_blocks.insert(frame.previous_vs_blocks.end(), remapped_blocks.begin(),
                                  remapped_blocks.end());
  // Debug dumps: the game's picture of the previous frame.
  if (previous.xfb)
    frame.previous_xfb_entry = previous.xfb->entry;
  return true;
}

// GPU overload (State::backoff_until_us), once per second at a seal.
void UpdateOverload(u64 now)
{
  constexpr u64 MIN_BACKOFF_US = 2'000'000;
  constexpr u64 MAX_BACKOFF_US = 30'000'000;
  State& s = s_state;
  // Debug dumps take their time on purpose: no backoff while they are on.
  if (g_ActiveConfig.vr_frame_interpolation_dump)
    s.backoff_us = s.backoff_until_us = 0;
  const u64 window_us = now - s.overload_window_start_us;
  if (window_us < 1'000'000)
    return;
  // The game's speed over about the last second (1: full speed), when it means something.
  const double speed = Core::System::GetInstance().GetPerfMetrics().GetSpeed();
  const bool speed_known = now >= s.speed_settles_us && std::isfinite(speed) && speed >= 0.0;
  const bool enough_requests = s.overload_window_requests >= 30;
  // The matches took more than half of the second: a request that comes while one runs waits in
  // the mailbox for it (ServiceReplayRequest), so most of the headset's requests are answered
  // late or not at all, and the game's frames are not published either: the headset shows almost
  // nothing new (Sonic Adventure 2's Metal Harbor rocket ride: matches of 18 ms at 60 frames a
  // second, 2 to 7 replays a second, 14 new images in 5 s). Those waiting requests are not
  // counted above, so this rule does not need them. Only a second without a backoff counts: the
  // matches go on during one (the next frame's partner), with no replay waiting for them.
  const bool matching = s.backoff_until_us <= s.overload_window_start_us &&
                        s.overload_window_match_us * 2 > window_us;
  if (enough_requests || matching)
  {
    // More than a quarter of the requests skipped (on a monitor: drawn a refresh late, waiting for
    // the display to show the previous replay), or the replays held the video thread for more
    // than 30% of the time (the game slows down when the video thread falls behind), or the game
    // below full speed with the replays and not as slow without them (Sonic Adventure DX's
    // Mystic Ruins at 4x: the GPU draws the scene once a game frame, not three times; a game
    // bound by its own emulation keeps its replays).
    const bool busy = enough_requests && s.overload_window_busy * 4 > s.overload_window_requests;
    // On a monitor a replay's present can wait for the display (V-Sync), and a hitch elsewhere
    // (a screen recorder, the driver) makes a second of replays take 2 to 3 ms each: while the
    // game keeps its speed, every replay was still shown (Metroid Prime 3 backed off about once a
    // minute at full speed, and each return to the replays moved the picture back half a frame).
    const bool full_speed = speed_known && speed >= 0.97;
    const bool slow = enough_requests && s.overload_window_replay_us * 10 > window_us * 3 &&
                      !(s.desktop && full_speed);
    const bool slow_game =
        enough_requests && speed_known && speed < 0.9 &&
        (s.speed_without_replays < 0.0 || speed < s.speed_without_replays - 0.05);
    if ((busy || slow || slow_game || matching) && !g_ActiveConfig.vr_frame_interpolation_dump)
    {
      s.backoff_us = std::clamp(s.backoff_us * 2, MIN_BACKOFF_US, MAX_BACKOFF_US);
      s.backoff_until_us = now + s.backoff_us;
      INFO_LOG_FMT(
          OPENXR,
          "VR frame interpolation: a replay for each {} refresh does not fit ({} of "
          "{} replays {}, replays took {:.0f}% of the video thread, "
          "matches {:.0f}% of the matcher's, the game ran at {:.0f}%{}): the game's "
          "frames for {} s.",
          s.desktop ? "display" : "headset", s.overload_window_busy, s.overload_window_requests,
          s.desktop ? "came a refresh late (the display had not shown the previous one)" :
                      "found the GPU busy",
          100.0 * static_cast<double>(s.overload_window_replay_us) / static_cast<double>(window_us),
          100.0 * static_cast<double>(s.overload_window_match_us) / static_cast<double>(window_us),
          speed * 100.0,
          s.speed_without_replays >= 0.0 ?
              fmt::format(", {:.0f}% without replays", s.speed_without_replays * 100.0) :
              "",
          s.backoff_us / 1'000'000);
    }
    else
    {
      s.backoff_us = 0;
      // Full speed with the replays: the next slowdown is measured afresh.
      if (full_speed)
        s.speed_without_replays = -1.0;
    }
  }
  else if (speed_known && s.overload_window_requests == 0 && s.backoff_us != 0 &&
           s.backoff_until_us - s.backoff_us <= s.overload_window_start_us &&
           now <= s.backoff_until_us)
  {
    // The game's frames alone for the whole second: its speed without replays.
    s.speed_without_replays = speed;
  }
  s.overload_window_start_us = now;
  s.overload_window_requests = 0;
  s.overload_window_busy = 0;
  s.overload_window_replay_us = 0;
  s.overload_window_match_us = 0;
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

// ---- Recording ----

namespace
{
// The vertices a frame may copy for vertex blends (read back from GPU upload memory: about 18 ns
// a vertex with streaming loads; Sonic Adventure 2's scenes copy 25000).
constexpr u32 MAX_COPIED_VERTICES = 65536;
// Small meshes under one matrix whose positions are kept (CopyModelPositions): a quad or a strip
// laid by the game (a drop shadow, a mark on the ground). A batch of at most that many vertices,
// that many in a draw's pieces, and that many a frame.
constexpr u32 MAX_MODEL_MESH_VERTICES = 32;
constexpr u32 MAX_MODEL_DRAW_VERTICES = 512;
constexpr u32 MAX_COPIED_MODEL_VERTICES = 4096;
// Meshes under one matrix the game rewrites (CopyRewrittenVertices): a draw of at most that many
// vertices, and that many a frame (Crash Bandicoot: 22000 in Tornado Alley, his plane's pieces
// included, 46000 in Wizards and Lizards with its knights; past the budget a mesh stays where its
// frame has it while the others blend, and Crash came apart).
constexpr u32 MAX_REWRITTEN_DRAW_VERTICES = 16384;
constexpr u32 MAX_COPIED_REWRITTEN_VERTICES = 131072;
// The boxes of small one-matrix meshes (MeasureModelBox): per batch, and a frame's budget.
constexpr u32 MAX_BOX_MESH_VERTICES = 256;
constexpr u32 MAX_BOXED_VERTICES = 32768;

#if defined(_M_X86_64)
FUNCTION_TARGET_SSR41
void StreamingCopy(u8* destination, const u8* source, size_t size)
{
  // Plain loads up to the source's 16-byte alignment and after the last whole block.
  const size_t head =
      std::min(size, static_cast<size_t>((16 - (reinterpret_cast<uintptr_t>(source) & 15)) & 15));
  std::memcpy(destination, source, head);
  destination += head;
  source += head;
  size -= head;
  // The writes of the vertex loader leave the write-combining buffers first.
  _mm_sfence();
  const size_t blocks = size / 16;
  for (size_t i = 0; i < blocks; ++i)
  {
    const __m128i v =
        _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<u8*>(source) + i * 16));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(destination + i * 16), v);
  }
  std::memcpy(destination + blocks * 16, source + blocks * 16, size - blocks * 16);
}
#endif

// Appends bytes of the backend's mapped upload memory. It is write-combined: plain loads are
// uncached (about 110 ns a vertex in Sonic Adventure 2), streaming loads read it a line at a time.
void AppendUploadMemory(std::vector<u8>& out, const u8* source, size_t size)
{
  const size_t start = out.size();
  out.resize(start + size);
#if defined(_M_X86_64)
  if (cpu_info.bSSE4_1)
  {
    StreamingCopy(out.data() + start, source, size);
    return;
  }
#endif
  std::memcpy(out.data() + start, source, size);
}

// A batch's vertices in ordinary memory, for the tests of a recorded draw that read positions out
// of it (CopyModelPositions, MeasureModelBox, NearCameraProxy: batches of at most
// MAX_BOX_MESH_VERTICES). Copied from the stream buffer on first use, once for the three: a plain
// load of one position there is uncached, and they read every draw of the frame (Sonic Adventure
// 2's City Escape: 6 % of the CPU-GPU thread in single core).
class BatchVertices final
{
public:
  explicit BatchVertices(const DrawRecordInput& input) : m_input(input) {}

  const u8* Get()
  {
    if (!m_data)
    {
      s_copy.clear();
      AppendUploadMemory(s_copy, m_input.vertices,
                         static_cast<size_t>(m_input.vertex_count) * m_input.vertex_stride);
      m_data = s_copy.data();
    }
    return m_data;
  }

  // For a test that reads a few vertices: the copy when another test made one, the stream buffer
  // otherwise (the whole batch costs more than three loads).
  const u8* GetForFewReads() const { return m_data ? m_data : m_input.vertices; }

private:
  // One batch at a time (the video thread records one draw at a time).
  static inline std::vector<u8> s_copy;
  const DrawRecordInput& m_input;
  const u8* m_data = nullptr;
};

s32 Float3Offset(const AttributeFormat& format)
{
  return format.enable && format.type == ComponentFormat::Float && format.components == 3 ?
             format.offset :
             -1;
}

// A draw whose vertices the game placed for this frame's matrix only: they lie far closer to the
// camera than the matrix puts its origin (Rogue Leader's engine glows: quads 23 units from the
// camera on a ship 560 away, so they scale down with the distance and its depth test still meets
// the nozzle). A blended matrix moves such vertices by its change times their distance from the
// origin: a few hundredths of a unit put the glows behind the nozzle in every replay.
float NearCameraProxy(const RetainedDraw& draw, const DrawRecordInput& input,
                      const BatchVertices& batch)
{
  // Small (quads, sprites): the test reads the batch's copy, or up to three vertices of the stream
  // buffer (write-combined memory) when the batch has none.
  if (draw.rows_mask != 0 || !input.vertices || !input.vertex_declaration ||
      input.vertex_count == 0 || input.vertex_count > MAX_BOX_MESH_VERTICES)
  {
    return 0.0f;
  }
  const PortableVertexDeclaration& decl = *input.vertex_declaration;
  const s32 position = Float3Offset(decl.position);
  if (position < 0 || decl.posmtx.enable || static_cast<u32>(position) + 12 > input.vertex_stride)
  {
    return 0.0f;
  }
  const Affine& m = draw.transform;
  const float origin2 = m[3] * m[3] + m[7] * m[7] + m[11] * m[11];
  if (!(origin2 > 0.0f))
    return 0.0f;
  // (A mesh in the world's coordinates under the world's matrix is near the camera with its origin
  // far too: Sonic Heroes' level chunks, the world origin 5000 to 20000 units away. Rogue Leader's
  // glows are not in their origin's direction either. MatchWithPrevious tells them apart by their
  // motion: such a mesh stays where it is in the world.)
  const u8* vertices = batch.GetForFewReads();
  float distance_sum = 0.0f;
  for (const u32 v : {0u, input.vertex_count / 2, input.vertex_count - 1})
  {
    float p[3];
    std::memcpy(p, vertices + static_cast<size_t>(v) * input.vertex_stride + position, sizeof(p));
    float view2 = 0.0f;
    for (int r = 0; r < 3; ++r)
    {
      const float q = m[r * 4] * p[0] + m[r * 4 + 1] * p[1] + m[r * 4 + 2] * p[2] + m[r * 4 + 3];
      view2 += q * q;
    }
    // Ten times closer (NaN: not).
    if (!(view2 * 100.0f < origin2))
      return 0.0f;
    distance_sum += std::sqrt(view2);
  }
  return distance_sum / 3.0f / std::sqrt(origin2);
}

// The pairing compares a view-space mesh's centre (RetainedDraw::match_transform's translation)
// and shape: the columns of its 3x3 part are three of its vertices' offsets from the centre (they
// turn with the camera as the matrix does). Two meshes of the same material and size can share a
// centre (Sonic Adventure 2's bridge cables, left and right): the centre alone paired them crossed.
// The vertices from first_new_vertex on have just joined the draw: only they are read for the
// centre (a mesh in hundreds of batches read all its vertices again at each one: Sonic Adventure
// 2's characters, 6 % of the CPU-GPU thread).
void UpdateVertexCentre(RetainedDraw& draw, u32 first_new_vertex)
{
  if (first_new_vertex == 0)
    draw.cpu_vertex_sum = {};
  for (u32 v = first_new_vertex; v < draw.vertex_count; ++v)
  {
    float p[3];
    std::memcpy(p,
                draw.cpu_vertices.data() + static_cast<size_t>(v) * draw.vertex_stride +
                    draw.position_offset,
                sizeof(p));
    for (size_t c = 0; c < 3; ++c)
      draw.cpu_vertex_sum[c] += p[c];
  }
  for (size_t c = 0; c < 3; ++c)
  {
    draw.match_transform[c * 4 + 3] =
        draw.cpu_vertex_sum[c] / static_cast<float>(draw.vertex_count);
  }
  for (u32 k = 0; k < 3; ++k)
  {
    float p[3];
    std::memcpy(p,
                draw.cpu_vertices.data() +
                    static_cast<size_t>(draw.vertex_count * k / 3) * draw.vertex_stride +
                    draw.position_offset,
                sizeof(p));
    for (int r = 0; r < 3; ++r)
      draw.match_transform[r * 4 + k] = p[r] - draw.match_transform[r * 4 + 3];
  }
}

// A mesh the game transforms itself (identity position matrix, no per-vertex matrix): its
// vertices are copied for a vertex blend, and the pairing compares their centre.
void CopyViewSpaceVertices(Frame& frame, RetainedDraw& draw, const DrawRecordInput& input)
{
  if (!draw.interpolable || draw.rows_mask != 0 || !input.vertices || !input.vertex_declaration ||
      input.vertex_count == 0 || input.vertex_stride == 0 || !IsIdentity(draw.transform) ||
      frame.copied_vertices + input.vertex_count > MAX_COPIED_VERTICES)
  {
    return;
  }
  const PortableVertexDeclaration& decl = *input.vertex_declaration;
  const s32 position = Float3Offset(decl.position);
  if (position < 0 || decl.posmtx.enable || static_cast<u32>(position) + 12 > input.vertex_stride)
  {
    return;
  }
  const s32 normal = Float3Offset(decl.normals[0]);
  draw.cpu_vertices.clear();
  AppendUploadMemory(draw.cpu_vertices, input.vertices,
                     static_cast<size_t>(input.vertex_count) * input.vertex_stride);
  draw.vertex_count = input.vertex_count;
  draw.position_offset = position;
  draw.normal_offset =
      normal >= 0 && static_cast<u32>(normal) + 12 <= input.vertex_stride ? normal : -1;
  frame.copied_vertices += input.vertex_count;
  UpdateVertexCentre(draw, 0);
}

// A small mesh under a matrix of its own may be moved by the game rewriting its vertices instead
// (PrepareOwnMotions): the positions of the batch are kept, after those of the draw's earlier
// pieces. A batch that is not one (too large, no positions, over the budget) leaves the draw
// without any.
void CopyModelPositions(Frame& frame, RetainedDraw& draw, const DrawRecordInput& input,
                        BatchVertices& batch, bool first_piece)
{
  if (!first_piece && draw.model_positions.empty())
    return;
  const size_t kept = first_piece ? 0 : draw.model_positions.size();
  draw.model_positions.resize(kept);
  const s32 position =
      input.vertex_declaration ? Float3Offset(input.vertex_declaration->position) : -1;
  if (!draw.interpolable || draw.rows_mask != 0 || !input.vertices || input.vertex_count < 3 ||
      input.vertex_count > MAX_MODEL_MESH_VERTICES || IsIdentity(draw.transform) ||
      kept / 3 + input.vertex_count > MAX_MODEL_DRAW_VERTICES ||
      frame.copied_model_vertices + input.vertex_count > MAX_COPIED_MODEL_VERTICES ||
      position < 0 || input.vertex_declaration->posmtx.enable ||
      static_cast<u32>(position) + 12 > input.vertex_stride)
  {
    draw.model_positions.clear();
    return;
  }
  draw.model_positions.resize(kept + static_cast<size_t>(input.vertex_count) * 3);
  const u8* vertices = batch.Get();
  for (u32 v = 0; v < input.vertex_count; ++v)
  {
    std::memcpy(&draw.model_positions[kept + static_cast<size_t>(v) * 3],
                vertices + static_cast<size_t>(v) * input.vertex_stride + position,
                3 * sizeof(float));
  }
  frame.copied_model_vertices += input.vertex_count;
}

// The box of a small mesh under one matrix, in its model space, and the point its blend turns it
// about (MeshPivot): a batch's vertices are read from its copy, and a piece's widen its draw's box.
// A draw without one (too large, no float positions, over the frame's budget) keeps the origin. A
// near-camera proxy has one too, though its blend scales its matrix's motion: a mesh crosses the
// proxy's distance ratio from one frame to the next, and its pairing compares the same point in
// both (Crash Bandicoot's plane, rewritten in the world under the view, lost its partner each time
// it did).
void MeasureModelBox(Frame& frame, RetainedDraw& draw, const DrawRecordInput& input,
                     BatchVertices& batch, bool first_piece)
{
  if (!first_piece && !draw.model_box)
    return;
  const s32 position =
      input.vertex_declaration ? Float3Offset(input.vertex_declaration->position) : -1;
  if (!draw.interpolable || draw.rows_mask != 0 || !input.vertices || input.vertex_count == 0 ||
      input.vertex_count > MAX_BOX_MESH_VERTICES || IsIdentity(draw.transform) ||
      frame.boxed_vertices + input.vertex_count > MAX_BOXED_VERTICES || position < 0 ||
      input.vertex_declaration->posmtx.enable ||
      static_cast<u32>(position) + 12 > input.vertex_stride)
  {
    draw.model_box = false;
    draw.pivot = {};
    return;
  }
  const u8* vertices = batch.Get();
  frame.boxed_vertices += input.vertex_count;
  if (first_piece)
  {
    constexpr float INF = std::numeric_limits<float>::infinity();
    draw.model_low = {INF, INF, INF};
    draw.model_high = {-INF, -INF, -INF};
  }
  for (u32 v = 0; v < input.vertex_count; ++v)
  {
    float p[3];
    std::memcpy(p, vertices + static_cast<size_t>(v) * input.vertex_stride + position, sizeof(p));
    for (size_t k = 0; k < 3; ++k)
    {
      draw.model_low[k] = std::min(draw.model_low[k], p[k]);
      draw.model_high[k] = std::max(draw.model_high[k], p[k]);
    }
  }
  draw.model_box = true;
  draw.pivot = MeshPivot(draw.model_low, draw.model_high);
}

// Another piece of such a mesh: its vertices follow (past the budget, the draw is not blended
// vertex by vertex).
void AppendViewSpaceVertices(Frame& frame, RetainedDraw& draw, const DrawRecordInput& input)
{
  if (draw.cpu_vertices.empty())
    return;
  if (!input.vertices || input.vertex_count == 0 ||
      frame.copied_vertices + input.vertex_count > MAX_COPIED_VERTICES)
  {
    draw.cpu_vertices.clear();
    draw.vertex_count = 0;
    draw.position_offset = -1;
    draw.normal_offset = -1;
    draw.match_transform = draw.transform;
    return;
  }
  AppendUploadMemory(draw.cpu_vertices, input.vertices,
                     static_cast<size_t>(input.vertex_count) * input.vertex_stride);
  const u32 first_new_vertex = draw.vertex_count;
  draw.vertex_count += input.vertex_count;
  frame.copied_vertices += input.vertex_count;
  UpdateVertexCentre(draw, first_new_vertex);
}

// Appends a batch's vertices to a draw's copy of its rewritten mesh (the first batch starts it).
// False, and the draw without a copy, when it cannot be.
bool CopyRewrittenPiece(Frame& frame, RetainedDraw& draw, const u8* vertices, u32 vertex_count,
                        u32 vertex_stride, const PortableVertexDeclaration* decl, bool first_piece)
{
  const s32 position = decl ? Float3Offset(decl->position) : -1;
  const u32 kept = first_piece ? 0 : draw.vertex_count;
  if (!draw.interpolable || draw.rows_mask != 0 || IsIdentity(draw.transform) || !vertices ||
      vertex_count == 0 || kept + vertex_count > MAX_REWRITTEN_DRAW_VERTICES ||
      frame.copied_rewritten_vertices + vertex_count > MAX_COPIED_REWRITTEN_VERTICES ||
      position < 0 || decl->posmtx.enable || static_cast<u32>(position) + 12 > vertex_stride ||
      (!first_piece && position != draw.position_offset))
  {
    draw.rewritten_vertices.clear();
    draw.vertex_count = 0;
    draw.position_offset = -1;
    draw.normal_offset = -1;
    return false;
  }
  if (first_piece)
  {
    const s32 normal = Float3Offset(decl->normals[0]);
    draw.rewritten_vertices.clear();
    draw.position_offset = position;
    draw.normal_offset =
        normal >= 0 && static_cast<u32>(normal) + 12 <= vertex_stride ? normal : -1;
  }
  AppendUploadMemory(draw.rewritten_vertices, vertices,
                     static_cast<size_t>(vertex_count) * vertex_stride);
  draw.vertex_count = kept + vertex_count;
  frame.copied_rewritten_vertices += vertex_count;
  return true;
}

// A mesh under one matrix the last match saw rewritten in the world (State::rewritten_meshes,
// BlendRewrittenMesh): its vertices are copied for a vertex blend in its model space. Its later
// pieces are appended (first_piece false); a piece that cannot be leaves the draw without any.
// The list knows a mesh by its first batch's stable identity and by its own. A batch Dolphin cut
// in a frame where it usually does not (a replay flushed it) gives the draw another first batch,
// and the batch after it the mesh's own identity: the batches before are copied then. Crash
// Bandicoot's head (2019 vertices) was cut in two every 20 to 30 frames: not copied, it stayed
// where its frame had it for three frames while his body blended.
void CopyRewrittenVertices(Frame& frame, RetainedDraw& draw, const DrawRecordInput& input,
                           bool first_piece)
{
  State& s = s_state;
  if (first_piece)
    s.uncopied_pieces.clear();
  if (s.rewritten_meshes.empty())
    return;
  const auto listed = [&s](u64 id) {
    const auto known = s.rewritten_meshes.find(id);
    return known != s.rewritten_meshes.end() && known->second == 0;
  };
  const auto remember = [&s, &input] {
    s.uncopied_pieces.push_back({.vertices = input.vertices, .vertex_count = input.vertex_count});
  };
  if (first_piece)
  {
    if (!listed(draw.first_batch_stable_id))
    {
      remember();
      return;
    }
  }
  else if (draw.rewritten_vertices.empty())
  {
    // Not copied so far: not listed, or a batch that could not be (then nothing is remembered).
    if (s.uncopied_pieces.empty())
      return;
    if (!listed(draw.stable_id))
    {
      remember();
      return;
    }
    for (size_t k = 0; k < s.uncopied_pieces.size(); ++k)
    {
      if (!CopyRewrittenPiece(frame, draw, s.uncopied_pieces[k].vertices,
                              s.uncopied_pieces[k].vertex_count, input.vertex_stride,
                              input.vertex_declaration, k == 0))
      {
        s.uncopied_pieces.clear();
        return;
      }
    }
    s.uncopied_pieces.clear();
  }
  CopyRewrittenPiece(frame, draw, input.vertices, input.vertex_count, input.vertex_stride,
                     input.vertex_declaration, first_piece);
}

// A batch Dolphin cut without a state change continues the draw recorded just before it: the same
// pipeline, vertex and geometry blocks, textures and viewport, with nothing recorded in between.
bool ContinueLastDraw(Frame& frame, const DrawRecordInput& input)
{
  if (frame.draws.empty() || frame.commands.empty() ||
      frame.commands.back().kind != CommandKind::Draw ||
      frame.commands.back().index + 1 != frame.draws.size())
  {
    return false;
  }
  RetainedDraw& draw = frame.draws.back();
  auto& system = Core::System::GetInstance();
  const auto& geometry_shader_manager = system.GetGeometryShaderManager();
  // The blocks are compared by contents: a replay between the batches has them uploaded again.
  if (draw.pipeline != input.pipeline || draw.vertex_stride != input.vertex_stride ||
      draw.units_per_meter != geometry_shader_manager.vr_draw_units_per_meter ||
      std::memcmp(&draw.gs, &geometry_shader_manager.constants, sizeof(draw.gs)) != 0 ||
      std::memcmp(&frame.vs_blocks[draw.vs_block], &system.GetVertexShaderManager().constants,
                  sizeof(VSBlock)) != 0)
  {
    return false;
  }
  const AbstractGfx::ViewportAndScissor viewport = g_gfx->GetStoredViewportAndScissor();
  if (std::memcmp(&viewport, &draw.viewport, sizeof(viewport)) != 0)
    return false;
  u8 texture_mask = 0, per_eye_mask = 0;
  for (u32 stage = 0; stage < draw.textures.size(); ++stage)
  {
    if ((input.texture_mask & (1u << stage)) == 0)
      continue;
    const RcTcacheEntry entry = g_texture_cache->GetBoundEntry(stage);
    if (!entry)
      continue;
    if (entry != draw.textures[stage] ||
        (input.samplers &&
         std::memcmp(&(*input.samplers)[stage], &draw.samplers[stage], sizeof(SamplerState)) != 0))
    {
      return false;
    }
    texture_mask |= 1u << stage;
    if (input.per_eye_texture_mask & (1u << stage))
      per_eye_mask |= 1u << stage;
  }
  if (texture_mask != draw.texture_mask || per_eye_mask != draw.per_eye_mask)
    return false;

  const std::array<u64, 4> addresses = g_vertex_manager->GetGXConstantAddresses();
  // The same contents as the draw's block (kept in Frame::vs_blocks).
  frame.last_vs_address = addresses[1];
  draw.pieces.push_back({.base_vertex = input.base_vertex,
                         .base_index = input.base_index,
                         .num_indices = input.num_indices,
                         .vertex_count = input.vertex_count,
                         .pixel_constants = addresses[0],
                         .custom_pixel_constants = addresses[2],
                         .draw_index = input.draw_index});
  draw.combined_id = input.continued->combined;
  draw.geometry_id = input.continued->geometry;
  draw.stable_id = input.continued->stable;
  draw.rows_mask = input.continued->rows_mask;
  draw.mesh_id = input.continued->mesh;
  draw.form_id = input.continued->form;
  AppendViewSpaceVertices(frame, draw, input);
  CopyRewrittenVertices(frame, draw, input, false);
  BatchVertices batch(input);
  CopyModelPositions(frame, draw, input, batch, false);
  MeasureModelBox(frame, draw, input, batch, false);
  ++frame.pieces;
  return true;
}
}  // namespace

RecordedDraw RecordDraw(const DrawRecordInput& input)
{
  State& s = s_state;
  if (!s.recording)
    return RecordedDraw::None;
  Frame& frame = *s.recording_frame;
  // A frame that will not be replayed is not recorded further; nothing is drawn without a pipeline.
  if (frame.unsafe != UnsafeReason::None || !input.pipeline)
    return RecordedDraw::None;
  // A batch cut where the game's draw goes on: one draw, as in the frames where it is not cut, so
  // that it pairs with them.
  if (input.continued && ContinueLastDraw(frame, input))
    return RecordedDraw::Continued;
  if (frame.draws.size() >= MAX_RECORDED_DRAWS)
  {
    MarkUnsafe(frame, UnsafeReason::TooManyDraws);
    return RecordedDraw::None;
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
  draw.scope = InterpolationScopes::Current();
  frame.scoped_draws += draw.scope.kind != InterpolationScopes::Kind::None ? 1 : 0;
  draw.pipeline = input.pipeline;
  draw.draw_index = input.draw_index;
  draw.lines_or_points = input.lines_or_points;
  draw.tex_gens = static_cast<u8>(std::min<u32>(xfmem.numTexGen.numTexGens, 8));
  draw.base_vertex = input.base_vertex;
  draw.base_index = input.base_index;
  draw.num_indices = input.num_indices;
  draw.vertex_stride = input.vertex_stride;
  draw.piece_vertices = input.vertex_count;
  draw.constants = addresses;
  draw.vs_block = static_cast<u32>(frame.vs_blocks.size() - 1);
  draw.units_per_meter = geometry_shader_manager.vr_draw_units_per_meter;
  draw.gs = geometry_shader_manager.constants;
  // Only the scene drawn from the game camera blends (Aurora: perspective draws); 2D, the
  // virtual screen and head-locked content keep the game's frame, as EFB effects do.
  const float route = draw.gs.stereoparams[3];
  draw.interpolable = route > 0.5f && route < 1.5f;
  draw.skybox = draw.gs.stereoparams[2] < 0.5f;
  {
    const VSBlock& block = frame.vs_blocks[draw.vs_block];
    const bool orthographic = block.projection[3][3] != 0.0f;
    draw.native_orthographic = orthographic && (s.desktop ? !input.overlay : route == 0.0f);
  }
  if (s.desktop)
  {
    // On a monitor there are no VR routes: the scene is what the game draws in perspective
    // (Aurora's rule) and the overrides do not put on a screen (Sonic Heroes' HUD is in
    // perspective), and no skybox verdict. Perspective by the projection the draw's vertex block
    // holds: its last row is (0, 0, -1, 0), an orthographic one (0, 0, 0, 1).
    const VSBlock& block = frame.vs_blocks[draw.vs_block];
    draw.interpolable =
        block.projection[3][2] != 0.0f && block.projection[3][3] == 0.0f && !input.overlay;
    draw.skybox = false;
  }
  draw.combined_id = input.identity.combined;
  draw.geometry_id = input.identity.geometry;
  draw.stable_id = input.identity.stable;
  draw.first_batch_stable_id = input.identity.stable;
  draw.family_id = input.identity.family;
  draw.shape_id = input.identity.shape;
  draw.mesh_id = input.identity.mesh;
  draw.form_id = input.identity.form;
  draw.rows_mask = input.identity.rows_mask;
  const VSBlock& vs = frame.vs_blocks[draw.vs_block];
  for (size_t r = 0; r < 3; ++r)
  {
    for (size_t c = 0; c < 4; ++c)
      draw.transform[r * 4 + c] = vs.posnormalmatrix[r][c];
  }
  draw.match_transform = draw.transform;
  CopyViewSpaceVertices(frame, draw, input);
  CopyRewrittenVertices(frame, draw, input, true);
  BatchVertices batch(input);
  CopyModelPositions(frame, draw, input, batch, true);
  MeasureModelBox(frame, draw, input, batch, true);
  // After the two that copy the batch: it reads their copy.
  if (draw.interpolable)
    draw.proxy_scale = NearCameraProxy(draw, input, batch);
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
  return RecordedDraw::New;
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
                       bool is_depth, const AbstractTexture& destination, u32 address,
                       bool uses_coverage)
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
  copy.address = address;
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

// ---- Seals and replay requests ----

namespace
{
// The sealed frame's blend window on the game's own timeline (PlaybackClock): its seal interval in
// whole VI fields (one for a 60 fps game, two at 30 fps), so the seals' jitter does not move it.
void BeginScene(State& s, u64 seal_us, bool continuous)
{
  const double field_rate = Core::System::GetInstance().GetVideoInterface().GetTargetRefreshRate();
  const u64 field_ns = static_cast<u64>(1e9 / (field_rate > 1.0 ? field_rate : 60000.0 / 1001.0));
  u64 interval_ns = field_ns;
  if (continuous && s.scene_seal_us != 0 && seal_us > s.scene_seal_us)
  {
    const double fields =
        static_cast<double>(seal_us - s.scene_seal_us) * 1000.0 / static_cast<double>(field_ns);
    interval_ns = field_ns * static_cast<u64>(std::clamp<double>(std::round(fields), 1.0, 8.0));
  }
  // Scene time starts at a second, so that it is never 0 (none).
  s.scene_ns = s.scene_ns == 0 ? 1'000'000'000 : s.scene_ns + interval_ns;
  s.scene_seal_us = seal_us;
  s.clock.BeginScene(s.scene_ns, interval_ns, seal_us * 1000, continuous);
}

// The sealed frame's match is done: its results into the clock and the stats (the video thread).
void CompleteMatch()
{
  State& s = s_state;
  if (!s.match_pending || s.matcher.IsBusy())
    return;
  s.match_pending = false;
  const Frame& frame = *s.sealed_frame;
  Stats& st = s.stats;
  if (!frame.continuous)
    ++st.camera_cuts;
  st.match_us += static_cast<double>(s.match_duration_us);
  s.overload_window_match_us += s.match_duration_us;
  BeginScene(s, s.match_seal_us, frame.continuous);
  st.matched += frame.matched;
  st.blended += frame.blended;
  st.wrap_cuts += frame.wrap_cuts;
  st.viewport_cuts += frame.viewport_cuts;
  st.cameras += frame.cameras.size();
  st.vertex_blended += frame.vertex_blended;
  st.followers += frame.followers;
  st.vertex_turns += frame.vertex_turns;
  st.left_splits += frame.left_splits;
  st.pivots += frame.pivots;
  st.shape_changes += frame.shape_changes;
  st.scoped_draws += frame.scoped_draws;
  st.scope_points += frame.points.size();
  st.scopes_unbalanced += frame.scopes_unbalanced;
  st.named += frame.named;
  st.reordered += frame.reordered;
  st.anchors += frame.anchors;
  st.anchors_moved += frame.anchors_moved;
  st.named_paired += frame.named_paired;
  st.state_changes += frame.state_changes;
  st.characters += frame.characters;
  st.character_parts += frame.character_parts;
  st.character_pairs += frame.character_pairs;
  st.character_unplaced += frame.character_unplaced;
  st.character_steps += frame.character_steps;
  st.layers += frame.layers;
  st.settled_layers += frame.settled_layers;
  st.sprite_meshes += frame.sprite_meshes;
  st.meshes_followed += frame.meshes_followed;
  st.rewritten += frame.rewritten;
  st.rewritten_meshes += frame.rewritten_meshes_blended;
  s.rewritten_meshes = frame.rewritten_meshes;
  st.jumps += frame.jumps;
  st.every_other_frame += frame.every_other_frame;
  st.mapped += frame.mapped;
  st.split_pieces += frame.split_pieces;
  st.detail_switches += frame.detail_switches;
  st.camera_locked += frame.camera_locked;
  st.turned_onto_itself += frame.turned_onto_itself;
  st.camera_groups += frame.camera_groups;
  st.camera_few += frame.camera_few;
  st.camera_far += frame.camera_far;
  st.camera_engine += frame.camera_engine;
  st.camera_engine_agreed += frame.camera_engine_agreed;
  st.camera_engine_differed += frame.camera_engine_differed;
  st.camera_estimate_off += frame.camera_estimate_off;
  st.camera_split += frame.camera_split;
  st.camera_split_pairs += frame.camera_split_pairs;
  st.camera_split_inliers += frame.camera_split_inliers;
  st.camera_split_runner_up += frame.camera_split_runner_up;
  st.camera_split_distance += frame.camera_split_distance;
  st.camera_split_runner_up_distance += frame.camera_split_runner_up_distance;
}

// The sealed frame's match waited for, before its frames are read or recorded over.
void WaitForMatch()
{
  State& s = s_state;
  if (!s.match_pending)
    return;
  s.matcher.Wait();
  CompleteMatch();
}

// On a monitor, whether a replay can present the window without waiting. A present first waits
// for the GPU to finish the previous one (Vulkan keeps two frames in flight), and the GPU finishes
// that one only once the display has given its swap chain image back: the video thread then sat
// idle for up to two refreshes with the GPU idle too, the game fell behind it, and the overload
// rule switched to the game's frames for 2 s (I-Ninja at 3x with V-Sync on a 120 Hz G-SYNC
// monitor: replays at its rate fill the queue whenever two land in one refresh; 85% of the
// replays' time, the game at 50 to 90%, every 20 to 60 s). So the request waits until the GPU has
// finished the previous replay, and the video thread runs the game's commands meanwhile (the GPU
// loop polls again soon: WaitsForDisplay). A request still waiting when the next refresh's comes
// shows that refresh nothing new: it counts as busy for the overload rule. Only where the present
// waits for the previous frame's GPU work (Vulkan): D3D12's DXGI queues three frames, so there it
// would only delay replays (a refresh late about once a second in I-Ninja with V-Sync, against
// once a minute without the wait).
bool DesktopPresentReady(u64 now)
{
  constexpr u64 POLL_INTERVAL_US = 100;
  State& s = s_state;
  if (s.replay_gpu_work[1] == 0 || !g_vertex_manager->PresentWaitsForPreviousFrame())
    return true;
  if (s.display_wait && now - s.display_poll_us < POLL_INTERVAL_US)
    return false;
  s.display_poll_us = now;
  if (!g_vertex_manager->IsGPUWorkDone(s.replay_gpu_work[1]))
  {
    if (!s.display_wait)
    {
      s.display_wait = true;
      s.display_wait_tick_ns = s.pacer.GetTickNs();
      ++s.stats.display_waits;
    }
    return false;
  }
  if (s.display_wait)
  {
    s.display_wait = false;
    if (s.pacer.GetTickNs() != s.display_wait_tick_ns)
    {
      ++s.stats.display_late;
      ++s.overload_window_busy;
    }
  }
  return true;
}

// A request answered with a replay of the sealed frame, when one can be drawn (can_replay) and
// the GPU has drawn the replay before the last (State::replay_gpu_work).
void ServeReplay(ReplayKind kind, const OpenXRManager::ReplayRequest* request, bool can_replay)
{
  State& s = s_state;
  Stats& st = s.stats;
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
    if (EncodeReplay(*s.sealed_frame, kind, request))
    {
      s.replay_gpu_work = {s.replay_gpu_work[1], g_vertex_manager->GetLastSubmittedGPUWork()};
      const u64 replay_us = Common::Timer::NowUs() - start_us;
      s.overload_window_replay_us += replay_us;
      const double encode_us = static_cast<double>(replay_us);
      ++st.replays;
      Core::System::GetInstance().GetPerfMetrics().CountInterpolatedFrame();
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
}

// ---- Diagnostics ----

const char* ScopeKindName(InterpolationScopes::Kind kind)
{
  switch (kind)
  {
  case InterpolationScopes::Kind::Object:
    return "object";
  case InterpolationScopes::Kind::Player:
    return "player";
  case InterpolationScopes::Kind::Anchor:
    return "anchor";
  case InterpolationScopes::Kind::None:
    break;
  }
  return "none";
}

// One draw's line: its blend and the rule that decided it, its partner, its camera, what it is,
// where it is (view space) and its identities.
std::string DescribeDraw(const Frame& frame, const RetainedDraw& d)
{
  const char* note = NOTE_NAMES[static_cast<size_t>(d.note)];
  if (d.note == Note::None)
  {
    note = !d.interpolable  ? NOTE_NAMES[static_cast<size_t>(Note::NotInterpolable)] :
           frame.continuous ? "-" :
                              "no previous frame to pair with";
  }
  std::string text = fmt::format("{:<8} {}", BLEND_NAMES[static_cast<size_t>(d.blend)], note);
  if (d.partner >= 0)
  {
    text += fmt::format(" | partner #{} by {}", d.partner_draw_index,
                        PAIRED_BY_NAMES[static_cast<size_t>(d.paired_by)]);
  }
  if (d.camera >= 0)
    text += fmt::format(" | camera {}", d.camera);
  if (IsViewSpaceMesh(d))
  {
    text += fmt::format(" | view-space mesh of {} vertices{}", d.vertex_count,
                        d.cpu_vertices.empty() ? " (not copied)" : "");
  }
  else if (d.rows_mask != 0)
  {
    text += fmt::format(" | palette of {} matrices", std::popcount(d.rows_mask));
  }
  else if (!d.rewritten_vertices.empty())
  {
    text += fmt::format(" | rewritten mesh of {} vertices (copied)", d.vertex_count);
  }
  if (d.sprites)
    text += " | particles";
  if (d.lines_or_points)
    text += " | lines or points";
  if (d.texture_pass)
    text += " | texture pass";
  if (d.pass != 0)
    text += fmt::format(" | pass of copy {:08x}", d.pass & ~1u);
  if (d.native_orthographic && !d.texture_pass)
    text += " | orthographic";
  if (d.skybox)
    text += " | skybox";
  if (d.proxy_scale > 0.0f)
    text += fmt::format(" | near-camera proxy x{:.3f}", d.proxy_scale);
  if (d.scope.kind != InterpolationScopes::Kind::None)
  {
    text += fmt::format(" | scope {} {:08x} owner {:08x} part {}", ScopeKindName(d.scope.kind),
                        d.scope.id, d.scope.owner, d.scope.part);
  }
  if (!d.pieces.empty())
    text += fmt::format(" | {} pieces", d.pieces.size() + 1);
  const Affine& at = d.cpu_vertices.empty() ? d.transform : d.match_transform;
  text += fmt::format(" | at ({:.2f}, {:.2f}, {:.2f})", at[3], at[7], at[11]);
  text +=
      fmt::format(" | ids combined {:016x} geometry {:016x} stable {:016x} family {:016x} "
                  "shape {:016x} mesh {:016x}",
                  d.combined_id, d.geometry_id, d.stable_id, d.family_id, d.shape_id, d.mesh_id);
  return text;
}

// The frame: whether it was paired, its cameras, and how many draws each rule decided.
std::string DescribeFrame(const Frame& frame)
{
  const size_t interpolable =
      std::ranges::count_if(frame.draws, [](const RetainedDraw& d) { return d.interpolable; });
  std::string text = fmt::format(
      "Frame {}: {} draws ({} interpolable, {} paired, {} placed by their pair), {} clears, {} EFB "
      "copies.\n",
      frame.sequence, frame.draws.size(), interpolable, frame.matched, frame.blended,
      frame.clears.size(), frame.copies.size());
  if (frame.unsafe != UnsafeReason::None)
  {
    text += fmt::format("Not replayable: {} (its draws after that were not recorded).\n",
                        GetUnsafeReasonName(frame.unsafe));
  }
  else if (frame.cut)
  {
    text += "The camera cut: the frame is drawn as it is.\n";
  }
  else if (!frame.continuous)
  {
    text += "Not paired with the previous frame (none replayable just before it).\n";
  }
  text += fmt::format("Viewport groups {}, cameras found {} (game camera {}: estimate agreed {}, "
                      "differed {}; estimate off {}, few pairs {}, split {}, far {}).\n",
                      frame.camera_groups, frame.cameras.size(), frame.camera_engine,
                      frame.camera_engine_agreed, frame.camera_engine_differed,
                      frame.camera_estimate_off, frame.camera_few, frame.camera_split,
                      frame.camera_far);
  for (size_t i = 0; i < frame.cameras.size(); ++i)
  {
    // At weight 0: the previous frame's camera in this frame's view space (at 1, identity).
    const Affine step = frame.cameras[i].Evaluate(0.0f);
    const float cosine = std::clamp((step[0] + step[5] + step[10] - 1.0f) * 0.5f, -1.0f, 1.0f);
    text += fmt::format(
        "  camera {}: the previous frame's at ({:.3f}, {:.3f}, {:.3f}), turned {:.2f} deg\n", i,
        step[3], step[7], step[11], std::acos(cosine) * 180.0f / std::numbers::pi_v<float>);
  }
  text += fmt::format(
      "Rules: vertex blends {}, turned {}, followers {}, layers {} (settled {}), shape changed {}, "
      "reordered {}, jumps {}, every other frame {}, wrap cuts {}, viewport cuts {}, same matrix "
      "{}, split pieces {}, detail switches {}, camera-locked {}, turned onto itself {}, pivots "
      "{}, texture passes {}, "
      "keyed passes {}, named "
      "{} (paired within {}), characters "
      "{} (parts {}, steps {}), anchors {} (moved {}), particles {}, meshes moved with a draw {}, "
      "rewritten pieces {}, rewritten meshes {} ({} vertices copied), pieces {}.\n",
      frame.vertex_blended, frame.vertex_turns, frame.followers, frame.layers, frame.settled_layers,
      frame.shape_changes, frame.reordered, frame.jumps, frame.every_other_frame, frame.wrap_cuts,
      frame.viewport_cuts, frame.mapped, frame.split_pieces, frame.detail_switches,
      frame.camera_locked, frame.turned_onto_itself, frame.pivots, frame.texture_passes,
      frame.keyed_passes, frame.named, frame.named_paired, frame.characters, frame.character_parts,
      frame.character_steps, frame.anchors, frame.anchors_moved, frame.sprite_meshes,
      frame.meshes_followed, frame.rewritten, frame.rewritten_meshes_blended,
      frame.copied_rewritten_vertices, frame.pieces);
  std::array<u32, static_cast<size_t>(Note::Count)> notes{};
  for (const RetainedDraw& d : frame.draws)
    ++notes[static_cast<size_t>(d.note)];
  text += "Draws by rule:";
  for (size_t i = 1; i < notes.size(); ++i)
  {
    if (notes[i] != 0)
      text += fmt::format(" {}={}", NOTE_NAMES[i], notes[i]);
  }
  text += "\n";
  return text;
}

// The diagnostics of the sealed frame, its match done: its draws, its pictures ("previous" with
// include_previous), then the replays at the weights asked for, read back.
std::shared_ptr<FrameDiagnostics> DrawDiagnostics(const DiagnosticsRequest& request,
                                                  bool include_previous)
{
  State& s = s_state;
  const Frame& frame = *s.sealed_frame;
  auto diagnostics = std::make_shared<FrameDiagnostics>();
  diagnostics->sequence = frame.sequence;
  diagnostics->blended = s.sealed_valid && frame.continuous;
  diagnostics->summary = DescribeFrame(frame);
  if (request.draws)
  {
    diagnostics->draws.reserve(frame.draws.size());
    for (const RetainedDraw& d : frame.draws)
    {
      const u32 last = d.pieces.empty() ? d.draw_index : d.pieces.back().draw_index;
      diagnostics->draws.push_back(
          {.first_index = d.draw_index, .last_index = last, .text = DescribeDraw(frame, d)});
    }
  }
  if (!request.images)
    return diagnostics;

  const auto add = [&](const std::string& name, float weight, const AbstractTexture& texture,
                       const MathUtil::Rectangle<int>& rect) {
    AgentCapture::EyeCapture eyes =
        AgentCapture::ReadTextureImages(texture, rect, request.max_width, true, request.right_eye);
    if (!eyes.error.empty() && diagnostics->error.empty())
      diagnostics->error = fmt::format("{}: {}", name, eyes.error);
    for (AgentCapture::EyeImage& eye : eyes.images)
    {
      diagnostics->images.push_back({.name = name,
                                     .weight = weight,
                                     .layer = eye.layer,
                                     .width = eye.width,
                                     .height = eye.height,
                                     .rgb = std::move(eye.rgb)});
    }
  };
  MathUtil::Rectangle<int> shown =
      g_presenter ? g_presenter->GetCurrentXFBRect() : MathUtil::Rectangle<int>{};
  const auto rect_of = [&shown](const AbstractTexture& texture) {
    MathUtil::Rectangle<int> rect = shown;
    if (rect.GetWidth() <= 0 || rect.GetHeight() <= 0 ||
        rect.right > static_cast<int>(texture.GetWidth()) ||
        rect.bottom > static_cast<int>(texture.GetHeight()))
    {
      rect = texture.GetRect();
    }
    return rect;
  };
  if (include_previous && frame.previous_xfb_entry && frame.previous_xfb_entry->texture)
  {
    const AbstractTexture& previous = *frame.previous_xfb_entry->texture;
    add("previous", 0.0f, previous, rect_of(previous));
  }
  if (frame.xfb && frame.xfb->entry && frame.xfb->entry->texture && !request.draw_id_frame)
  {
    const AbstractTexture& game = *frame.xfb->entry->texture;
    add("game", 1.0f, game, rect_of(game));
  }
  if (!s.sealed_valid)
  {
    if (diagnostics->error.empty())
      diagnostics->error = "The frame cannot be drawn again: no replays.";
    return diagnostics;
  }
  if (request.replays_only_when_blended && !frame.continuous)
    return diagnostics;
  const ReplayKind kind = s.desktop   ? ReplayKind::Desktop :
                          s.self_test ? ReplayKind::SelfTest :
                                        ReplayKind::Headset;
  std::vector<float> weights = request.weights;
  if (request.replay_frame)
    weights.push_back(1.0f);
  for (const float weight : weights)
  {
    const std::string name = weight >= 1.0f ? "frame" : fmt::format("w{:.2f}", weight);
    const DiagnosticReplay replay{
        .weight = weight,
        .read = [&](const AbstractTexture& xfb, const MathUtil::Rectangle<int>& rect) {
          add(name, weight, xfb, rect);
        }};
    if (!EncodeReplay(frame, kind, nullptr, &replay) && diagnostics->error.empty())
      diagnostics->error = fmt::format("The replay at weight {:.2f} could not be drawn.", weight);
  }
  return diagnostics;
}

// The diagnostics asked for (RequestDiagnostics) of the sealed frame, published.
void ServeDiagnostics()
{
  State& s = s_state;
  s.diagnostics_ready = false;
  std::shared_ptr<FrameDiagnostics> diagnostics = DrawDiagnostics(s.diagnostics, true);
  diagnostics->id = s.sealed_frame->diagnostics_id;
  s.diagnostics_id = 0;
  INFO_LOG_FMT(OPENXR, "VR frame interpolation: diagnostics of frame {} ({} draws, {} images).",
               diagnostics->sequence, diagnostics->draws.size(), diagnostics->images.size());
  PublishDiagnostics(std::move(diagnostics));
}

// The sealed frame's diagnostics for the sequence, given to its sink.
void ServeSequenceFrame()
{
  State& s = s_state;
  s.sequence_ready = false;
  const SequenceSetup* const sequence = CurrentSequence();
  if (!sequence)
    return;
  // Kept alive while the sink runs, whatever Start/StopDiagnosticsSequence do meanwhile.
  const std::shared_ptr<const SequenceSetup> keep = s.sequence_setup;
  const u64 number = s.sealed_frame->sequence;
  const bool include_previous = s.sequence_last_given == 0 || s.sequence_last_given + 1 != number;
  std::shared_ptr<FrameDiagnostics> diagnostics =
      DrawDiagnostics(sequence->request, include_previous);
  diagnostics->id = number;
  s.sequence_last_given = number;
  if (sequence->sink)
    sequence->sink(std::move(diagnostics));
}
}  // namespace

void Seal(bool ends_frame)
{
  State& s = s_state;
  if (!ends_frame)
  {
    // The frame's draws so far stay, with the clears between its passes; the copy that ends it
    // is the one replays make again.
    if (s.recording)
    {
      s.recording_frame->xfb.reset();
      s.recording_frame->xfb_copies = 0;
    }
    return;
  }
  // The scopes of the frame copied end with it: their points are taken whatever becomes of it.
  InterpolationScopes::EndFrame();
  std::vector<InterpolationScopes::Point> scope_points = InterpolationScopes::TakePoints();
  const u32 scopes_unbalanced = InterpolationScopes::TakeUnbalanced();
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
  {
    MarkUnsafe(frame, UnsafeReason::NoXFBCopy);
  }
  else if (frame.xfb_copies > 1 || now - s.last_seal_us < MIN_SEAL_INTERVAL_US)
  {
    MarkUnsafe(frame, UnsafeReason::MultipleXFBCopies);
    if (now - s.fast_frames_window_start_us > FAST_FRAMES_WINDOW_US)
    {
      s.fast_frames_window_start_us = now;
      s.fast_frames_seals = 0;
    }
    if (++s.fast_frames_seals >= FAST_FRAMES_SEALS)
    {
      if (now >= s.fast_frames_until_us)
      {
        INFO_LOG_FMT(OPENXR,
                     "VR frame interpolation: the game draws {} pictures in {} ms: its own "
                     "frames until it slows down.",
                     s.fast_frames_seals, (now - s.fast_frames_window_start_us) / 1000);
      }
      s.fast_frames_until_us = now + FAST_FRAMES_HOLD_US;
    }
  }
  {
    Stats& st = s.stats;
    const double interval = static_cast<double>(now - s.last_seal_us);
    st.seal_interval_min = std::min(st.seal_interval_min, interval);
    st.seal_interval_max = std::max(st.seal_interval_max, interval);
  }
  s.last_seal_us = now;
  frame.rig = g_openxr ? g_openxr->CaptureRigSnapshot() : OpenXRManager::RigSnapshot{};
  if (g_openxr)
    frame.rendered_views = g_openxr->GetRenderedEyeViews();
  frame.sequence = ++s.sequence;
  frame.engine_views = InterpolationCameraSource::GetRecent();
  frame.engine_cuts = InterpolationCameraSource::GetCutRule();
  frame.points = std::move(scope_points);
  frame.scopes_unbalanced = scopes_unbalanced;
  MarkTexturePasses(frame);
  // The frame sealed before: its match done (long ago, normally) before it is read again.
  WaitForMatch();

  Stats& st = s.stats;
  ++st.sealed;
  st.draws = frame.draws.size();
  st.clears = frame.clears.size();
  st.interpolable +=
      std::ranges::count_if(frame.draws, [](const RetainedDraw& d) { return d.interpolable; });
  st.texture_passes += frame.texture_passes;
  st.keyed_passes += frame.keyed_passes;
  st.pieces += frame.pieces;
  if (frame.unsafe != UnsafeReason::None)
  {
    ++st.unsafe;
    ++st.unsafe_reasons[static_cast<size_t>(frame.unsafe)];
  }

  // Blends from the frame sealed just before, when both can be drawn again.
  const bool match = frame.unsafe == UnsafeReason::None && s.sealed_valid &&
                     s.sealed_frame->sequence + 1 == frame.sequence;
  // The frame becomes the one replays draw; the one before is released (its GPU data: the match
  // reads the CPU copies).
  if (frame.unsafe == UnsafeReason::None)
    g_vertex_manager->SealRetainedFrame();
  else
    g_vertex_manager->ClearRetainedFrames();
  // A sequence's frame the game did not run long enough to draw: drawn now, before it goes (its
  // match is done: WaitForMatch above; replays restore the game's state, as between chunks).
  if (s.sequence_ready)
    ServeSequenceFrame();
  // Diagnostics the game did not run long enough to draw (ServiceReplayRequest runs between FIFO
  // chunks): the frame goes now.
  if (s.diagnostics_ready)
  {
    AbandonDiagnostics("The next frame was sealed before the diagnostics were drawn (the game "
                       "paused or stepped right after the frame).");
  }
  Frame* const previous = s.sealed_frame;
  s.sealed_frame = s.recording_frame;
  s.recording_frame = s.previous_frame;
  s.previous_frame = previous;
  s.sealed_valid = frame.unsafe == UnsafeReason::None;
  if (match)
  {
    // On the worker; the replays wait for it (ServiceReplayRequest). The world scale is read
    // here: the video thread owns it.
    const MatchOptions options{
        .upm = g_openxr ? g_openxr->GetEffectiveUnitsPerMeter() : g_ActiveConfig.vr_units_per_meter,
        .camera_estimate = g_ActiveConfig.vr_frame_interpolation_camera_estimate,
        .vertex_blends = g_ActiveConfig.vr_frame_interpolation_vertex_blends,
        .log = g_ActiveConfig.vr_frame_interpolation_log};
    s.match_pending = true;
    s.match_seal_us = now;
    Frame* const sealed = &frame;
    s.matcher.Run([sealed, previous, options] {
      const u64 start = Common::Timer::NowUs();
      sealed->continuous = MatchWithPrevious(*sealed, *previous, options);
      s_state.match_duration_us = Common::Timer::NowUs() - start;
      // A request that came during the match waits in the mailbox: the GPU loop may be asleep
      // until the game's next commands (a 30 fps game's video thread idles most of the time;
      // a quarter of the replays were late).
      Core::System::GetInstance().GetFifo().WakeGpuThread();
    });
  }
  else
  {
    frame.continuous = false;
    BeginScene(s, now, false);
  }
  // The frame diagnostics were asked for: drawn once its match is done.
  if (frame.diagnostics_id != 0 && frame.diagnostics_id == s.diagnostics_id)
    s.diagnostics_ready = true;
  if (frame.in_sequence)
    s.sequence_ready = true;
  s_sealed_frames.fetch_add(1, std::memory_order_release);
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
  // The scopes open belong to the stream dropped (a state load clears the FIFO).
  InterpolationScopes::Reset();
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
  return s_state.self_test_pending || s_state.diagnostics_ready || s_state.sequence_ready ||
         (s_state.desktop && s_state.pacer.HasRequest()) ||
         (g_openxr && g_openxr->HasPendingReplayRequest());
}

bool WaitsForDisplay()
{
  return s_state.desktop && s_state.display_wait && s_state.pacer.HasRequest();
}

bool IsActive()
{
  return s_state.active;
}

u64 GetSealedFrames()
{
  return s_sealed_frames.load(std::memory_order_acquire);
}

void ServiceReplayRequest()
{
  State& s = s_state;
  // The sealed frame's match still running: the request stays in the mailbox for the next poll
  // (between FIFO chunks), and takes the views of the headset frames that come meanwhile.
  CompleteMatch();
  if (s.match_pending)
    return;
  if (s.diagnostics_ready) [[unlikely]]
    ServeDiagnostics();
  if (s.sequence_ready) [[unlikely]]
    ServeSequenceFrame();
  if (s.self_test_pending) [[unlikely]]
  {
    s.self_test_pending = false;
    if (s.active && s.self_test && s.sealed_valid)
    {
      if (EncodeReplay(*s.sealed_frame, ReplayKind::SelfTest, nullptr))
        ++s.stats.replays;
      else
        ++s.stats.replays_failed;
    }
  }
  // On a monitor: the pacer's request. Not during a backoff: the game's present shows the window.
  // A replay waits for the display to show the previous one (DesktopPresentReady).
  if (s.desktop && s.pacer.HasRequest())
  {
    const u64 now = Common::Timer::NowUs();
    const bool can_replay = s.active && s.sealed_valid && s.emulation_running &&
                            now >= s.backoff_until_us && now >= s.fast_frames_until_us;
    if (!can_replay)
      s.display_wait = false;
    if (!can_replay || DesktopPresentReady(now))
    {
      s.pacer.TakeRequest();
      ServeReplay(ReplayKind::Desktop, nullptr, can_replay);
    }
  }
  if (!g_openxr || !g_openxr->HasPendingReplayRequest())
    return;
  const std::optional<OpenXRManager::ReplayRequest> request = g_openxr->TakeReplayRequest();
  if (!request)
    return;

  const bool can_replay = s.active && !s.desktop && s.sealed_valid && s.emulation_running &&
                          g_openxr->IsSessionRunning() && g_openxr->GetSwapchain() &&
                          request->swapchain_generation == g_openxr->GetSwapchainGeneration();
  ServeReplay(ReplayKind::Headset, &*request, can_replay);
  g_openxr->AnswerReplayRequest(request->serial);
}

bool ReplacesWindowPresent()
{
  const State& s = s_state;
  const u64 now = Common::Timer::NowUs();
  return s.active && s.desktop && s.sealed_valid && s.emulation_running &&
         now >= s.backoff_until_us && now >= s.fast_frames_until_us;
}

bool ReplacesNativePublish()
{
  const State& s = s_state;
  return s.active && !s.self_test && s.sealed_valid && s.emulation_running &&
         Common::Timer::NowUs() >= s.backoff_until_us && g_openxr && g_openxr->IsReplayAvailable();
}

void Shutdown()
{
  State& s = s_state;
  s.recording = false;
  ResetFrames();
  {
    std::lock_guard lock(s_published_mutex);
    s_status = "not started";
    s_stats_windows.clear();
  }
  s.matcher.Stop();
  s.pacer.Stop();
  s.desktop = false;
  s.targets.Reset();
  s.active = false;
  Core::System::GetInstance().GetPerfMetrics().SetFrameInterpolationActive(false);
  s.inactive_reason = nullptr;
  s.self_test = false;
  s.self_test_pending = false;
  s.emulation_running = true;
  s.clock.Reset();
  s.scene_ns = 0;
  s.scene_seal_us = 0;
  s.unstable_families.clear();
  s.family_changes.clear();
  s.camera_travel.clear();
  s.rewritten_meshes.clear();
  s.uncopied_pieces.clear();
  s.stats = {};
  // The next video backend's fences start again: a marker of this one would never complete.
  s.replay_gpu_work = {};
  s.display_wait = false;
  s.backoff_until_us = 0;
  s.backoff_us = 0;
  s.speed_without_replays = -1.0;
  s.speed_settles_us = 0;
  s.overload_window_start_us = 0;
  s.overload_window_requests = 0;
  s.overload_window_busy = 0;
  s.overload_window_replay_us = 0;
  s.overload_window_match_us = 0;
}

const DrawDiagnostic* FrameDiagnostics::FindDraw(u32 index) const
{
  const auto it = std::ranges::find_if(draws, [index](const DrawDiagnostic& d) {
    return index >= d.first_index && index <= d.last_index;
  });
  return it != draws.end() ? &*it : nullptr;
}

void RequestDiagnostics(u64 id, const DiagnosticsRequest& request)
{
  State& s = s_state;
  if (!s.active)
  {
    PublishDiagnosticsError(id, fmt::format("Frame interpolation is inactive ({}).",
                                            s.inactive_reason ? s.inactive_reason : "off"));
    return;
  }
  if (!s.recording)
  {
    PublishDiagnosticsError(id, "Frame interpolation records from the next frame on (it just "
                                "started, or a state was loaded).");
    return;
  }
  AbandonDiagnostics("Replaced by a newer request.");
  s.diagnostics = request;
  s.diagnostics_id = id;
  s.recording_frame->diagnostics_id = id;
}

std::shared_ptr<const FrameDiagnostics> GetLastDiagnostics()
{
  std::lock_guard lock(s_published_mutex);
  return s_published_diagnostics;
}

void StartDiagnosticsSequence(const DiagnosticsRequest& request, DiagnosticsSink sink)
{
  std::lock_guard lock(s_sequence_mutex);
  s_sequence_setup = std::make_shared<const SequenceSetup>(SequenceSetup{request, std::move(sink)});
  s_sequence_generation.fetch_add(1, std::memory_order_release);
}

void StopDiagnosticsSequence()
{
  std::lock_guard lock(s_sequence_mutex);
  s_sequence_setup.reset();
  s_sequence_generation.fetch_add(1, std::memory_order_release);
}

std::string GetStatusText()
{
  std::lock_guard lock(s_published_mutex);
  std::string text = fmt::format("Frame interpolation: {}.\n", s_status);
  if (!s_stats_windows.empty())
    text += "Last seconds (XRInterp, oldest first):\n";
  for (const std::string& window : s_stats_windows)
    text += fmt::format("  {}\n", window);
  return text;
}
}  // namespace VR::FrameInterpolation
