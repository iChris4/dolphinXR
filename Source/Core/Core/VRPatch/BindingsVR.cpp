// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// vr.*: the VR controllers and headset (raw functions; the prelude wraps the poses into objects).
// See ScriptContext.h for the rules a binding follows.

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>

#include <fmt/format.h>

#include "Common/Config/Config.h"
#include "Common/VR/OpenXRInputState.h"
#include "Core/VRPatch/MemoryAccess.h"
#include "Core/VRPatch/ScriptContext.h"
#include "Core/VRPatch/StickTurn.h"
#include "Core/VRPatch/VRSettingsTable.h"
#include "VideoCommon/VR/CameraPitch.h"
#include "VideoCommon/VR/PatchFlags.h"

namespace VRPatch
{
namespace
{
const VRInputFrame& Input(lua_State* L)
{
  static const VRInputFrame NO_INPUT{};
  const ScriptContext* context = GetContext(L);
  return context->env && context->env->input ? *context->env->input : NO_INPUT;
}

// "left" / "right" / 0 / 1.
int CheckHand(lua_State* L, int arg)
{
  if (lua_type(L, arg) == LUA_TNUMBER)
  {
    const lua_Integer hand = luaL_checkinteger(L, arg);
    luaL_argcheck(L, hand == 0 || hand == 1, arg, "hand is \"left\", \"right\", 0 or 1");
    return static_cast<int>(hand);
  }
  const char* name = luaL_checkstring(L, arg);
  if (std::strcmp(name, "left") == 0)
    return 0;
  if (std::strcmp(name, "right") == 0)
    return 1;
  return luaL_argerror(L, arg, "hand is \"left\", \"right\", 0 or 1");
}

int PushPose(lua_State* L, const PoseInput& pose)
{
  lua_pushboolean(L, pose.valid);
  for (const float value : pose.position)
    lua_pushnumber(L, value);
  for (const float value : pose.orientation)
    lua_pushnumber(L, value);
  return 8;
}

// vr.raw_pose(which, kind) -> valid, px, py, pz, qx, qy, qz, qw. which: "head" or a hand; kind:
// "aim" (default), "grip", "pointer", "view", "level_view" or "rig"; the head has "view" and "rig"
// (its eyes' center) and otherwise its reference-space pose.
int VRRawPose(lua_State* L)
{
  const VRInputFrame& input = Input(L);
  if (lua_type(L, 1) == LUA_TSTRING && std::strcmp(lua_tostring(L, 1), "head") == 0)
  {
    const char* kind = luaL_optstring(L, 2, "aim");
    if (std::strcmp(kind, "rig") == 0)
      return PushPose(L, input.head_rig);
    return PushPose(L, std::strcmp(kind, "view") == 0 ? input.head_view : input.head);
  }
  const HandInput& hand = input.hands[CheckHand(L, 1)];
  const char* kind = luaL_optstring(L, 2, "aim");
  if (std::strcmp(kind, "aim") == 0)
    return PushPose(L, hand.aim);
  if (std::strcmp(kind, "grip") == 0)
    return PushPose(L, hand.grip);
  if (std::strcmp(kind, "pointer") == 0)
    return PushPose(L, hand.pointer);
  if (std::strcmp(kind, "view") == 0)
    return PushPose(L, hand.view);
  if (std::strcmp(kind, "level_view") == 0)
    return PushPose(L, hand.level_view);
  if (std::strcmp(kind, "rig") == 0)
    return PushPose(L, hand.rig);
  return luaL_argerror(
      L, 2, "kind is \"aim\", \"grip\", \"pointer\", \"view\", \"level_view\" or \"rig\"");
}

int VRButton(lua_State* L)
{
  const HandInput& hand = Input(L).hands[CheckHand(L, 1)];
  const char* name = luaL_checkstring(L, 2);
  struct Button
  {
    const char* name;
    bool HandInput::* field;
  };
  static constexpr Button BUTTONS[] = {
      {"primary", &HandInput::primary},
      {"secondary", &HandInput::secondary},
      {"button_3", &HandInput::button_3},
      {"button_4", &HandInput::button_4},
      {"menu", &HandInput::menu},
      {"shoulder", &HandInput::shoulder},
      {"trigger", &HandInput::trigger_button},
      {"squeeze", &HandInput::squeeze_button},
      {"thumbstick", &HandInput::thumbstick_button},
  };
  for (const Button& button : BUTTONS)
  {
    if (std::strcmp(name, button.name) == 0)
    {
      lua_pushboolean(L, hand.*button.field);
      return 1;
    }
  }
  return luaL_argerror(L, 2,
                       "button is primary, secondary, button_3, button_4, menu, shoulder, trigger, "
                       "squeeze or thumbstick");
}

int VRAxis(lua_State* L)
{
  const HandInput& hand = Input(L).hands[CheckHand(L, 1)];
  const char* name = luaL_checkstring(L, 2);
  struct Axis
  {
    const char* name;
    float HandInput::* field;
  };
  static constexpr Axis AXES[] = {
      {"trigger", &HandInput::trigger},
      {"squeeze", &HandInput::squeeze},
      {"squeeze_force", &HandInput::squeeze_force},
      {"thumbstick_x", &HandInput::thumbstick_x},
      {"thumbstick_y", &HandInput::thumbstick_y},
  };
  for (const Axis& axis : AXES)
  {
    if (std::strcmp(name, axis.name) == 0)
    {
      lua_pushnumber(L, hand.*axis.field);
      return 1;
    }
  }
  return luaL_argerror(L, 2,
                       "axis is trigger, squeeze, squeeze_force, thumbstick_x or thumbstick_y");
}

int VRConnected(lua_State* L)
{
  lua_pushboolean(L, Input(L).hands[CheckHand(L, 1)].connected);
  return 1;
}

// vr.raw_velocity(hand) -> linear_valid, lx, ly, lz, angular_valid, ax, ay, az (grip, m/s and
// rad/s in the reference space).
int VRRawVelocity(lua_State* L)
{
  const HandInput& hand = Input(L).hands[CheckHand(L, 1)];
  lua_pushboolean(L, hand.linear_velocity_valid);
  for (const float value : hand.linear_velocity)
    lua_pushnumber(L, value);
  lua_pushboolean(L, hand.angular_velocity_valid);
  for (const float value : hand.angular_velocity)
    lua_pushnumber(L, value);
  return 8;
}

// vr.screen_hit(hand) -> u, v, distance (where the aim ray hits the virtual screen, -1..1), or nil.
int VRScreenHit(lua_State* L)
{
  const HandInput& hand = Input(L).hands[CheckHand(L, 1)];
  if (!hand.screen_hit_valid)
  {
    lua_pushnil(L);
    return 1;
  }
  lua_pushnumber(L, hand.screen_u);
  lua_pushnumber(L, hand.screen_v);
  lua_pushnumber(L, hand.screen_distance);
  return 3;
}

int VRActive(lua_State* L)
{
  lua_pushboolean(L, Input(L).runtime_active);
  return 1;
}

int VRFocused(lua_State* L)
{
  lua_pushboolean(L, Input(L).session_focused);
  return 1;
}

int VRMenuOpen(lua_State* L)
{
  lua_pushboolean(L, Input(L).menu_open);
  return 1;
}

int VRUnitsPerMeter(lua_State* L)
{
  const ScriptContext* context = GetContext(L);
  lua_pushnumber(L, context->env ? context->env->units_per_meter : 1.0);
  return 1;
}

// vr.view_units_per_meter() -> the game units per meter of the "view" poses: the Camera Anchor's
// own scale while it holds the camera, else the profile's.
int VRViewUnitsPerMeter(lua_State* L)
{
  const float upm = Input(L).view_units_per_meter;
  if (upm > 0.0f)
  {
    lua_pushnumber(L, upm);
    return 1;
  }
  return VRUnitsPerMeter(L);
}

// vr.eye_view(eye) -> valid, left, right, up, down, qx, qy, qz, qw: the field of view of eye 0
// (left) or 1 (right) as half-angles in degrees from its axis (left and down negative) and its
// orientation relative to the "view" poses' (the left eye's); valid false before the headset
// reports its views.
int VREyeView(lua_State* L)
{
  const EyeViewInput& eye = Input(L).eyes[CheckHand(L, 1)];
  lua_pushboolean(L, eye.valid);
  constexpr double DEGREES = 57.29577951308232;
  for (const float angle : eye.fov)
    lua_pushnumber(L, angle * DEGREES);
  for (const float value : eye.orientation)
    lua_pushnumber(L, value);
  return 9;
}

// vr.refresh_rate() -> the headset's refresh rate in Hz, or nil without a VR session or before
// the runtime reports it.
int VRRefreshRate(lua_State* L)
{
  const ScriptContext* context = GetContext(L);
  if (context->env && context->env->display_refresh_rate > 0)
    lua_pushnumber(L, context->env->display_refresh_rate);
  else
    lua_pushnil(L);
  return 1;
}

// vr.frame_interpolation() -> whether frame interpolation replays the game's frames (on the
// headset or on a monitor).
int VRFrameInterpolation(lua_State* L)
{
  const ScriptContext* context = GetContext(L);
  lua_pushboolean(L, context->env && context->env->frame_interpolation);
  return 1;
}

// vr.haptic(hand, amplitude 0-1, seconds): a one-shot vibration.
int VRHaptic(lua_State* L)
{
  const int hand = CheckHand(L, 1);
  const double amplitude = luaL_checknumber(L, 2);
  const double seconds = luaL_optnumber(L, 3, 0.05);
  luaL_argcheck(L, seconds >= 0 && seconds <= 2, 3, "0 to 2 seconds");
  const ScriptContext* context = GetContext(L);
  if (context->env && context->env->memory)
  {
    Common::VR::OpenXRInputState::PulseHaptic(static_cast<size_t>(hand),
                                              static_cast<float>(amplitude),
                                              static_cast<int64_t>(seconds * 1e9));
  }
  return 0;
}

// Copies the current value of a VR setting into context->text. False for an unknown key.
bool ReadSetting(ScriptContext* context, const char* key)
{
  const VRSetting* setting = FindVRSetting(key);
  if (!setting)
    return false;
  context->text = Config::GetAsString(setting->location).value_or(setting->default_value);
  return true;
}

// Queues a VR setting change (applied on the host thread to the CurrentRun layer). False with
// context->text set when the key or the value is invalid.
bool RequestSetting(ScriptContext* context, const char* key, const char* value)
{
  const VRSetting* setting = FindVRSetting(key);
  if (!setting)
  {
    context->text = std::string("unknown VR setting ") + key;
    return false;
  }
  const std::optional<std::string> normalized = setting->normalize(value);
  if (!normalized)
  {
    context->text = std::string("invalid value for ") + key + ": " + value;
    return false;
  }
  std::string& last = context->requested_settings[setting->location.key];
  if (last == *normalized)
    return true;
  last = *normalized;
  context->setting_requests.push_back({setting->location.key, *normalized});
  return true;
}

// vr.setting(key) -> the value as a string (e.g. "1.5", "True").
int VRSettingGet(lua_State* L)
{
  const char* key = luaL_checkstring(L, 1);
  ScriptContext* context = GetContext(L);
  if (!ReadSetting(context, key))
    return luaL_argerror(L, 1, "unknown VR setting (the [Graphics.VR] keys, EFBToTextureEnable)");
  lua_pushlstring(L, context->text.data(), context->text.size());
  return 1;
}

// vr.set_setting(key, value): for this session (not saved), applied after the field.
int VRSettingSet(lua_State* L)
{
  const char* key = luaL_checkstring(L, 1);
  const char* value = nullptr;
  if (lua_isboolean(L, 2))
    value = lua_toboolean(L, 2) ? "True" : "False";
  else
    value = luaL_checkstring(L, 2);
  ScriptContext* context = GetContext(L);
  if (!RequestSetting(context, key, value))
    return luaL_error(L, "%s", context->text.c_str());
  return 0;
}

// Raises or lowers one of the patch's override flags. False for an invalid name.
bool SetFlag(ScriptContext* context, const char* name, bool active)
{
  const size_t length = std::strlen(name);
  if (length == 0 || length > 64)
    return false;
  for (size_t i = 0; i < length; ++i)
  {
    const unsigned char c = static_cast<unsigned char>(name[i]);
    if (!std::isalnum(c) && c != '_' && c != '.' && c != '-')
      return false;
  }
  const bool changed =
      active ? context->flags.insert(name).second : context->flags.erase(name) != 0;
  if (changed)
    ++context->flags_generation;
  return true;
}

// vr.set_flag(name[, active]): raises an override flag (lowers it with false). Override entries
// condition on it like on the flags draws raise (condition=<name>); it stays until lowered.
int VRSetFlag(lua_State* L)
{
  const char* name = luaL_checkstring(L, 1);
  const bool active = lua_isnoneornil(L, 2) || lua_toboolean(L, 2);
  if (!SetFlag(GetContext(L), name, active))
    return luaL_argerror(L, 1, "a flag name is 1 to 64 letters, digits, '_', '.' or '-'");
  return 0;
}

// vr.flag(name) -> bool: whether a running patch raised the flag (any patch's, as published
// after the last field's hooks): lets one patch leave a control to another one.
int VRFlag(lua_State* L)
{
  const char* name = luaL_checkstring(L, 1);
  lua_pushboolean(L, VR::PatchFlags::IsSet(name));
  return 1;
}

// vr.set_camera_pitch_source(address | nil): the f32 at `address` holds the sine of the game
// camera's pitch (+ up); the VR view removes that pitch from each frame. nil: no more.
int VRSetCameraPitchSource(lua_State* L)
{
  ScriptContext* context = GetContext(L);
  if (lua_isnoneornil(L, 1))
  {
    context->camera_pitch_source.reset();
    return 0;
  }
  const lua_Integer address = luaL_checkinteger(L, 1);
  if (address < 0x80000000 || address > 0xFFFFFFFC || (address & 3) != 0)
    return luaL_argerror(L, 1, "an aligned address of the game's memory (0x8xxxxxxx, 0x9xxxxxxx)");
  context->camera_pitch_source = static_cast<u32>(address);
  return 0;
}

// vr.camera_pitch_source() -> address or nil: the source the running patches named, whose pitch
// the VR view removes.
int VRCameraPitchSource(lua_State* L)
{
  if (const std::optional<u32> source = VR::CameraPitch::GetSource())
    lua_pushinteger(L, *source);
  else
    lua_pushnil(L);
  return 1;
}

// vr.keep_pointer_on_screen(keep): an aim past the screen's edge holds the VR pointer at that
// edge instead of losing it.
int VRKeepPointerOnScreen(lua_State* L)
{
  GetContext(L)->keep_pointer_on_screen = lua_toboolean(L, 1);
  return 0;
}

// ---- Camera Anchor: the VR camera in a character's head ----

namespace CAM = VR::CameraAnchorMath;

// The axis named by the string field `key` of the table at 1 (`fallback` when absent). False when
// it is not an axis name.
bool ReadAxisField(lua_State* L, const char* key, CAM::Axis fallback, CAM::Axis* out)
{
  *out = fallback;
  const int type = lua_getfield(L, 1, key);
  bool ok = type == LUA_TNIL;
  if (type == LUA_TSTRING)
  {
    if (const std::optional<CAM::Axis> axis = CAM::ParseAxis(lua_tostring(L, -1)))
    {
      *out = *axis;
      ok = true;
    }
  }
  lua_pop(L, 1);
  return ok;
}

// The stick mode named by the field "stick" of the table at 1 (Camera when absent). False when it
// is not a mode name.
bool ReadStickField(lua_State* L, CAM::Stick* out)
{
  *out = CAM::Stick::Camera;
  const int type = lua_getfield(L, 1, "stick");
  bool ok = type == LUA_TNIL;
  if (type == LUA_TSTRING)
  {
    if (const std::optional<CAM::Stick> stick = CAM::ParseStick(lua_tostring(L, -1)))
    {
      *out = *stick;
      ok = true;
    }
  }
  lua_pop(L, 1);
  return ok;
}

// The number field `key` of the table at 1, or nullopt when absent. False when it is not a
// finite number.
bool ReadNumberField(lua_State* L, const char* key, std::optional<double>* out)
{
  out->reset();
  const int type = lua_getfield(L, 1, key);
  bool ok = type == LUA_TNIL;
  if (type == LUA_TNUMBER)
  {
    const double value = lua_tonumber(L, -1);
    ok = std::isfinite(value);
    if (ok)
      *out = value;
  }
  lua_pop(L, 1);
  return ok;
}

// The list field `key` of the table at 1: shader family signatures, 16 hexadecimal digits each,
// at most out->size(). False when it is not such a list. No C++ object outlives a Lua error here.
bool ReadShaderFamilyList(lua_State* L, const char* key, std::array<u64, CAM::MAX_HIDE_KEEP>* out)
{
  out->fill(0);
  const int type = lua_getfield(L, 1, key);
  bool ok = type == LUA_TNIL;
  if (type == LUA_TTABLE)
  {
    const lua_Integer count = luaL_len(L, -1);
    ok = count >= 0 && static_cast<size_t>(count) <= out->size();
    for (lua_Integer i = 1; ok && i <= count; ++i)
    {
      lua_geti(L, -1, i);
      size_t length = 0;
      const char* text = lua_type(L, -1) == LUA_TSTRING ? lua_tolstring(L, -1, &length) : nullptr;
      u64 value = 0;
      ok = text != nullptr && length == 16;
      for (size_t c = 0; ok && c < length; ++c)
      {
        const char ch = text[c];
        const int digit = ch >= '0' && ch <= '9' ? ch - '0' :
                          ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 :
                          ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 :
                                                   -1;
        ok = digit >= 0;
        value = (value << 4) | static_cast<u64>(digit & 0xF);
      }
      ok = ok && value != 0;
      if (ok)
        (*out)[static_cast<size_t>(i - 1)] = value;
      lua_pop(L, 1);
    }
  }
  lua_pop(L, 1);
  return ok;
}

// vr.set_camera_anchor_options{rotation=, yaw=, right=, up=, forward=, upm=, up_axis=,
// forward_axis=, bone_up_axis=, smoothing=, heading_smoothing=, hide_radius=, hide_below=,
// hide_keep=, stick=, stick_lead=, stick_turn_speed=}: how the anchors of
// vr.set_camera_anchor_matrices are composed. Restarts the smoothing.
int VRSetCameraAnchorOptions(lua_State* L)
{
  luaL_checktype(L, 1, LUA_TTABLE);
  CAM::Options options;
  const int type = lua_getfield(L, 1, "rotation");
  bool rotation_ok = type == LUA_TNIL;
  if (type == LUA_TSTRING)
  {
    if (const std::optional<CAM::Rotation> rotation = CAM::ParseRotation(lua_tostring(L, -1)))
    {
      options.rotation = *rotation;
      rotation_ok = true;
    }
  }
  lua_pop(L, 1);
  if (!rotation_ok)
    return luaL_argerror(L, 1, "rotation is \"level\", \"fixed\", \"full\", \"camera\" or \"yaw\"");
  if (!ReadAxisField(L, "up_axis", CAM::Axis::Y, &options.up_axis) ||
      !ReadAxisField(L, "forward_axis", CAM::Axis::Z, &options.forward_axis) ||
      !ReadAxisField(L, "bone_up_axis", CAM::Axis::Y, &options.bone_up_axis))
  {
    return luaL_argerror(L, 1, "an axis is \"x\", \"y\", \"z\", \"-x\", \"-y\" or \"-z\"");
  }
  if (!ReadStickField(L, &options.stick))
    return luaL_argerror(L, 1, "stick is \"camera\", \"facing\", \"view\" or \"head\"");
  std::optional<double> yaw, right, up, forward, upm, smoothing, heading_smoothing, hide_radius,
      hide_below, stick_lead, stick_turn_speed;
  if (!ReadNumberField(L, "yaw", &yaw) || !ReadNumberField(L, "right", &right) ||
      !ReadNumberField(L, "up", &up) || !ReadNumberField(L, "forward", &forward) ||
      !ReadNumberField(L, "upm", &upm) || !ReadNumberField(L, "smoothing", &smoothing) ||
      !ReadNumberField(L, "heading_smoothing", &heading_smoothing) ||
      !ReadNumberField(L, "hide_radius", &hide_radius) ||
      !ReadNumberField(L, "hide_below", &hide_below) ||
      !ReadNumberField(L, "stick_lead", &stick_lead) ||
      !ReadNumberField(L, "stick_turn_speed", &stick_turn_speed))
  {
    return luaL_argerror(L, 1,
                         "yaw, right, up, forward, upm, the smoothings, the hide, stick_lead and "
                         "stick_turn_speed are numbers");
  }
  options.yaw_deg = static_cast<float>(yaw.value_or(0.0));
  options.hide_radius = static_cast<float>(hide_radius.value_or(0.0));
  options.hide_below = static_cast<float>(hide_below.value_or(-1.0));
  if (!ReadShaderFamilyList(L, "hide_keep", &options.hide_keep))
  {
    return luaL_argerror(L, 1,
                         "hide_keep is a list of up to 4 shader family signatures (16 "
                         "hexadecimal digits each)");
  }
  options.stick_lead = static_cast<float>(std::clamp(stick_lead.value_or(0.0), 0.0, 4.0));
  options.stick_turn_speed =
      static_cast<float>(std::clamp(stick_turn_speed.value_or(0.0), 0.0, 720.0));
  options.offset_m = {static_cast<float>(right.value_or(0.0)), static_cast<float>(up.value_or(0.0)),
                      static_cast<float>(forward.value_or(0.0))};
  ScriptContext* context = GetContext(L);
  context->camera_anchor_options = options;
  context->camera_anchor_units_per_meter = static_cast<float>(upm.value_or(0.0));
  context->camera_anchor_smoothing.reset();
  if (smoothing)
    context->camera_anchor_smoothing = static_cast<float>(*smoothing);
  context->camera_anchor_heading_smoothing.reset();
  if (heading_smoothing)
    context->camera_anchor_heading_smoothing = static_cast<float>(*heading_smoothing);
  context->camera_anchor_state.Reset();
  return 0;
}

// vr.set_camera_anchor(r00, r01, r02, tx, r10, ..., tz): this field's anchor, composed by the
// patch: the camera rig in game view space (its axes are the 3x3's columns, its position the
// translation, game units).
int VRSetCameraAnchor(lua_State* L)
{
  CAM::Mtx34 m;
  for (int i = 0; i < 12; ++i)
    m[i] = static_cast<float>(luaL_checknumber(L, i + 1));
  if (!CAM::IsFinite(m))
    return luaL_error(L, "vr.set_camera_anchor: the numbers must be finite");
  ScriptContext* context = GetContext(L);
  CAM::Anchor anchor;
  anchor.position = CAM::Translation(m);
  anchor.rotation = CAM::Basis(m);
  anchor.units_per_meter = context->camera_anchor_units_per_meter;
  // The rig's own Y is the up its heading is measured about.
  const CAM::Stick stick = context->camera_anchor_options.stick;
  anchor.stick_turn = stick != CAM::Stick::Camera && context->camera_anchor_stick;
  anchor.stick_yaw =
      CAM::RigYaw(anchor.rotation, {anchor.rotation[1], anchor.rotation[4], anchor.rotation[7]});
  anchor.stick_head = stick == CAM::Stick::Head;
  anchor.stick_hold = true;
  context->camera_anchor = anchor;
  return 0;
}

// The GameCube Mtx at `address`, or an explanation.
bool ReadMtx34(const MemoryAccess& memory, u32 address, CAM::Mtx34* out, const char* what,
               std::string* reason)
{
  if ((address & 3) != 0 || !memory.IsRAM(address, 48))
  {
    *reason = fmt::format("the {} at {:08X} is not in the game's memory", what, address);
    return false;
  }
  for (u32 i = 0; i < 12; ++i)
  {
    const std::optional<u32> word = memory.Read32(address + i * 4);
    if (!word)
    {
      *reason = fmt::format("the {} at {:08X} is not readable", what, address);
      return false;
    }
    (*out)[i] = std::bit_cast<float>(*word);
  }
  if (!CAM::IsPlausibleTransform(*out))
  {
    *reason = fmt::format("the {} at {:08X} is not a transform", what, address);
    return false;
  }
  return true;
}

// Reads the matrices and composes this field's anchor. Warns once per load when it fails.
// `head_given`: the head's matrix itself instead of reading it at head_address.
bool ComposeCameraAnchor(ScriptContext* context, lua_Integer head_address,
                         lua_Integer camera_address, CAM::CameraKind kind,
                         std::optional<lua_Integer> heading_address,
                         const CAM::Mtx34* head_given = nullptr)
{
  const ScriptEnvironment* env = context->env;
  if (!env || !env->memory)
    return false;
  const auto to_address = [](lua_Integer address) {
    return address >= 0 && address <= 0xFFFFFFFF ? static_cast<u32>(address) : 0u;
  };
  std::string reason;
  CAM::Mtx34 head, camera, heading;
  bool ok = true;
  if (head_given)
  {
    head = *head_given;
    if (!CAM::IsPlausibleTransform(head))
    {
      ok = false;
      reason = "the head matrix given is not a transform";
    }
  }
  else
  {
    ok = ReadMtx34(*env->memory, to_address(head_address), &head, "head", &reason);
  }
  ok = ok && ReadMtx34(*env->memory, to_address(camera_address), &camera, "camera", &reason);
  if (ok && heading_address)
  {
    ok = ReadMtx34(*env->memory, to_address(*heading_address), &heading, "heading bone", &reason);
  }
  std::optional<CAM::Mtx34> view;
  if (ok)
  {
    view = CAM::ViewFromCamera(camera, kind);
    if (!view)
    {
      ok = false;
      reason = "the camera matrix cannot be inverted";
    }
  }
  std::optional<CAM::Anchor> anchor;
  if (ok)
  {
    // After a gap (a menu, a cutscene) the smoothing starts over: the view snaps into the head.
    if (env->field > context->camera_anchor_field + 30 || env->field < context->camera_anchor_field)
      context->camera_anchor_state.Reset();
    context->camera_anchor_field = env->field;
    CAM::Options options = context->camera_anchor_options;
    options.smoothing =
        context->camera_anchor_smoothing.value_or(static_cast<float>(env->camera_anchor_smoothing));
    options.heading_smoothing =
        context->camera_anchor_heading_smoothing.value_or(options.smoothing);
    const float upm = context->camera_anchor_units_per_meter > 0.0f ?
                          context->camera_anchor_units_per_meter :
                          static_cast<float>(env->units_per_meter);
    anchor = CAM::Compose(head, heading_address ? &heading : nullptr, *view, options, upm,
                          &context->camera_anchor_state, StickTurn::TakeTurnDegrees());
    if (!anchor)
      reason = "no heading: the forward axis points along the up axis";
  }
  if (!anchor)
  {
    if (!context->warned_camera_anchor)
    {
      context->warned_camera_anchor = true;
      AppendLog(context, 1, "vr.set_camera_anchor_matrices: " + reason + " (warned once)");
    }
    return false;
  }
  anchor->units_per_meter = context->camera_anchor_units_per_meter;
  anchor->stick_turn = anchor->stick_turn && context->camera_anchor_stick;
  context->camera_anchor = *anchor;
  context->camera_anchor_pairs.reset();
  if (context->camera_anchor_ring_entries > 0)
  {
    context->camera_anchor_pairs =
        CAM::FramePairs{context->camera_anchor_ring, context->camera_anchor_ring_entries, *view,
                        heading_address ? heading : head};
  }
  return true;
}

// vr.set_camera_anchor_frames(ring, entries): the ring of frame pairs a code cave of the patch
// records in its scratch memory (CameraAnchorMath::FramePairs), kept until the next call; entries
// 0 or nil: none. The engine moves each frame's anchor onto the pair recorded before the frame.
int VRSetCameraAnchorFrames(lua_State* L)
{
  ScriptContext* context = GetContext(L);
  const lua_Integer entries = luaL_optinteger(L, 2, 0);
  if (entries <= 0)
  {
    context->camera_anchor_ring = 0;
    context->camera_anchor_ring_entries = 0;
    return 0;
  }
  if (entries > CAM::MAX_FRAME_PAIRS)
    return luaL_argerror(L, 2, "1 to 16 entries");
  const lua_Integer ring = luaL_checkinteger(L, 1);
  const u64 size = static_cast<u64>(entries) * CAM::FRAME_PAIR_SIZE;
  if (ring < 0 || (ring & 3) != 0 || ring < context->scratch_base ||
      static_cast<u64>(ring) + size >
          static_cast<u64>(context->scratch_base) + context->scratch_size)
  {
    return luaL_argerror(L, 1, "a word-aligned ring in the patch's scratch memory");
  }
  context->camera_anchor_ring = static_cast<u32>(ring);
  context->camera_anchor_ring_entries = static_cast<u32>(entries);
  return 0;
}

// vr.set_camera_anchor_matrices(head, camera, kind [, heading]) -> bool: this field's anchor from
// the head bone's world transform (its address, or a table of its 12 numbers) and the game
// camera's matrix ("view": world -> view, "world": the camera's transform), the heading from
// another bone's transform when given.
int VRSetCameraAnchorMatrices(lua_State* L)
{
  std::optional<CAM::Mtx34> head_given;
  lua_Integer head = 0;
  if (lua_istable(L, 1))
  {
    head_given.emplace();
    for (int i = 0; i < 12; ++i)
    {
      lua_rawgeti(L, 1, i + 1);
      if (!lua_isnumber(L, -1))
        return luaL_argerror(L, 1, "a matrix address or a table of 12 numbers");
      (*head_given)[i] = static_cast<float>(lua_tonumber(L, -1));
      lua_pop(L, 1);
    }
  }
  else
  {
    head = luaL_checkinteger(L, 1);
  }
  const lua_Integer camera = luaL_checkinteger(L, 2);
  const std::optional<CAM::CameraKind> kind = CAM::ParseCameraKind(luaL_optstring(L, 3, "view"));
  if (!kind)
    return luaL_argerror(L, 3, "\"view\" (world -> view) or \"world\" (the camera's transform)");
  std::optional<lua_Integer> heading;
  if (!lua_isnoneornil(L, 4))
    heading = luaL_checkinteger(L, 4);
  lua_pushboolean(L, ComposeCameraAnchor(GetContext(L), head, camera, *kind, heading,
                                         head_given ? &*head_given : nullptr));
  return 1;
}

// vr.set_interpolation_camera(matrix [, kind [, cuts]]) -> bool: this field's game camera for frame
// interpolation (VR::InterpolationCameraSource), a GameCube Mtx at an address or a table of its 12
// numbers (rows first): kind "view" (default: world -> view, what the game multiplies its models
// by) or "world" (the camera's transform); cuts "travel" (default) or "jumps" (CutRule). False
// (one warning per load) when it is not readable or not a transform.
int VRSetInterpolationCamera(lua_State* L)
{
  ScriptContext* context = GetContext(L);
  const std::optional<CAM::CameraKind> kind = CAM::ParseCameraKind(luaL_optstring(L, 2, "view"));
  if (!kind)
    return luaL_argerror(L, 2, "\"view\" (world -> view) or \"world\" (the camera's transform)");
  const std::string_view cuts = luaL_optstring(L, 3, "travel");
  if (cuts != "travel" && cuts != "jumps")
    return luaL_argerror(L, 3, "\"travel\" or \"jumps\"");
  CAM::Mtx34 camera;
  std::string reason;
  bool ok = true;
  if (lua_istable(L, 1))
  {
    for (int i = 0; i < 12; ++i)
    {
      lua_rawgeti(L, 1, i + 1);
      if (!lua_isnumber(L, -1))
        return luaL_argerror(L, 1, "a matrix address or a table of 12 numbers");
      camera[i] = static_cast<float>(lua_tonumber(L, -1));
      lua_pop(L, 1);
    }
    if (!CAM::IsPlausibleTransform(camera))
    {
      ok = false;
      reason = "the matrix given is not a transform";
    }
  }
  else
  {
    const lua_Integer address = luaL_checkinteger(L, 1);
    const ScriptEnvironment* env = context->env;
    if (!env || !env->memory)
    {
      lua_pushboolean(L, false);
      return 1;
    }
    ok = ReadMtx34(*env->memory,
                   address >= 0 && address <= 0xFFFFFFFF ? static_cast<u32>(address) : 0u, &camera,
                   "camera", &reason);
  }
  std::optional<CAM::Mtx34> view;
  if (ok)
  {
    view = CAM::ViewFromCamera(camera, *kind);
    if (!view)
      reason = "the camera matrix cannot be inverted";
  }
  if (!view)
  {
    if (!context->warned_interpolation_camera)
    {
      context->warned_interpolation_camera = true;
      AppendLog(context, 1, "vr.set_interpolation_camera: " + reason + " (warned once)");
    }
    lua_pushboolean(L, false);
    return 1;
  }
  context->interpolation_camera = *view;
  context->interpolation_camera_cuts = cuts == "jumps" ?
                                           VR::InterpolationCameraSource::CutRule::Jumps :
                                           VR::InterpolationCameraSource::CutRule::Travel;
  lua_pushboolean(L, true);
  return 1;
}

// vr.set_camera_anchor_stick(enabled): whether the options' stick mode turns the main stick (kept
// until the next call); false while the game reads the stick for something else than moving its
// character: a menu, a dialog, a cutscene.
int VRSetCameraAnchorStick(lua_State* L)
{
  luaL_checktype(L, 1, LUA_TBOOLEAN);
  GetContext(L)->camera_anchor_stick = lua_toboolean(L, 1) != 0;
  return 0;
}

// vr.camera_anchor_active() -> bool: a Camera Anchor applies (the setting is on, a VR session
// runs in stereo).
int VRCameraAnchorActive(lua_State* L)
{
  const ScriptContext* context = GetContext(L);
  lua_pushboolean(L, context->env && context->env->camera_anchor_active);
  return 1;
}

// vr.camera_anchor() -> r00, r01, r02, tx, r10, ..., tz, or nil: the anchor this patch composed in
// this field (vr.set_camera_anchor*), in game view space: columns = the rig's axes, translation
// its position (game units).
int VRCameraAnchor(lua_State* L)
{
  const ScriptContext* context = GetContext(L);
  if (!context->camera_anchor)
  {
    lua_pushnil(L);
    return 1;
  }
  const CAM::Anchor& anchor = *context->camera_anchor;
  for (int r = 0; r < 3; ++r)
  {
    for (int c = 0; c < 3; ++c)
      lua_pushnumber(L, anchor.rotation[r * 3 + c]);
    lua_pushnumber(L, anchor.position[r]);
  }
  return 12;
}

// vr.clear_flags(): lowers every flag of the patch.
int VRClearFlags(lua_State* L)
{
  ScriptContext* context = GetContext(L);
  if (!context->flags.empty())
  {
    context->flags.clear();
    ++context->flags_generation;
  }
  return 0;
}
}  // namespace

void RegisterVRBindings(lua_State* L)
{
  static constexpr luaL_Reg FUNCTIONS[] = {
      {"raw_pose", VRRawPose},
      {"button", VRButton},
      {"axis", VRAxis},
      {"connected", VRConnected},
      {"raw_velocity", VRRawVelocity},
      {"screen_hit", VRScreenHit},
      {"active", VRActive},
      {"focused", VRFocused},
      {"menu_open", VRMenuOpen},
      {"units_per_meter", VRUnitsPerMeter},
      {"view_units_per_meter", VRViewUnitsPerMeter},
      {"eye_view", VREyeView},
      {"refresh_rate", VRRefreshRate},
      {"frame_interpolation", VRFrameInterpolation},
      {"haptic", VRHaptic},
      {"setting", VRSettingGet},
      {"set_setting", VRSettingSet},
      {"set_flag", VRSetFlag},
      {"clear_flags", VRClearFlags},
      {"flag", VRFlag},
      {"set_camera_pitch_source", VRSetCameraPitchSource},
      {"camera_pitch_source", VRCameraPitchSource},
      {"keep_pointer_on_screen", VRKeepPointerOnScreen},
      {"set_camera_anchor_options", VRSetCameraAnchorOptions},
      {"set_camera_anchor", VRSetCameraAnchor},
      {"set_camera_anchor_matrices", VRSetCameraAnchorMatrices},
      {"set_camera_anchor_stick", VRSetCameraAnchorStick},
      {"camera_anchor_active", VRCameraAnchorActive},
      {"camera_anchor", VRCameraAnchor},
      {"set_camera_anchor_frames", VRSetCameraAnchorFrames},
      {"set_interpolation_camera", VRSetInterpolationCamera},
      {nullptr, nullptr},
  };
  luaL_newlib(L, FUNCTIONS);
  lua_setglobal(L, "vr");
}
}  // namespace VRPatch
