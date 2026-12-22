// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <array>
#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

#include "VideoCommon/VR/VRControllerProfiles.h"
#include "VideoCommon/VR/VRMappingModel.h"
#include "VideoCommon/VR/VRStagedController.h"

namespace Common::VR
{
struct OpenXRInputSnapshot;
}
namespace ciface::Core
{
class InputDetector;
}

namespace VR
{
class OpenXRManager;

// The mapping of an emulated controller, or of the hotkeys, on a panel in the headset: what both VR
// controllers do, the profiles, and a row per control, to bind or clear it, which shows what it
// reads. It is most of the controller mapper, and the Controls tab of the in-game menu and of the
// game library.
//
// It changes a StagedController. What becomes of the changes is up to the owner.
class MappingPanel
{
public:
  explicit MappingPanel(std::unique_ptr<StagedController> controller);
  ~MappingPanel();

  // Draws all of it, `height` high and as wide as there is room. `input` is what the controllers
  // read (not what a game gets). Returns whether the staged controller was changed.
  bool Draw(OpenXRManager& manager, const Common::VR::OpenXRInputSnapshot& input, float height);

  // Whether it waits for the input to use for a control. The lasers do not click meanwhile.
  bool IsCapturing() const { return m_capture_phase != CapturePhase::Idle; }
  // Before the panel is hidden.
  void CancelCapture(OpenXRManager& manager);

  // Something to tell since the last call: what was done, or what a capture waits for.
  std::optional<std::string> TakeStatus();
  // Whether there are more bindings than what fits.
  bool Scrolls() const { return m_scrolls; }

  StagedController& GetController() { return *m_controller; }
  // The profiles are listed at the start, and after a save.
  void FindProfiles();

private:
  using Clock = NeutralGate::Clock;

  enum class CapturePhase
  {
    Idle,
    // The click that started the capture, and anything else, must be released first.
    WaitingForNeutral,
    Detecting,
  };

  void BeginCapture(OpenXRManager& manager, size_t index);
  void EndCapture(OpenXRManager& manager, std::string status);
  void SetCapturePhase(CapturePhase phase);
  void UpdateCapture(OpenXRManager& manager, const Common::VR::OpenXRInputSnapshot& input);
  float GetCaptureTimeLeft() const;

  void DrawTopCards(const Common::VR::OpenXRInputSnapshot& input);
  void DrawVRController(ImDrawList* list, const ImVec2& min, const ImVec2& size,
                        const Common::VR::OpenXRInputSnapshot& input, size_t hand);
  void DrawProfiles(ImDrawList* list, const ImVec2& min, const ImVec2& size);
  void LoadProfile(const ControllerProfile& profile);
  void SaveProfile(const ControllerProfile& profile);
  void DrawTabs(OpenXRManager& manager, float bottom);
  void DrawGroups(OpenXRManager& manager, const StagedController::Tab& tab, float height);
  void DrawGroup(OpenXRManager& manager, const StagedController::Group& group, const ImVec2& min,
                 float width);
  void DrawBinding(OpenXRManager& manager, size_t index, const ImVec2& row, float row_width,
                   float name_width);
  void Clear(size_t index);

  const std::unique_ptr<StagedController> m_controller;
  // During Draw().
  bool m_changed = false;
  std::optional<std::string> m_status;
  bool m_scrolls = false;

  std::vector<ControllerProfile> m_profiles;
  ControllerProfileRows m_profile_rows;
  // Of each hand, in the order they are shown.
  static constexpr size_t BUTTON_COUNT = 7;
  std::array<std::array<bool, BUTTON_COUNT>, 2> m_buttons_seen{};

  CapturePhase m_capture_phase = CapturePhase::Idle;
  Clock::time_point m_capture_phase_start;
  size_t m_capture_control = 0;
  NeutralGate m_neutral_gate;
  std::unique_ptr<ciface::Core::InputDetector> m_detector;
};
}  // namespace VR

#endif  // ENABLE_VR
