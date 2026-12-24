// Copyright 2017 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cmath>
#include <string>

#include "Common/Config/Config.h"

enum class AspectMode : int;
enum class ShaderCompilationMode : int;
enum class StereoMode : int;
enum class StereoPerEyeResolution : int;
enum class TextureFilteringMode : int;
enum class AnisotropicFilteringMode : int;
enum class OutputResamplingMode : int;
enum class ColorCorrectionRegion : int;
enum class TriState : int;
enum class FrameDumpResolutionType : int;
enum class VertexLoaderType : int;
enum class OpenXRMirrorView : int;
enum class OpenXRReferenceSpaceMode : int;
enum class OpenXRTrackingMode : int;
enum class VRMenuToggleButton : int;
enum class VRPassthroughCoverageMode : int;

namespace Config
{
// Configuration Information

// Graphics.Hardware

extern const Info<bool> GFX_VSYNC;
extern const Info<int> GFX_ADAPTER;

// Graphics.Settings

extern const Info<bool> GFX_WIDESCREEN_HACK;
extern const Info<AspectMode> GFX_ASPECT_RATIO;
extern const Info<int> GFX_CUSTOM_ASPECT_RATIO_WIDTH;
extern const Info<int> GFX_CUSTOM_ASPECT_RATIO_HEIGHT;
extern const Info<AspectMode> GFX_SUGGESTED_ASPECT_RATIO;
extern const Info<u32> GFX_WIDESCREEN_HEURISTIC_TRANSITION_THRESHOLD;
extern const Info<float> GFX_WIDESCREEN_HEURISTIC_ASPECT_RATIO_SLOP;
extern const Info<float> GFX_WIDESCREEN_HEURISTIC_STANDARD_RATIO;
extern const Info<float> GFX_WIDESCREEN_HEURISTIC_WIDESCREEN_RATIO;
extern const Info<bool> GFX_CROP_TO_ASPECT_RATIO;
extern const Info<bool> GFX_CROP_CUSTOM;
extern const Info<int> GFX_CROP_CUSTOM_LEFT;
extern const Info<int> GFX_CROP_CUSTOM_TOP;
extern const Info<int> GFX_CROP_CUSTOM_RIGHT;
extern const Info<int> GFX_CROP_CUSTOM_BOTTOM;
extern const Info<int> GFX_SAFE_TEXTURE_CACHE_COLOR_SAMPLES;
extern const Info<bool> GFX_SHOW_FPS;
extern const Info<bool> GFX_SHOW_FTIMES;
extern const Info<bool> GFX_SHOW_VPS;
extern const Info<bool> GFX_SHOW_VTIMES;
extern const Info<bool> GFX_SHOW_GRAPHS;
extern const Info<bool> GFX_SHOW_SPEED;
extern const Info<bool> GFX_SHOW_SPEED_COLORS;
extern const Info<bool> GFX_MOVABLE_PERFORMANCE_METRICS;
extern const Info<int> GFX_PERF_SAMP_WINDOW;
extern const Info<bool> GFX_SHOW_NETPLAY_PING;
extern const Info<bool> GFX_SHOW_NETPLAY_MESSAGES;
extern const Info<bool> GFX_LOG_RENDER_TIME_TO_FILE;
extern const Info<bool> GFX_OVERLAY_STATS;
extern const Info<bool> GFX_OVERLAY_PROJ_STATS;
extern const Info<bool> GFX_OVERLAY_SCISSOR_STATS;
extern const Info<bool> GFX_OVERLAY_SHADER_FLAGS;
extern const Info<bool> GFX_OVERLAY_SHADER_HUNTING;
extern const Info<bool> GFX_SHOW_INTERNAL_RESOLUTION;
extern const Info<bool> GFX_DUMP_TEXTURES;
extern const Info<bool> GFX_DUMP_MIP_TEXTURES;
extern const Info<bool> GFX_DUMP_BASE_TEXTURES;
extern const Info<int> GFX_TEXTURE_PNG_COMPRESSION_LEVEL;
extern const Info<bool> GFX_HIRES_TEXTURES;
extern const Info<bool> GFX_CACHE_HIRES_TEXTURES;
extern const Info<bool> GFX_DUMP_EFB_TARGET;
extern const Info<bool> GFX_DUMP_XFB_TARGET;
extern const Info<bool> GFX_DUMP_FRAMES_AS_IMAGES;
extern const Info<bool> GFX_USE_LOSSLESS;
extern const Info<std::string> GFX_DUMP_FORMAT;
extern const Info<std::string> GFX_DUMP_CODEC;
extern const Info<std::string> GFX_DUMP_PIXEL_FORMAT;
extern const Info<std::string> GFX_DUMP_ENCODER;
extern const Info<std::string> GFX_DUMP_PATH;
extern const Info<int> GFX_BITRATE_KBPS;
extern const Info<FrameDumpResolutionType> GFX_FRAME_DUMPS_RESOLUTION_TYPE;
extern const Info<int> GFX_PNG_COMPRESSION_LEVEL;
extern const Info<bool> GFX_ENABLE_GPU_TEXTURE_DECODING;
extern const Info<bool> GFX_ENABLE_PIXEL_LIGHTING;
extern const Info<bool> GFX_FAST_DEPTH_CALC;
extern const Info<u32> GFX_MSAA;
extern const Info<bool> GFX_SSAA;
extern const Info<int> GFX_EFB_SCALE;
extern const Info<int> GFX_MAX_EFB_SCALE;
extern const Info<bool> GFX_TEXFMT_OVERLAY_ENABLE;
extern const Info<bool> GFX_TEXFMT_OVERLAY_CENTER;
extern const Info<bool> GFX_ENABLE_WIREFRAME;
extern const Info<bool> GFX_DISABLE_FOG;
extern const Info<bool> GFX_BORDERLESS_FULLSCREEN;
extern const Info<bool> GFX_ENABLE_VALIDATION_LAYER;
extern const Info<bool> GFX_BACKEND_MULTITHREADING;
// Vulkan only: record state binds and draws on a helper thread (see VKRecordingWorker.h).
// Read when the backend starts; changing it needs a backend restart.
extern const Info<bool> GFX_VULKAN_RECORDING_WORKER;
// Vulkan only: ubershaders read triangle vertices through vertex attributes instead of
// loading and decoding them from a storage buffer in the vertex shader (the dynamic vertex
// loader). Costs one ubershader pipeline per vertex format. Read when the backend starts.
extern const Info<bool> GFX_UBER_SHADER_NATIVE_VERTICES;
extern const Info<int> GFX_COMMAND_BUFFER_EXECUTE_INTERVAL;
// Depth of the backend's command list/buffer ring (D3D12 command lists, Vulkan command
// buffers). Read once at device init, so a change applies on the next emulation start.
extern const Info<int> GFX_COMMAND_BUFFERS_IN_FLIGHT;
constexpr int GFX_COMMAND_BUFFERS_IN_FLIGHT_MIN = 2;
constexpr int GFX_COMMAND_BUFFERS_IN_FLIGHT_MAX = 32;
extern const Info<bool> GFX_SHADER_CACHE;
extern const Info<bool> GFX_WAIT_FOR_SHADERS_BEFORE_STARTING;
extern const Info<ShaderCompilationMode> GFX_SHADER_COMPILATION_MODE;
extern const Info<int> GFX_SHADER_COMPILER_THREADS;
extern const Info<int> GFX_SHADER_PRECOMPILER_THREADS;
extern const Info<bool> GFX_SAVE_TEXTURE_CACHE_TO_STATE;
extern const Info<bool> GFX_PREFER_VS_FOR_LINE_POINT_EXPANSION;
extern const Info<bool> GFX_CPU_CULL;

extern const Info<TriState> GFX_MTL_MANUALLY_UPLOAD_BUFFERS;
extern const Info<TriState> GFX_MTL_USE_PRESENT_DRAWABLE;

extern const Info<bool> GFX_SW_DUMP_OBJECTS;
extern const Info<bool> GFX_SW_DUMP_TEV_STAGES;
extern const Info<bool> GFX_SW_DUMP_TEV_TEX_FETCHES;

extern const Info<bool> GFX_PREFER_GLES;

extern const Info<bool> GFX_MODS_ENABLE;

// Graphics.Enhancements

extern const Info<TextureFilteringMode> GFX_ENHANCE_FORCE_TEXTURE_FILTERING;
// NOTE - this is x in (1 << x)
extern const Info<AnisotropicFilteringMode> GFX_ENHANCE_MAX_ANISOTROPY;
extern const Info<OutputResamplingMode> GFX_ENHANCE_OUTPUT_RESAMPLING;
extern const Info<std::string> GFX_ENHANCE_POST_SHADER;
extern const Info<bool> GFX_ENHANCE_FORCE_TRUE_COLOR;
extern const Info<bool> GFX_ENHANCE_DISABLE_COPY_FILTER;
extern const Info<bool> GFX_ENHANCE_ARBITRARY_MIPMAP_DETECTION;
extern const Info<float> GFX_ENHANCE_ARBITRARY_MIPMAP_DETECTION_THRESHOLD;
extern const Info<bool> GFX_ENHANCE_HDR_OUTPUT;
// Frame interpolation on a monitor (VR builds, no headset): the rate the window gets a new image
// at, 0 (off), 90, 120 or 144 Hz; the game's frames are drawn again in between, blended.
extern const Info<int> GFX_FRAME_INTERPOLATION_RATE;

// Color.Correction

static constexpr float GFX_CC_GAME_GAMMA_MIN = 2.2f;
static constexpr float GFX_CC_GAME_GAMMA_MAX = 2.8f;

static constexpr float GFX_CC_DISPLAY_GAMMA_MIN = 2.2f;
static constexpr float GFX_CC_DISPLAY_GAMMA_MAX = 2.4f;

static constexpr float GFX_CC_HDR_PAPER_WHITE_NITS_MIN = 80.f;
static constexpr float GFX_CC_HDR_PAPER_WHITE_NITS_MAX = 500.f;

extern const Info<bool> GFX_CC_CORRECT_COLOR_SPACE;
extern const Info<ColorCorrectionRegion> GFX_CC_GAME_COLOR_SPACE;
extern const Info<bool> GFX_CC_CORRECT_GAMMA;
extern const Info<float> GFX_CC_GAME_GAMMA;
extern const Info<bool> GFX_CC_SDR_DISPLAY_GAMMA_SRGB;
extern const Info<float> GFX_CC_SDR_DISPLAY_CUSTOM_GAMMA;
extern const Info<float> GFX_CC_HDR_PAPER_WHITE_NITS;

// Graphics.Stereoscopy

extern const Info<StereoMode> GFX_STEREO_MODE;
extern const Info<bool> GFX_STEREO_PER_EYE_RESOLUTION_FULL;
extern const Info<float> GFX_STEREO_DEPTH;
extern const Info<float> GFX_STEREO_CONVERGENCE_PERCENTAGE;
extern const Info<bool> GFX_STEREO_SWAP_EYES;
extern const Info<float> GFX_STEREO_CONVERGENCE;
extern const Info<bool> GFX_STEREO_EFB_MONO_DEPTH;
extern const Info<float> GFX_STEREO_DEPTH_PERCENTAGE;

// Stereoscopy pseudo-limits for consistent behavior between enhancements tab and hotkeys.
static constexpr float GFX_STEREO_DEPTH_MAXIMUM = 100;
static constexpr float GFX_STEREO_CONVERGENCE_MAXIMUM = 200;

// Graphics.VR

extern const Info<bool> GFX_VR_ENABLE_OPENXR;
extern const Info<bool> GFX_VR_FLAT_SCREEN;
extern const Info<float> GFX_VR_UNITS_PER_METER;
extern const Info<bool> GFX_VR_ENABLE_LEAN_BACK_ANGLE;
extern const Info<float> GFX_VR_LEAN_BACK_ANGLE;
extern const Info<bool> GFX_VR_ENABLE_CAMERA_FORWARD;
extern const Info<float> GFX_VR_CAMERA_FORWARD;
extern const Info<bool> GFX_VR_ENABLE_CAMERA_HEIGHT;
extern const Info<float> GFX_VR_CAMERA_HEIGHT;
extern const Info<bool> GFX_VR_ENABLE_CAMERA_ANCHOR;
extern const Info<float> GFX_VR_CAMERA_ANCHOR_SMOOTHING;
extern const Info<bool> GFX_VR_ENABLE_CONTROLLER_ANCHOR;
// The game library in the headset: opens as Dolphin starts, and again once a game that ran in VR
// ended. Global only.
extern const Info<bool> GFX_VR_LIBRARY_AT_START;
extern const Info<bool> GFX_VR_LIBRARY_AFTER_GAME;
// Agent Server: an MCP endpoint on 127.0.0.1 for AI agents (Core/AgentServer). Global only.
extern const Info<bool> GFX_VR_AGENT_SERVER;
extern const Info<int> GFX_VR_AGENT_SERVER_PORT;
extern const Info<std::string> GFX_VR_AGENT_SERVER_TOKEN;
static constexpr int GFX_VR_AGENT_SERVER_PORT_MIN = 1024;
static constexpr int GFX_VR_AGENT_SERVER_PORT_MAX = 65535;

static constexpr float GFX_VR_UNITS_PER_METER_MIN = 0.1f;
static constexpr float GFX_VR_UNITS_PER_METER_MAX = 2000.0f;
static constexpr float GFX_VR_UNITS_PER_METER_STEP = 0.1f;
static constexpr float GFX_VR_LEAN_BACK_ANGLE_MIN = -45.0f;
static constexpr float GFX_VR_LEAN_BACK_ANGLE_MAX = 45.0f;
static constexpr float GFX_VR_LEAN_BACK_ANGLE_STEP = 0.1f;
static constexpr float GFX_VR_CAMERA_FORWARD_MIN = -20.0f;
static constexpr float GFX_VR_CAMERA_FORWARD_MAX = 20.0f;
static constexpr float GFX_VR_CAMERA_FORWARD_STEP = 0.1f;
static constexpr float GFX_VR_CAMERA_HEIGHT_MIN = -20.0f;
static constexpr float GFX_VR_CAMERA_HEIGHT_MAX = 20.0f;
static constexpr float GFX_VR_CAMERA_HEIGHT_STEP = 0.1f;
static constexpr float GFX_VR_CAMERA_ANCHOR_SMOOTHING_MIN = 0.0f;
static constexpr float GFX_VR_CAMERA_ANCHOR_SMOOTHING_MAX = 0.95f;
static constexpr float GFX_VR_CAMERA_ANCHOR_SMOOTHING_STEP = 0.05f;

extern const Info<bool> GFX_VR_VIRTUAL_SCREEN;
extern const Info<float> GFX_VR_SCREEN_DISTANCE;
extern const Info<float> GFX_VR_SCREEN_SIZE;
extern const Info<float> GFX_VR_HEAD_LOCKED_CURVATURE;
extern const Info<bool> GFX_VR_DONT_CLEAR_SCREEN;
extern const Info<bool> GFX_VR_LOAD_CUSTOM_SHADERS;
// CPU-cull draws that are outside the head-following view cone (VertexManagerBase::GetCpuCullPlan).
// In VR the game's own projection is not what the headset shows, so Dolphin's stock CPU cull
// is never used there.
extern const Info<bool> GFX_VR_HEAD_CPU_CULL;
// CPU reads of the EFB (EFBAccessEnable games such as Super Mario Galaxy) in a VR session answer
// from the last completed readback instead of waiting for the GPU when the newest one is still
// in flight (at most about a frame old). See FramebufferManager::PeekEFBColor/Depth.
extern const Info<bool> GFX_VR_NONBLOCKING_EFB_ACCESS;
// EFB copies to RAM: do not wait at draw done / PE tokens for copies the GPU has not finished;
// write each one to guest RAM when its copy completes instead (see
// TextureCacheBase::FlushEFBCopiesAtSyncPoint). The game may see a copy a little late.
extern const Info<bool> GFX_VR_ASYNC_EFB_COPIES;
// Perf query reads of queries the GPU has not finished get the same measurement of the previous
// frame instead of waiting (Vulkan; see Vulkan::PerfQuery::PrepareNonBlockingResult).
extern const Info<bool> GFX_VR_NONBLOCKING_PERF_QUERIES;
// Logs EFBCopyRAM: lines (copies in flight at sync points, late writes, guest writes into a
// delivered or pending copy's memory) to judge whether a game tolerates AsyncEFBCopies.
extern const Info<bool> GFX_VR_EFB_COPY_DIAGNOSTICS;
extern const Info<OpenXRMirrorView> GFX_VR_MIRROR_VIEW;
extern const Info<OpenXRReferenceSpaceMode> GFX_VR_REFERENCE_SPACE_MODE;
extern const Info<OpenXRTrackingMode> GFX_VR_TRACKING_MODE;
// Controller button that opens the in-game VR menu (read by the OpenXR input thread).
extern const Info<VRMenuToggleButton> GFX_VR_MENU_TOGGLE_BUTTON;
// The on-screen display's messages, and its performance statistics, over the virtual screen in the
// headset (VR::VRScreenOverlay).
extern const Info<bool> GFX_VR_SHOW_MESSAGES;
extern const Info<bool> GFX_VR_SHOW_PERFORMANCE;
extern const Info<bool> GFX_VR_USE_OPENXR_PLAY_SPACE_CENTER;
extern const Info<int> GFX_VR_FORCED_VBI_FREQUENCY;
// Dedicated XR frame-pacing thread: owns xrWaitFrame/xrBeginFrame/xrEndFrame and
// re-submits the last frame at HMD cadence when the game runs slower (replaces the
// legacy Opcode Replay). INI-only escape hatch; disable to fall back to the inline
// synchronous frame flow.
extern const Info<bool> GFX_VR_USE_XR_PACING_THREAD;
// Controller polling rate of the XR input thread (xrSyncActions and the pose locates), which
// runs on its own so motion controls are not limited to the game's frame rate. 0 polls once per
// frame instead. INI-only.
extern const Info<int> GFX_VR_INPUT_POLL_HZ;
// Degrees the OpenXR Wii Remote's body (gyroscope axes, gravity, accelerometer) is pitched
// nose-up from the controller's aim ray: where the remote's axis sits in the hand that holds the
// controller like a remote. 20 fitted on Touch controllers against a real remote in Skyward
// Sword (a horizontal swing is then yaw, as on the real remote, not yaw and roll). The IR
// pointer always follows the aim ray. INI-only.
extern const Info<float> GFX_VR_WIIMOTE_MOTION_PITCH;
// The VR pointer's calibration for a game (per game, in GameSettingsVR): what puts the game's
// cursor where the controller's aim meets the screen. A game turns the angle between the remote
// and the sensor bar into a cursor position with its own scale: the yaw and the pitch of the
// emulated remote, in degrees, that carry the cursor from one edge of the screen to the other.
// Most games also shift the cursor for where they assume the sensor bar is: its elevation seen
// from a remote aimed at the screen's centre, in degrees, positive above. Games read the Wii's
// sensor bar position, so there is a set for each position. The defaults fit most games (Mario
// Kart Wii, Wii Sports Resort, Super Mario Galaxy, Skyward Sword, Zack & Wiki): about 19 degrees,
// and the bar 4.5 degrees above the aim with the Wii's sensor bar on top, 4.2 below with it at
// the bottom. Wii Sports and Wii Play change their scale with the position, and Metroid Prime 3
// does not shift the cursor (25.6 and 26.3 degrees, 0): their profiles set their own. INI-only.
extern const Info<float> GFX_VR_POINTER_TOP_YAW_RANGE;
extern const Info<float> GFX_VR_POINTER_TOP_PITCH_RANGE;
extern const Info<float> GFX_VR_POINTER_TOP_BAR_ELEVATION;
extern const Info<float> GFX_VR_POINTER_BOTTOM_YAW_RANGE;
extern const Info<float> GFX_VR_POINTER_BOTTOM_PITCH_RANGE;
extern const Info<float> GFX_VR_POINTER_BOTTOM_BAR_ELEVATION;
// Samples per-draw CPU timing into the Vulkan VKPERF counters. Off by default: the timer
// reads alone cost about 3% of the video thread on Quest. Counts are always accumulated.
extern const Info<bool> GFX_VR_PERF_COUNTERS;
// D3D12 devices record DRED (Device Removed Extended Data): auto-breadcrumbs, a GPU write after
// each operation that the next one waits for, and page fault tracking, which name what the GPU
// was doing in a lost device's report. Off by default for that GPU cost (in VR stereo several
// times a game's own GPU time); read when the device is created.
extern const Info<bool> GFX_VR_D3D12_DRED;
// Android big.LITTLE: pin the CPU (JIT) and Video threads to dedicated performance cores
// so they never migrate onto a slow core or contend with each other. INI-only escape
// hatch; default on for Android/Quest.
extern const Info<bool> GFX_VR_PIN_EMULATION_CORES;
// Pacing thread heartbeat mode. Eager (opt-in): re-submit the last frame at HMD cadence to
// fill every compositor slot, for runtimes without motion smoothing (Quest standalone). Lazy
// (the default on every platform): pace to the game's cadence so the runtime's SSW/ASW
// motion smoothing engages; heartbeat only as a keep-alive.
extern const Info<bool> GFX_VR_EAGER_HEARTBEAT;
// VR frame interpolation (VideoCommon/VR/FrameInterpolation): every headset frame is a new image,
// the last game frame drawn again from that frame's head pose. Debug: a fixed interpolation weight
// (< 0 = live), the 1 s XRInterp log line, and, while on, a dump of a replay next to the game's two
// frames every second.
extern const Info<bool> GFX_VR_FRAME_INTERPOLATION;
extern const Info<float> GFX_VR_FRAME_INTERPOLATION_DEBUG_WEIGHT;
extern const Info<bool> GFX_VR_FRAME_INTERPOLATION_LOG;
extern const Info<bool> GFX_VR_FRAME_INTERPOLATION_DUMP;
// Diagnostics of the interpolation's matcher (for VR and the monitor alike), without a UI: per game
// in [Graphics.VR], or the agent's set_vr_setting. The game camera's motion estimated from the
// draws where a VR patch does not give it (off: every draw blends its own matrices), and the meshes
// the game transforms itself blended vertex by vertex (off: drawn as in the frame). Turning one off
// tells which of the two moves a draw wrongly.
extern const Info<bool> GFX_VR_FRAME_INTERPOLATION_CAMERA_ESTIMATE;
extern const Info<bool> GFX_VR_FRAME_INTERPOLATION_VERTEX_BLENDS;
extern const Info<bool> GFX_VR_AUTO_VBI_FROM_HMD;
extern const Info<bool> GFX_VR_EXACT_SCREEN_DEPTH;
// Auto-detect ortho draws sampling EFB copies (bloom, motion blur, post-processing) and render
// them natively over each eye instead of capturing them onto the 2D Virtual Screen.
extern const Info<bool> GFX_VR_AUTO_NATIVE_EFB_EFFECTS;
extern const Info<float> GFX_VR_HUD_THICKNESS;
extern const Info<bool> GFX_VR_REMOVE_BARS;
extern const Info<bool> GFX_VR_FRAME_SIZE_FROM_XFB;
extern const Info<bool> GFX_VR_PANES_ON_SCREEN;
extern const Info<bool> GFX_VR_DETECT_RENDER_TARGETS;
extern const Info<bool> GFX_VR_ORTHO_SCISSOR_FIX;
extern const Info<bool> GFX_VR_DETECT_SKYBOX;
// How far a sky's origin may be from the camera for Detect Skybox and Sky as Passthrough, in game
// units (0: the near plane). A per-game profile value (GeometryShaderManager.h, IsSkyboxDraw).
extern const Info<float> GFX_VR_SKYBOX_MAX_OFFSET;
// Sky as Passthrough: how far a sky in the level may be off the camera across its up axis, as a
// fraction of its closest vertex's distance (0.1). A per-game profile value
// (VR/SkyDetection.h, IsCentredSky).
extern const Info<float> GFX_VR_SKY_MAX_RELATIVE_OFFSET;
// In a frame with a 3D scene, 2D draws are placed over it at this depth (game units), where the
// game's camera shows them; 0: on the virtual screen.
extern const Info<float> GFX_VR_SCENE_HUD_DEPTH;
// The 3D draws a game cuts with a window of its screen are drawn whole, hidden by depth alone
// (games that draw each room through its doorways: Perfect Dark). Off: cut by the planes
// through the game's camera and the window's edges.
extern const Info<bool> GFX_VR_OPEN_SCENE_WINDOWS;
// N64 games in Wii64 and the N64 Virtual Console: the game's horizontal field of view in degrees
// (4:3), which undoes the projection scale the N64's coordinates carry
// (VR::CalculateVRN64ViewRemap; Hydra's N64 HFOV). 0: off; 90: the 4:3 correction alone.
extern const Info<float> GFX_VR_N64_FOV;
extern const Info<bool> GFX_VR_SKIP_BACKGROUND_FILL;
extern const Info<bool> GFX_VR_METROID_THERMAL_VISOR_FIX;
extern const Info<bool> GFX_VR_METROID_D3D_THERMAL_PALETTE_FIX;
// EFB copies to RAM of small blocks of the screen, which some games read back to find what is
// under their reticle (Metroid Prime 2's and 3's scan visors). In VR the screen they copy is the
// left eye's view, wider than the game's and turned with the head, so the block is read where
// that eye's image shows that point of the game's screen; a copy to a texture of a centred block
// (a scan window's magnified view) shows that place too, the left eye's in both eyes. Per game:
//   GFX_VR_GAZE_RAM_COPIES_HEAD: as if the head looked along the game camera, for a reticle on a
//     head-locked HUD (Metroid Prime 2).
//   GFX_VR_GAZE_RAM_COPIES_VIEW: through the eye's view, head turn included, for a reticle drawn
//     in the 3D scene (Metroid Prime 3).
extern const Info<int> GFX_VR_GAZE_RAM_COPIES;
static constexpr int GFX_VR_GAZE_RAM_COPIES_OFF = 0;
static constexpr int GFX_VR_GAZE_RAM_COPIES_HEAD = 1;
static constexpr int GFX_VR_GAZE_RAM_COPIES_VIEW = 2;
// Small EFB copies of the 3D scene that a game draws back in place, distorted (a screen-space warp
// around a point: Metroid Prime's charged shots): each eye's block and draw are moved to where
// that eye sees the block's centre, head turn included. Per game.
extern const Info<bool> GFX_VR_PER_EYE_SCREEN_COPIES;
// 3D draws that sample a copy of the screen at their own place on it (a reflective floor: the
// texture coordinates are the game camera's projection of each vertex) compute that projection
// with each eye's, so each eye reads its own copy where it sees the draw. Per game.
extern const Info<bool> GFX_VR_PER_EYE_SCREEN_TEX_COORDS;
extern const Info<bool> GFX_VR_PASSTHROUGH;
// Passthrough around the flat screen. On by default; the in-game VR menu changes it for the
// session only, and turning the flat screen off from the menu resets it.
extern const Info<bool> GFX_VR_FLAT_SCREEN_PASSTHROUGH;
// The sky the skybox detection finds becomes a passthrough window (with or without Detect
// Skybox).
extern const Info<bool> GFX_VR_PASSTHROUGH_SKY;
// Sky as Passthrough makes the whole sky a camera window, below its horizon too: for games in
// space, whose sky has no ground under it (Super Mario Galaxy). A per-game profile value.
extern const Info<bool> GFX_VR_PASSTHROUGH_WHOLE_SKY;
// Glows (additive draws) show over the camera feed, and camera windows are drawn black so their
// colour does not show through them (VRCoverageGlow). A per-game profile value: the black sky is
// in the game's EFB copies too.
extern const Info<bool> GFX_VR_PASSTHROUGH_GLOWS;
extern const Info<bool> GFX_VR_PASSTHROUGH_REMOVE_BLACK_BG;
extern const Info<bool> GFX_VR_PASSTHROUGH_REMOVE_BLACK_CLEARS;
extern const Info<float> GFX_VR_PASSTHROUGH_SCENE_OPACITY;
extern const Info<VRPassthroughCoverageMode> GFX_VR_PASSTHROUGH_COVERAGE_MODE;
// Debug, INI or command line only: keeps the passthrough coverage on an OpenXR runtime without
// passthrough (Virtual Desktop, SteamVR), so the agent's alpha screenshots show what passthrough
// would show. The headset shows the game opaque, as without passthrough.
extern const Info<bool> GFX_VR_PASSTHROUGH_WITHOUT_RUNTIME;
static constexpr float GFX_VR_PASSTHROUGH_SCENE_OPACITY_MIN = 0.0f;
static constexpr float GFX_VR_PASSTHROUGH_SCENE_OPACITY_MAX = 1.0f;
static constexpr float GFX_VR_PASSTHROUGH_SCENE_OPACITY_STEP = 0.05f;
extern const Info<float> GFX_VR_GAMMA;
extern const Info<int> GFX_VR_CLEAR_EFB_COPIES;
static constexpr int GFX_VR_CLEAR_EFB_MIN = 0;
static constexpr int GFX_VR_CLEAR_EFB_MAX = 640;
static constexpr int GFX_VR_CLEAR_EFB_STEP = 10;
extern const Info<bool> GFX_VR_USE_VULKAN_MULTIVIEW;
extern const Info<bool> GFX_VR_ANDROID_DIRECT_TO_HMD;
extern const Info<bool> GFX_VR_QUEST_CPU_LEVEL_5_HINT;
extern const Info<float> GFX_VR_RESOLUTION_SCALE;
extern const Info<int> GFX_VR_FOVEATION_LEVEL;
extern const Info<bool> GFX_VR_FOVEATION_DYNAMIC;
extern const Info<bool> GFX_VR_EFB_FOVEATION;
static constexpr float GFX_VR_RESOLUTION_SCALE_MIN = 0.5f;
static constexpr float GFX_VR_RESOLUTION_SCALE_MAX = 2.0f;
static constexpr float GFX_VR_RESOLUTION_SCALE_STEP = 0.05f;
static constexpr int GFX_VR_FOVEATION_LEVEL_OFF = 0;
static constexpr int GFX_VR_FOVEATION_LEVEL_MAX = 3;

static constexpr float GFX_VR_SCREEN_DISTANCE_MIN = 0.5f;
static constexpr float GFX_VR_SCREEN_DISTANCE_MAX = 10.0f;
static constexpr float GFX_VR_SCREEN_DISTANCE_STEP = 0.1f;
// GFX_VR_N64_FOV, in degrees; 0 is off.
static constexpr float GFX_VR_N64_FOV_MIN = 0.0f;
static constexpr float GFX_VR_N64_FOV_MAX = 120.0f;
static constexpr float GFX_VR_N64_FOV_STEP = 1.0f;
static constexpr float GFX_VR_SCREEN_SIZE_MIN = 0.5f;
static constexpr float GFX_VR_SCREEN_SIZE_MAX = 5.0f;
static constexpr float GFX_VR_SCREEN_SIZE_STEP = 0.1f;
static constexpr float GFX_VR_HEAD_LOCKED_CURVATURE_MIN = 0.0f;
static constexpr float GFX_VR_HEAD_LOCKED_CURVATURE_MAX = 5.0f;
static constexpr float GFX_VR_HEAD_LOCKED_CURVATURE_STEP = 0.01f;
static constexpr int GFX_VR_FORCED_VBI_FREQUENCY_AUTO = -1;
static constexpr int GFX_VR_FORCED_VBI_FREQUENCY_OFF = 0;
static constexpr int GFX_VR_FORCED_VBI_FREQUENCY_72 = 72;
static constexpr int GFX_VR_FORCED_VBI_FREQUENCY_90 = 90;
static constexpr int GFX_VR_FORCED_VBI_FREQUENCY_120 = 120;
// The UIs offer 72/90/120; a profile or a VR patch can ask for any rate in this range (a patch
// that sets a game's frame rate to the headset's: 80 or 144 Hz).
static constexpr int GFX_VR_FORCED_VBI_FREQUENCY_MIN = 30;
static constexpr int GFX_VR_FORCED_VBI_FREQUENCY_MAX = 240;
static constexpr float GFX_VR_HUD_THICKNESS_MIN = 0.0f;
static constexpr float GFX_VR_HUD_THICKNESS_MAX = 1.0f;
static constexpr float GFX_VR_HUD_THICKNESS_STEP = 0.02f;
static constexpr float GFX_VR_GAMMA_MIN = 1.0f;
static constexpr float GFX_VR_GAMMA_MAX = 3.0f;
static constexpr float GFX_VR_GAMMA_STEP = 0.1f;

inline int NormalizeVRForcedVBIFrequency(int frequency)
{
  if (frequency == GFX_VR_FORCED_VBI_FREQUENCY_AUTO ||
      (frequency >= GFX_VR_FORCED_VBI_FREQUENCY_MIN &&
       frequency <= GFX_VR_FORCED_VBI_FREQUENCY_MAX))
  {
    return frequency;
  }
  return GFX_VR_FORCED_VBI_FREQUENCY_OFF;
}

inline int ChooseClosestVRForcedVBIFrequency(float refresh_rate_hz)
{
  if (refresh_rate_hz <= 0.0f)
    return GFX_VR_FORCED_VBI_FREQUENCY_OFF;

  int closest_frequency = GFX_VR_FORCED_VBI_FREQUENCY_72;
  float closest_distance = std::abs(refresh_rate_hz - GFX_VR_FORCED_VBI_FREQUENCY_72);

  constexpr int frequencies[] = {GFX_VR_FORCED_VBI_FREQUENCY_90,
                                 GFX_VR_FORCED_VBI_FREQUENCY_120};
  for (const int frequency : frequencies)
  {
    const float distance = std::abs(refresh_rate_hz - static_cast<float>(frequency));
    if (distance < closest_distance)
    {
      closest_frequency = frequency;
      closest_distance = distance;
    }
  }

  return closest_frequency;
}

// Graphics.Hacks

extern const Info<bool> GFX_HACK_EFB_ACCESS_ENABLE;
extern const Info<bool> GFX_HACK_EFB_DEFER_INVALIDATION;
extern const Info<int> GFX_HACK_EFB_ACCESS_TILE_SIZE;
extern const Info<bool> GFX_HACK_BBOX_ENABLE;
extern const Info<bool> GFX_HACK_FORCE_PROGRESSIVE;
extern const Info<bool> GFX_HACK_SKIP_EFB_COPY_TO_RAM;
extern const Info<bool> GFX_HACK_SKIP_XFB_COPY_TO_RAM;
extern const Info<bool> GFX_HACK_DISABLE_COPY_TO_VRAM;
extern const Info<bool> GFX_HACK_DEFER_EFB_COPIES;
extern const Info<bool> GFX_HACK_IMMEDIATE_XFB;
extern const Info<bool> GFX_HACK_CAP_IMMEDIATE_XFB;
extern const Info<bool> GFX_HACK_SKIP_DUPLICATE_XFBS;
extern const Info<bool> GFX_HACK_EARLY_XFB_OUTPUT;
extern const Info<bool> GFX_HACK_COPY_EFB_SCALED;
extern const Info<bool> GFX_HACK_EFB_EMULATE_FORMAT_CHANGES;
extern const Info<bool> GFX_HACK_VERTEX_ROUNDING;
extern const Info<bool> GFX_HACK_VI_SKIP;
// Vulkan: drop the secondary (dual-source) fragment output from shaders whose blend state doesn't
// read it. Avoids the Quest GPU driver fault that freezes the image while Meta's recorder or
// casting runs. Not applied while VR passthrough is on.
extern const Info<bool> GFX_HACK_SCREEN_RECORDING_COMPATIBILITY;
extern const Info<u32> GFX_HACK_MISSING_COLOR_VALUE;
extern const Info<bool> GFX_HACK_FAST_TEXTURE_SAMPLING;
#ifdef __APPLE__
extern const Info<bool> GFX_HACK_NO_MIPMAPPING;
#endif

// Graphics.GameSpecific

extern const Info<bool> GFX_PERF_QUERIES_ENABLE;

// Android custom GPU drivers

extern const Info<std::string> GFX_DRIVER_LIB_NAME;

// Vertex loader

extern const Info<VertexLoaderType> GFX_VERTEX_LOADER_TYPE;

}  // namespace Config
