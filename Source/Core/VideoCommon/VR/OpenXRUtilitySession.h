// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class ControlReference;

namespace VR
{
class OpenXRUtilityPage;

enum class OpenXRUtilitySessionState : uint8_t
{
  Idle,
  Starting,
  Running,
  ApplyPending,
  Applied,
  Cancelled,
  Failed,
};

enum class OpenXRUtilitySessionFailure : uint8_t
{
  None,
  RuntimeUnavailable,
  NoHeadset,
  VulkanUnavailable,
  SessionBusy,
  InitializationFailed,
  SessionLost,
};

enum class OpenXRUtilitySessionTargetType : uint8_t
{
  WiiRemote,
  GameCubeController,
  Hotkeys,
};

struct OpenXRUtilitySessionTarget
{
  OpenXRUtilitySessionTargetType type = OpenXRUtilitySessionTargetType::WiiRemote;
  int port = -1;
};

struct OpenXRPendingBinding
{
  ControlReference* reference = nullptr;
  std::string expression;
};

struct OpenXRPendingBindings
{
  OpenXRUtilitySessionTarget target;
  std::string default_device;
  std::vector<OpenXRPendingBinding> bindings;
};

// Owns a small Vulkan-backed OpenXR session used only while emulation is stopped. The session shows
// a page (OpenXRUtilityPage) on its own thread and feeds the regular OpenXR ControllerInterface
// device.
class OpenXRUtilitySession final
{
public:
  OpenXRUtilitySession();
  ~OpenXRUtilitySession();

  OpenXRUtilitySession(const OpenXRUtilitySession&) = delete;
  OpenXRUtilitySession& operator=(const OpenXRUtilitySession&) = delete;

  // Shows a page until it closes itself, Stop(), or a game starts.
  bool Start(std::unique_ptr<OpenXRUtilityPage> page);
  // Shows the controller mapper. Its changes are staged on the session's thread and handed to the
  // GUI thread atomically (ApplyPending, TakePendingBindings).
  bool Start(OpenXRUtilitySessionTarget target);
  bool Start(int wiimote_port);
  void RequestStop();
  void Stop();

  // Ends the running session, if there is one, and waits for its thread. A game starting next to
  // it is not safe: the session uses the process-wide Vulkan function pointers, which the game's
  // backend replaces, and OpenXR runtimes take one session at a time. The dialog that owns the
  // session stops it only once the game's state change reaches the GUI thread, after the game's
  // video backend began to start, so Core::Init calls this first. Called on the GUI thread, as
  // Start() and Stop().
  static void StopRunningSession();

  OpenXRUtilitySessionState GetState() const;
  OpenXRUtilitySessionFailure GetFailureReason() const;
  std::string GetFailureMessage() const;

  OpenXRPendingBindings TakePendingBindings();
  void MarkApplied();

private:
  struct Impl;

  void StopThread();

  std::unique_ptr<Impl> m_impl;

  std::atomic<OpenXRUtilitySessionState> m_state{OpenXRUtilitySessionState::Idle};
  std::atomic<OpenXRUtilitySessionFailure> m_failure{OpenXRUtilitySessionFailure::None};
  mutable std::mutex m_result_mutex;
  std::string m_failure_message;
  OpenXRPendingBindings m_pending_bindings;
};
}  // namespace VR

#endif  // ENABLE_VR
