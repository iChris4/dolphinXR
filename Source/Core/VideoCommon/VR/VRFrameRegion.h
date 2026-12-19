// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// VR display frame region + viewport classifier (Hydra's g_final_screen_region /
// SetViewportType, adapted to the OpenXR architecture).
//
// The authoritative "displayed frame" is the EFB->XFB copy source rectangle — the region
// of the EFB that is actually scanned out to the TV. A full-width EFB *clear* is NOT a
// reliable source: many games clear more lines than they display (Mario Galaxy), while
// Metroid Prime Trilogy really does display 480 lines but renders the scene into 448.
//
// Everything here runs on the video thread only (FIFO order), so plain statics are safe.

#pragma once

#include <array>
#include <optional>

#include "Common/CommonTypes.h"
#include "Common/MathUtil.h"

struct Viewport;
enum class LogicOp : u32;

namespace VR
{
struct VRFrameRegion
{
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;
  bool valid = false;
};

// The game's scissor rectangle in raw bpmem coordinates: offset by the scissor offset like the
// viewport, bottom-right corner inclusive.
struct VRScissor
{
  int left = 0;
  int top = 0;
  int right = 0;
  int bottom = 0;
};

// The current bpmem scissor.
VRScissor GetVRScissor();

// Hydra-style viewport classification, measured against the latched frame region.
enum class VRViewportClass
{
  MainScene,        // viewport == frame region (or region unknown — preserve behavior)
  Letterboxed,      // full-width but not full-height (cinematic bars, Trilogy 448-in-480)
  SplitScreen,      // multiplayer half/quadrant viewport
  HudElement,       // small / off-center sub-viewport (e.g. MKDD character select panes)
  RenderToTexture,  // square edge-anchored render target (shadow/env maps), or a pane the game
                    // copies to a texture
  Offscreen,        // outside the displayed frame region
  DisplacedScene,   // frame-sized viewport and scissor moved off the frame together by more
                    // than 10% (PSO pans the scene aside under its menus): still the
                    // head-tracked main scene
};

// Called from BPStructs for every EFB->XFB copy (srcRect in native EFB coordinates,
// already clamped to the EFB). Multi-strip copies within one frame are unioned; the
// completed union is committed when the next frame's first copy arrives, so consumers
// see the PREVIOUS completed frame's display region (same latency as Hydra's
// g_final_screen_region, updated at Swap).
void NotifyVRXFBCopyRegion(int left, int top, int right, int bottom);

// Called from BPStructs for every EFB->texture copy (srcRect in native EFB coordinates). The
// classifier reads the copies of the last four completed frames (a frame's first XFB copy
// completes it): a pane the game copied whole is a render target.
void NotifyVRTextureCopyRegion(int left, int top, int right, int bottom);

// Previous completed frame's display region. Not valid until two XFB copies were seen.
VRFrameRegion GetVRFrameRegion();

// Forget everything (new game boot).
void ResetVRFrameRegion();

// Frames the headset shows on the flat panel: XFBs the game composes in RAM from pieces of its
// copies (Rogue Leader's title screen and menus), which carry no eye images. Their draws are drawn
// as the console draws them, without the head-tracked projection, the virtual screen, the VR
// viewport and scissor changes or the head-cone culling: the panel shows the game's own picture.
// The Presenter sets it while it shows such frames. Video thread.
void SetVRNativeFrames(bool native);
bool IsVRNativeFrames();

// Classify a draw's viewport against the latched frame region. x_off/y_off are the
// doubled scissor offsets (scissorOffset << 1), matching BPFunctions conventions; the
// scissor tells a scene panned with the scissor offset from a viewport moved inside it.
// Returns MainScene when the frame region is unknown so all callers fall back to
// current behavior.
VRViewportClass ClassifyVRViewport(const Viewport& viewport, const VRScissor& scissor, int x_off,
                                   int y_off);

// Record a real perspective draw which can describe the composed scene's EFB extent.
// At the XFB-copy boundary the most frequently drawn full-width region is used as the
// presentation source. This deliberately records the game's unmodified viewport: EFB
// effects continue to see the exact layout the game rendered.
void ObserveVRPerspectiveViewport(const Viewport& viewport, const VRScissor& scissor, int x_off,
                                  int y_off);

// Record a draw projected for the headset (a 3D draw in stereo, a 2D one on the virtual screen; not
// one drawn as the console draws it): the eye images fill its viewport. When the frame's single XFB
// copy takes only part of that viewport (Rogue Leader copies 450 of its 480 lines, and 304 in its
// intro), the VR presentation copy takes all of it (ConsumeVRPresentationSourceRegion).
void ObserveVRCanvasViewport(const Viewport& viewport, const VRScissor& scissor, int x_off,
                             int y_off, bool perspective);

// Select and consume the scene extent accumulated since the previous XFB copy. Returns
// true only when the VR presentation copy should sample a different vertical EFB region
// from the game's XFB copy. The caller must still use xfb_source for the emulated RAM copy.
bool ConsumeVRPresentationSourceRegion(const VRFrameRegion& xfb_source,
                                       VRFrameRegion* presentation_source);

// Convert a pane-local NDC position to the pane's position in the full displayed frame.
// Used by both automatic small-pane routing and the explicit Screen Pane override.
std::array<float, 4> CalculateVRPaneRemap(const Viewport& viewport, int x_off, int y_off,
                                          const VRFrameRegion& frame);

// Value of an open edge in CalculateVRPaneClip's rectangle.
constexpr float VR_PANE_CLIP_OPEN = 1.0e6f;

// The game's scissor as a clip rectangle {left, right, bottom, top} in frame NDC (Y up, same
// space as CalculateVRPaneRemap's output). Screen Pane opens the raster scissor to the whole
// frame, so the VR shaders clip the pane with this instead. The scissor is in raw bpmem
// coordinates (offset by x_off/y_off, bottom-right inclusive). Edges at or beyond the frame's
// edges are left open (+-VR_PANE_CLIP_OPEN).
std::array<float, 4> CalculateVRPaneClip(int scissor_left, int scissor_top, int scissor_right,
                                         int scissor_bottom, int x_off, int y_off,
                                         const VRFrameRegion& frame);

// What an orthographic pane shows of the frame, in the same layout: its viewport cut by the game's
// scissor (CalculateVRPaneClip). The viewport clips too, unlike in a Screen Pane: the course map
// of Wii Sports Resort's golf draws the whole course, and only its pane may show.
std::array<float, 4> CalculateVRPaneRect(const Viewport& viewport, int scissor_left,
                                         int scissor_top, int scissor_right, int scissor_bottom,
                                         int x_off, int y_off, const VRFrameRegion& frame);

// A game scissor that cuts its 3D scene: a window of the viewport (a doorway's box: Perfect Dark
// draws each room through the portals it is seen by), not the whole viewport nor a plausible bar
// scissor (90 % of the viewport's width and half its height), which Remove Bars opens. In the eyes
// its EFB rectangle cut each eye's view at the wrong place: black bands that followed the head.
bool IsVRSceneScissorWindow(const Viewport& viewport, const VRScissor& scissor, int x_off,
                            int y_off);

// How a perspective draw of the 3D scene (MainScene or Letterboxed) that the game cuts with a
// window of its screen (IsVRSceneScissorWindow) is drawn in the eyes. Its EFB scissor opens to the
// viewport (BPFunctions), and:
enum class VRSceneWindow
{
  None,    // Not such a draw, or OpenGL without OpenSceneWindows: the game's EFB scissor.
  Planes,  // The shaders cut it with the planes through the game's camera and the window's edges
           // (cvr_pane_clip = CalculateVRViewportClip): what the console shows, fixed in the
           // world. Needs four clip planes: Vulkan with depth clamp, D3D.
  Open,    // Nothing but depth hides it (OpenSceneWindows): the rooms seen through doorways are
           // drawn whole, as the game sends them.
};
VRSceneWindow GetVRSceneWindow(const Viewport& viewport, const VRScissor& scissor, int x_off,
                               int y_off);

// What the console shows of an orthographic draw that the virtual screen places by its own NDC
// (the identity pane remap): its viewport's NDC square cut by the game's scissor, as {left,
// right, bottom, top} in that NDC (Y up). The virtual screen does not clip by itself: a menu's
// parts that wait beside the game's screen (Skies of Arcadia's battle results) showed beside it.
std::array<float, 4> CalculateVRViewportClip(const Viewport& viewport, int scissor_left,
                                             int scissor_top, int scissor_right, int scissor_bottom,
                                             int x_off, int y_off);

// The game's 3D view in a frame, for SceneHUDDepth: the raw projection (values 0 to 3) of the
// camera its scene is drawn with, and the viewport of those draws (centre and half extents in EFB
// pixels, the scissor offset removed; the half height is the viewport's ht, negative when Y goes
// down).
struct VRSceneView
{
  std::array<float, 4> projection{};
  float center_x = 0.0f;
  float center_y = 0.0f;
  float half_width = 0.0f;
  float half_height = 0.0f;
};

// Where a draw headed for the virtual screen goes over the 3D scene (SceneHUDDepth): on the plane
// at `depth` (game units) in the scene camera's view space. `remap` takes the draw's NDC to the
// plane's coordinates (scale x, y, offset x, y, like CalculateVRPaneRemap's: the scene's NDC plus
// the projection's offsets), `screen` holds the plane's half extents per coordinate and its depth.
// A point of the draw lands where the game's camera shows the same place of its screen, so a marker
// drawn in 2D over an object (an engine's flare, a target's frame) stays on it. nullopt for an
// unusable view.
struct VRScenePlacement
{
  std::array<float, 4> remap{};
  std::array<float, 3> screen{};
};
std::optional<VRScenePlacement> CalculateVRScenePlacement(const VRSceneView& scene,
                                                          const Viewport& viewport, int x_off,
                                                          int y_off, float depth);

// Where an orthographic draw goes in the 3D scene at the depth it writes (the Scene handling): a
// point (x, y, z) of its view space lands at the scene camera's view point
//   w = 1 / (depth[0] z + depth[1]),  (w (xy[0] x + xy[2]), w (xy[1] y + xy[3]), -w).
// w is the scene's clip W that gives the same depth: the scene's perspective writes
// z_clip / w = -p4 + p5 / w, the draw z_clip = o4 z + o5 (w = 1), so w = p5 / (o4 z + o5 + p4).
// Its NDC (o0 x + o1, o2 y + o3) then goes to the scene's NDC and plane as
// CalculateVRScenePlacement takes it, at depth w. `scene_depth` is the scene projection's
// {p4, p5}, `draw_projection` the draw's raw orthographic projection. nullopt for an unusable
// view.
struct VRSceneDepthPlacement
{
  std::array<float, 4> xy{};
  std::array<float, 2> depth{};
};
std::optional<VRSceneDepthPlacement>
CalculateVRSceneDepthPlacement(const VRSceneView& scene, const std::array<float, 2>& scene_depth,
                               const std::array<float, 6>& draw_projection,
                               const Viewport& viewport, int x_off, int y_off);

// N64 games in Wii64 and the N64 Virtual Console send the N64's clip coordinates as positions,
// with a GX projection of ones (p0 = p2 = 1, and p1 = p3 = 0 in Wii64, 1 in the Virtual Console):
// the game's own projection scale is in the view the eyes see, which looked 4/3 too tall and
// magnified against its depth. With the game's horizontal field of view (N64FOV, 4:3; Hydra's N64
// HFOV) the view is taken back to the game camera's: x = t (p0 x + p1 z), y = 3/4 t (p2 y + p3 z),
// t = tan(hfov / 2). The shaders' perspective route applies it as vp.xy * r.xy + vp.z * r.zw with
// the returned r; nullopt for another projection or without a field of view (0: off).
bool IsVRN64Projection(const std::array<float, 4>& projection);
// Whether a 3D draw used that projection since the game started (the VR menu shows N64FOV then).
void NoteVRN64Projection();
bool HasSeenVRN64Projection();
std::optional<std::array<float, 4>> CalculateVRN64ViewRemap(const std::array<float, 4>& projection,
                                                            float hfov_degrees);
// The same remap after a Scene placement (whose view point is w (x xy.x + xy.z), w (y xy.y + xy.w),
// -w): one placement that does both.
std::array<float, 4> ApplyVRN64ViewRemap(const std::array<float, 4>& placement_xy,
                                         const std::array<float, 4>& remap);
// An eye projection row (applied to the view point) for the view point the remap gives: the head
// cone's rows test what the shaders draw.
std::array<float, 4> ApplyVRN64ViewRemapToRow(const std::array<float, 4>& row,
                                              const std::array<float, 4>& remap);

// A clip rectangle {left, right, bottom, top} given after the remap `from` (scale x, y, offset x,
// y), expressed after the remap `to` instead. Open edges (VR_PANE_CLIP_OPEN) stay open.
std::array<float, 4> RemapVRPaneClip(const std::array<float, 4>& clip,
                                     const std::array<float, 4>& from,
                                     const std::array<float, 4>& to);

// Whether a draw whose vertices span `ndc_box` ({left, right, bottom, top} in its NDC, Y up) covers
// the whole displayed frame once its viewport places it and its scissor cuts it (a pixel of
// tolerance on each edge). False without a frame.
bool CoversVRFrame(const std::array<float, 4>& ndc_box, const Viewport& viewport, int scissor_left,
                   int scissor_top, int scissor_right, int scissor_bottom, int x_off, int y_off,
                   const VRFrameRegion& frame);

// Where such a draw lands in the EFB: {left, top, right, bottom} in native EFB pixels, cut by its
// scissor.
std::array<float, 4> GetVRDrawEfbRect(const std::array<float, 4>& ndc_box, const Viewport& viewport,
                                      int scissor_left, int scissor_top, int scissor_right,
                                      int scissor_bottom, int x_off, int y_off);

// Whether such a draw covers the EFB rectangle `rect` (native pixels) and nothing more, to a pixel
// on each edge: an EFB copy drawn back over the rectangle it was taken from.
bool CoversEfbRect(const std::array<float, 4>& ndc_box, const Viewport& viewport, int scissor_left,
                   int scissor_top, int scissor_right, int scissor_bottom, int x_off, int y_off,
                   const MathUtil::Rectangle<int>& rect);

// Whether a logic op combines the draw with the EFB's pixels (And, Or, Xor...), rather than
// replacing them (Copy, Clear...). Such a draw over the whole frame changes the frame in place.
bool LogicOpReadsEfb(LogicOp op);

// Reference clip W for the perspective Screen Pane 3D transform. Most draws expose their model
// origin through the current position matrix. Skinned/per-vertex-matrix draws do not, so use the
// geometric centre of the projection's near/far range as a stable positive fallback.
float CalculateVRPaneReferenceW(float model_origin_view_z, float projection_z,
                                float projection_w);

// An eye's field of view as the tangents of its angles (left and down negative), from OpenXR.
struct VREyeTangents
{
  float left = 0.0f;
  float right = 0.0f;
  float up = 0.0f;
  float down = 0.0f;
};

// Where a point of the game's screen lands in an eye's image when the game camera looks where
// the head looks: through the game's perspective projection (raw XF values) to a direction, then
// through the eye's FOV. Both points in normalized device coordinates, Y up.
std::array<float, 2> MapGameNDCToEyeNDC(const std::array<float, 6>& game_projection,
                                        const VREyeTangents& eye, float x, float y);

// An eye's view of the game's view space as rendered (OpenXRManager::GetEyeProjectionRows: head
// rotation and eye position included): clip x = dot(x, viewPos), clip y = dot(y, viewPos), eye
// space z = dot(z, viewPos), with the eye looking down -z.
struct VREyeViewRows
{
  std::array<float, 4> x{};
  std::array<float, 4> y{};
  std::array<float, 4> z{};
};

// Where a point of the game's screen lands in an eye's image as rendered: through the game's
// perspective projection to a direction from the game camera, then through the eye's rows (only
// their rotation: a direction is a point at infinity). NDC, Y up; NaN when the direction is
// behind the eye.
std::array<float, 2> MapGameNDCToEyeViewNDC(const std::array<float, 6>& game_projection,
                                            const VREyeViewRows& eye, float x, float y);

// Whether an EFB copy rectangle is centred on the frame and at most half its size: the block under
// a reticle at the screen's centre (Metroid Prime 2's scan, Metroid Prime's scan window).
bool IsVRCentredCopyRectangle(const MathUtil::Rectangle<int>& rect, const VRFrameRegion& frame);

// Whether an EFB copy rectangle looks like the block a game reads back under its reticle: centred
// (IsVRCentredCopyRectangle), or at most a quarter of the frame and clear of its edges (Metroid
// Prime 3's reticle moves with the pointer; also Echoes' sun glare test, a block around the sun).
// Render-to-texture and downscaled effect buffers sit at the frame's edges.
bool IsVRReticleCopyRectangle(const MathUtil::Rectangle<int>& rect, const VRFrameRegion& frame);

// Whether an EFB copy rectangle is small enough to be a block a game draws back in place around a
// point of its scene (PerEyeScreenCopies): at most a third of the frame wide and half of it high
// (Metroid Prime's charged shot warp, 192x192 in 640x448).
bool IsVRPerEyeCopyRectangle(const MathUtil::Rectangle<int>& rect, const VRFrameRegion& frame);

// An EFB copy rectangle (native EFB pixels) moved by MapGameNDCToEyeNDC: its centre goes where
// the eye's image shows the direction the game's screen shows there. It keeps its size and stays
// inside the frame; unchanged when the frame or the projections are unusable.
MathUtil::Rectangle<int> MapVRGazeCopyRectangle(const MathUtil::Rectangle<int>& rect,
                                                const VRFrameRegion& frame,
                                                const std::array<float, 6>& game_projection,
                                                const VREyeTangents& eye);

// The same, moved by MapGameNDCToEyeViewNDC: through the eye's view, head turn included.
MathUtil::Rectangle<int> MapVRViewCopyRectangle(const MathUtil::Rectangle<int>& rect,
                                                const VRFrameRegion& frame,
                                                const std::array<float, 6>& game_projection,
                                                const VREyeViewRows& eye);

const char* GetVRViewportClassName(VRViewportClass vclass);
}  // namespace VR
