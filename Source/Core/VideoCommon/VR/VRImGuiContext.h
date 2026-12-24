// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

struct ImGuiContext;
struct ImPlotContext;

namespace VR
{
// The ImGui and ImPlot contexts of a picture shown in the headset (the in-game menu, the overlay
// on the virtual screen), beside the on-screen display's. ImGui's current-context pointers are
// process-wide: hold the on-screen display's ImGui lock for every use, destruction included.
class VRImGuiContext
{
public:
  VRImGuiContext() = default;
  ~VRImGuiContext();

  VRImGuiContext(const VRImGuiContext&) = delete;
  VRImGuiContext& operator=(const VRImGuiContext&) = delete;

  bool IsCreated() const { return m_context != nullptr; }
  // Creates them, set up for an ImGuiRenderer with the on-screen display's font, and makes them
  // current. Within a Scope, which restores the previous ones.
  bool Create();

  // Makes the contexts current for the scope and restores the previous ones.
  class Scope
  {
  public:
    explicit Scope(const VRImGuiContext& context);
    ~Scope();

    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

  private:
    ImGuiContext* m_previous;
    ImPlotContext* m_previous_implot;
  };

private:
  ImGuiContext* m_context = nullptr;
  // ImPlot keeps per-context state too (the graphs).
  ImPlotContext* m_implot_context = nullptr;
};
}  // namespace VR

#endif  // ENABLE_VR
