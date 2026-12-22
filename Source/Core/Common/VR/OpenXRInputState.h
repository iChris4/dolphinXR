// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>

namespace Common::VR
{
struct OpenXRPoseState
{
  bool valid = false;
  std::array<float, 3> position{};
  std::array<float, 4> orientation{0.0f, 0.0f, 0.0f, 1.0f};
};

// One eye's view as the headset renders it, relative to OpenXRInputSnapshot::head_view_pose
// (whose orientation is the left eye's): canted displays (PSVR2) turn the eyes outward.
struct OpenXREyeViewState
{
  bool valid = false;
  // The field of view's half-angles in radians from the eye's axis: left and down negative.
  float angle_left = 0.0f;
  float angle_right = 0.0f;
  float angle_up = 0.0f;
  float angle_down = 0.0f;
  // x, y, z, w relative to head_view_pose's orientation.
  std::array<float, 4> orientation{0.0f, 0.0f, 0.0f, 1.0f};
};

struct OpenXRVelocityState
{
  bool linear_valid = false;
  bool angular_valid = false;
  std::array<float, 3> linear{};
  std::array<float, 3> angular{};
};

// Where the controller's aim ray intersects the VR virtual screen (the ortho 2D screen in
// immersive mode, or the flat panel quad in flat-screen mode). Computed by OpenXRManager on
// the frame thread with the exact same transform chain the renderer uses to place the screen,
// so u/v are an absolute "what the user is aiming at" — the Wii IR pointer maps to it 1:1.
struct OpenXRScreenHit
{
  bool valid = false;      // Aim ray hits the screen plane in front of the controller
  float u = 0.0f;          // -1..+1 across the screen width, +right (may exceed ±1 off-screen)
  float v = 0.0f;          // -1..+1 across the screen height, +up
  float distance_m = 0.0f; // Controller-to-screen distance along the aim ray, in meters
};

struct OpenXRControllerState
{
  bool connected = false;
  bool primary_button = false;
  bool secondary_button = false;
  bool button_3 = false;
  bool button_4 = false;
  bool menu_button = false;
  bool shoulder_button = false;
  bool trigger_button = false;
  bool squeeze_button = false;
  bool thumbstick_button = false;
  float trigger_value = 0.0f;
  // The grip, 0 to 1: how hard it is squeezed on a Valve Index controller, which is held by a strap
  // (its grip reads as closed whenever a hand is around it), how far it is pulled on the others.
  float squeeze_value = 0.0f;
  // Only of a controller that measures it (Valve Index).
  float squeeze_force = 0.0f;
  float thumbstick_x = 0.0f;
  float thumbstick_y = 0.0f;
  // A trackpad beside the thumbstick (Valve Index): where the finger is, centred without one, and
  // how hard it presses. A controller with only a trackpad (Vive) has it as its thumbstick.
  bool has_trackpad = false;
  float trackpad_x = 0.0f;
  float trackpad_y = 0.0f;
  float trackpad_force = 0.0f;
  OpenXRPoseState aim_pose;
  // Aim pose at the input sample time (measured "now") instead of the predicted display time.
  // Pointing UIs ray-cast with it: prediction extrapolates fast wrist motion and sprays the ray.
  OpenXRPoseState pointer_pose;
  OpenXRPoseState grip_pose;
  OpenXRVelocityState grip_velocity;
  OpenXRScreenHit screen_hit;
  // The aim pose relative to the game camera, in meters (+X right, +Y up, -Z forward of the
  // camera): the same chain the Controller Anchor and the eyes use (recenter, camera height and
  // forward, Camera Anchor). Invalid in flat-screen mode, where there is no game view to match.
  OpenXRPoseState view_pose;
  // The same without the game camera's pitch that the VR view removes (a VR patch's camera pitch
  // source): relative to the camera's level frame. Equal to view_pose without a source.
  OpenXRPoseState level_view_pose;
  // The aim pose relative to the camera rig, in meters, before the Camera Anchor (rig axes: +X
  // right, +Y up, -Z forward, from the eyes' home position). view_pose is the latched anchor
  // times this: a VR patch that composes its own anchor uses it with that anchor, the one of the
  // game state it reads. Invalid in flat-screen mode.
  OpenXRPoseState rig_pose;
  // The screen's up axis in the reference space (unit; +Y while the screen stands upright). The
  // virtual screen is turned up about the reference space's X axis by the Lean Back Angle and by
  // that pitch, the flat panel by the Lean Back Angle about its own: the Wii Remote's tilt is read
  // against the screen, as its pointer is.
  std::array<float, 3> screen_up{0.0f, 1.0f, 0.0f};

  // Whether a button is pressed, the analog trigger, squeeze, stick and trackpad values aside.
  // Every button is listed here and in ReleaseControls, so that a check of the controller at rest
  // cannot miss one.
  bool AnyButtonPressed() const
  {
    return primary_button || secondary_button || button_3 || button_4 || menu_button ||
           shoulder_button || trigger_button || squeeze_button || thumbstick_button;
  }

  // What a controller at rest reads: buttons released, trigger and squeeze let go, the stick
  // centred, the trackpad untouched and no motion. The poses are kept.
  void ReleaseControls()
  {
    primary_button = false;
    secondary_button = false;
    button_3 = false;
    button_4 = false;
    menu_button = false;
    shoulder_button = false;
    trigger_button = false;
    squeeze_button = false;
    thumbstick_button = false;
    trigger_value = 0.0f;
    squeeze_value = 0.0f;
    squeeze_force = 0.0f;
    thumbstick_x = 0.0f;
    thumbstick_y = 0.0f;
    trackpad_x = 0.0f;
    trackpad_y = 0.0f;
    trackpad_force = 0.0f;
    grip_velocity = {};
  }
};

// In-game VR menu state, decided on the input thread from the raw controller state.
struct OpenXRMenuInput
{
  bool open = false;
  // Game-facing input reads as neutral: the menu is open, or a button pressed while it was
  // open (including the one that closed it) is still held.
  bool input_withheld = false;
  // The menu is capturing a VR controller input to bind to an emulated control: the menu's own
  // buttons are suspended.
  bool binding_capture = false;
  // Increments each time the menu opens.
  uint32_t open_serial = 0;
  // Per hand (0 = left, 1 = right): monotonic counts of select presses/releases (trigger or
  // A/X) and the accumulated scroll in wheel steps. Readers diff them against their previous
  // read, so a click shorter than the reader's frame is never lost.
  std::array<uint32_t, 2> select_presses{};
  std::array<uint32_t, 2> select_releases{};
  std::array<float, 2> wheel_steps{};
};

struct OpenXRInputSnapshot
{
  std::array<OpenXRControllerState, 2> controllers{};
  OpenXRPoseState head_pose;  // HMD head orientation for IR pointer reference
  // The center of the eyes relative to the game camera, in meters, by the chain of
  // OpenXRControllerState::view_pose: where the eyes render from. Invalid in flat-screen mode.
  OpenXRPoseState head_view_pose;
  // The game units per meter the view poses were computed with (the Camera Anchor's own scale
  // while it holds the camera); 0 before any.
  float view_units_per_meter = 0.0f;
  // The center of the eyes relative to the camera rig (OpenXRControllerState::rig_pose).
  OpenXRPoseState head_rig_pose;
  // The left and right eyes' views (fields of view and orientations relative to head_view_pose).
  std::array<OpenXREyeViewState, 2> eye_views{};
  bool runtime_active = false;
  uint64_t generation = 0;
  std::array<std::string, 2> interaction_profiles;  // Active profile path per hand
  bool session_focused = false;
  // XrTime (nanoseconds) the poses/velocities were sampled at. Consumers differentiating
  // velocities should use deltas of this instead of wall-clock time. 0 when unavailable.
  int64_t sample_time_ns = 0;
  OpenXRMenuInput menu;
};

struct OpenXRHapticsState
{
  std::array<float, 2> amplitude{};
  // One-shot UI pulses (VR menu clicks), consumed by the input thread.
  std::array<float, 2> pulse_amplitude{};
  std::array<int64_t, 2> pulse_duration_ns{};
};

class OpenXRInputState final
{
public:
  // The raw controller state, for the VR menu, controller-bound rendering (Controller Anchor)
  // and diagnostics.
  static OpenXRInputSnapshot GetSnapshot()
  {
    std::lock_guard lk(s_state_mutex);
    return s_state;
  }

  // What the emulated controllers see. While the VR menu withholds input, buttons and sticks
  // read as released and the poses stay where they were when the menu opened, so motion reads
  // as at rest and the Wii pointer holds still.
  static OpenXRInputSnapshot GetGameSnapshot()
  {
    std::lock_guard lk(s_state_mutex);
    if (!s_state.menu.input_withheld)
      return s_state;

    OpenXRInputSnapshot snapshot = s_state;
    for (size_t hand = 0; hand < snapshot.controllers.size(); ++hand)
    {
      OpenXRControllerState& controller = snapshot.controllers[hand];
      const OpenXRControllerState& frozen = s_frozen_controllers[hand];
      controller.ReleaseControls();
      controller.aim_pose = frozen.aim_pose;
      controller.view_pose = frozen.view_pose;
      controller.level_view_pose = frozen.level_view_pose;
      controller.rig_pose = frozen.rig_pose;
      controller.screen_up = frozen.screen_up;
      controller.pointer_pose = frozen.pointer_pose;
      controller.grip_pose = frozen.grip_pose;
      controller.screen_hit = frozen.screen_hit;
    }
    return snapshot;
  }

  static void SetControllers(const std::array<OpenXRControllerState, 2>& controllers,
                             bool runtime_active,
                             const OpenXRPoseState& head_pose = {})
  {
    std::lock_guard lk(s_state_mutex);
    s_state.controllers = controllers;
    s_state.head_pose = head_pose;
    s_state.runtime_active = runtime_active;
    ++s_state.generation;
  }

  static void SetControllers(const std::array<OpenXRControllerState, 2>& controllers,
                             bool runtime_active, const OpenXRPoseState& head_pose,
                             const OpenXRPoseState& head_view_pose,
                             const std::array<std::string, 2>& profiles, bool focused,
                             int64_t sample_time_ns = 0, const OpenXRMenuInput& menu = {},
                             float view_units_per_meter = 0.0f,
                             const OpenXRPoseState& head_rig_pose = {},
                             const std::array<OpenXREyeViewState, 2>& eye_views = {})
  {
    std::lock_guard lk(s_state_mutex);
    // Freeze the last sample from before input was withheld: the sample that opened the
    // menu already carries the press.
    if (menu.input_withheld && !s_state.menu.input_withheld)
      s_frozen_controllers = s_state.controllers;
    s_state.menu = menu;
    s_state.controllers = controllers;
    s_state.head_pose = head_pose;
    s_state.head_view_pose = head_view_pose;
    s_state.view_units_per_meter = view_units_per_meter;
    s_state.head_rig_pose = head_rig_pose;
    s_state.eye_views = eye_views;
    s_state.runtime_active = runtime_active;
    s_state.interaction_profiles = profiles;
    s_state.session_focused = focused;
    s_state.sample_time_ns = sample_time_ns;
    ++s_state.generation;
  }

  static std::string GetDiagnosticString()
  {
    std::lock_guard lk(s_state_mutex);
    std::string result;
    result += s_state.session_focused ? "Session: FOCUSED\n" : "Session: NOT FOCUSED\n";
    for (int i = 0; i < 2; ++i)
    {
      const char* hand = i == 0 ? "Left" : "Right";
      const auto& profile = s_state.interaction_profiles[i];
      result += std::string(hand) + " Profile: " +
                (profile.empty() ? "<none>" : profile) + "\n";
      result += std::string(hand) + ": " +
                (s_state.controllers[i].connected ? "Connected" : "Not connected") + "\n";
    }
    return result;
  }

  static void Reset()
  {
    std::lock_guard lk(s_state_mutex);
    s_state = {};
    s_haptics = {};
    ++s_state.generation;
  }

  static OpenXRHapticsState GetHaptics()
  {
    std::lock_guard lk(s_state_mutex);
    return s_haptics;
  }

  static void SetRumble(float amplitude)
  {
    SetRumble(amplitude, amplitude);
  }

  static void SetRumble(float left_amplitude, float right_amplitude)
  {
    std::lock_guard lk(s_state_mutex);
    s_haptics.amplitude[0] = Clamp01(left_amplitude);
    s_haptics.amplitude[1] = Clamp01(right_amplitude);
  }

  static void SetRumbleForHand(std::size_t hand_index, float amplitude)
  {
    if (hand_index >= s_haptics.amplitude.size())
      return;

    std::lock_guard lk(s_state_mutex);
    s_haptics.amplitude[hand_index] = Clamp01(amplitude);
  }

  // Queue a single short vibration on one hand (UI feedback), independent of game rumble.
  static void PulseHaptic(std::size_t hand_index, float amplitude, int64_t duration_ns)
  {
    if (hand_index >= s_haptics.pulse_amplitude.size())
      return;

    std::lock_guard lk(s_state_mutex);
    s_haptics.pulse_amplitude[hand_index] = Clamp01(amplitude);
    s_haptics.pulse_duration_ns[hand_index] = duration_ns;
  }

  // Returns the haptics state and clears the queued one-shot pulses.
  static OpenXRHapticsState TakeHaptics()
  {
    std::lock_guard lk(s_state_mutex);
    const OpenXRHapticsState haptics = s_haptics;
    s_haptics.pulse_amplitude = {};
    s_haptics.pulse_duration_ns = {};
    return haptics;
  }

private:
  static float Clamp01(float value)
  {
    if (value < 0.0f)
      return 0.0f;
    if (value > 1.0f)
      return 1.0f;
    return value;
  }

  static inline std::mutex s_state_mutex;
  static inline OpenXRInputSnapshot s_state{};
  static inline std::array<OpenXRControllerState, 2> s_frozen_controllers{};
  static inline OpenXRHapticsState s_haptics{};
};

// While it lives, the inputs of the OpenXR device (ControllerInterface) read `snapshot` on this
// thread, in place of what the game gets. For a panel in the headset, which shows and detects what
// is pressed while the game's input is withheld: the game and its other inputs notice nothing.
class OpenXRInputPreview final
{
public:
  explicit OpenXRInputPreview(const OpenXRInputSnapshot& snapshot)
      : m_previous(std::exchange(s_current, &snapshot))
  {
  }
  ~OpenXRInputPreview() { s_current = m_previous; }

  OpenXRInputPreview(const OpenXRInputPreview&) = delete;
  OpenXRInputPreview& operator=(const OpenXRInputPreview&) = delete;

  // Null without one on this thread.
  static const OpenXRInputSnapshot* GetCurrent() { return s_current; }

private:
  const OpenXRInputSnapshot* const m_previous;
  static inline thread_local const OpenXRInputSnapshot* s_current = nullptr;
};
}  // namespace Common::VR

#endif  // ENABLE_VR
