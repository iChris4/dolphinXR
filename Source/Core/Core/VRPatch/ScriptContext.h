// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Internal to the VR patch engine: the state behind a PatchScript, shared with the Lua bindings.
//
// Lua is compiled as C, so its errors are longjmps. A binding (lua_CFunction) must therefore never
// keep an object with a destructor alive while it calls a Lua function that can raise an error
// (luaL_check*, luaL_error, any push that allocates). The pattern used everywhere: check the
// arguments first, do the C++ work in a helper that returns before any Lua call, keep its results
// in the ScriptContext (which outlives the call), then push them.

#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include <lua.hpp>

#include "Common/CommonTypes.h"
#include "Core/VRPatch/PatchScript.h"
#include "Core/VRPatch/PatchTypes.h"
#include "VideoCommon/VR/CameraAnchorMath.h"

namespace VRPatch
{
struct ScriptContext
{
  std::string id;
  ScriptLimits limits;

  // Allocator accounting (lua_Alloc user data).
  size_t memory_used = 0;
  size_t memory_limit = 0;

  lua_State* L = nullptr;
  Manifest manifest;
  std::array<bool, static_cast<size_t>(Hook::Count)> hooks{};
  bool has_setting_changed = false;
  std::string error;

  // Set while a patch function runs.
  const ScriptEnvironment* env = nullptr;

  // The scratch block of the load (mem.scratch); the environments of later calls carry none.
  u32 scratch_base = 0;
  u32 scratch_size = 0;

  // Budget of the running call.
  u64 instructions = 0;
  u64 deadline_us = 0;
  u64 last_call_us = 0;

  std::vector<LogLine> log;
  u64 log_window_start_us = 0;
  u32 log_lines_in_window = 0;
  bool log_suppressed_notice = false;
  bool warned_non_finite = false;

  // Results kept for the bindings (see the note at the top).
  std::vector<u32> words;
  std::string text;
  std::vector<std::string> strings;

  PadHolds pad_holds;
  u64 pad_holds_generation = 0;
  std::map<std::tuple<PadDevice, u8, PadControlKind, std::string>, std::vector<PadControl>>
      pad_names;

  std::vector<SettingRequest> setting_requests;
  std::map<std::string, std::string> requested_settings;

  // Override flags raised with vr.set_flag (VR::PatchFlags).
  std::set<std::string> flags;
  u64 flags_generation = 0;

  // vr.set_camera_pitch_source (VR::CameraPitch).
  std::optional<u32> camera_pitch_source;
  // vr.keep_pointer_on_screen (Wiimote::SetOpenXRPointerKeptOnScreen).
  bool keep_pointer_on_screen = false;

  // vr.set_camera_anchor_options and the anchors of vr.set_camera_anchor*. Smoothing nullopt: the
  // Camera Anchor Smoothing setting; units per meter <= 0: the profile's.
  VR::CameraAnchorMath::Options camera_anchor_options;
  std::optional<float> camera_anchor_smoothing;
  std::optional<float> camera_anchor_heading_smoothing;
  float camera_anchor_units_per_meter = 0.0f;
  VR::CameraAnchorMath::State camera_anchor_state;
  // The field of the last anchor: after a gap the smoothing starts over.
  u64 camera_anchor_field = 0;
  // This field's anchor, taken by the engine after the hooks (VR::CameraAnchorSource).
  std::optional<VR::CameraAnchorMath::Anchor> camera_anchor;
  bool warned_camera_anchor = false;
  // vr.set_camera_anchor_stick: false while the game reads the stick for something else than
  // moving its character (a menu, a dialog).
  bool camera_anchor_stick = true;
  // vr.set_camera_anchor_frames: the ring of frame pairs the patch's cave records (none while
  // entries is 0), and the pair this field's anchor was composed from, taken with it.
  u32 camera_anchor_ring = 0;
  u32 camera_anchor_ring_entries = 0;
  std::optional<VR::CameraAnchorMath::FramePairs> camera_anchor_pairs;
  // This field's game camera for frame interpolation (vr.set_interpolation_camera): its view
  // matrix, taken by the engine after the hooks (VR::InterpolationCameraSource).
  std::optional<std::array<float, 12>> interpolation_camera;
  VR::InterpolationCameraSource::CutRule interpolation_camera_cuts =
      VR::InterpolationCameraSource::CutRule::Travel;
  bool warned_interpolation_camera = false;
};

ScriptContext* GetContext(lua_State* L);

// Appends a log line (rate limited: the lines over the limit are counted, not kept).
void AppendLog(ScriptContext* context, u8 level, std::string_view text);

void RegisterMemBindings(lua_State* L);
void RegisterVRBindings(lua_State* L);
void RegisterMiscBindings(lua_State* L);

// The Lua part of the API, run after the bindings. The math part is also run by ReadManifest.
std::string_view GetPreludeMath();
std::string_view GetPreludeApi();
}  // namespace VRPatch
