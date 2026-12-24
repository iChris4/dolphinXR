// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <memory>

#include <imgui.h>

#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/System.h"

#include "VideoCommon/PerformanceMetrics.h"
#include "VideoCommon/VR/VRMenuTabs.h"
#include "VideoCommon/VR/VRMenuWidgets.h"

namespace VR
{
namespace
{
struct Statistic
{
  const char* name;
  const char* tooltip;
  const Config::Info<bool>& info;
};

// The on-screen display's statistics, with their names on the desktop (Graphics > On-Screen
// Display).
const std::array<Statistic, 7>& GetStatistics()
{
  static const std::array<Statistic, 7> s_statistics{{
      {"FPS", "The frames the game draws per second.", Config::GFX_SHOW_FPS},
      {"VPS", "How often per second the console's video signal starts a new picture.",
       Config::GFX_SHOW_VPS},
      {"% Speed", "The emulation's speed: 100% is the console's.", Config::GFX_SHOW_SPEED},
      {"Graphs", "The times of the last frames as a graph.", Config::GFX_SHOW_GRAPHS},
      {"Frame Times", "The average time between two frames, and how much it varies.",
       Config::GFX_SHOW_FTIMES},
      {"VBlank Times",
       "The average time between two pictures of the console's video signal, and "
       "how much it varies.",
       Config::GFX_SHOW_VTIMES},
      {"Resolution", "The size of the frames the game sends to the screen.",
       Config::GFX_SHOW_INTERNAL_RESOLUTION},
  }};
  return s_statistics;
}

bool AreStatisticsOnScreen()
{
  return Config::Get(Config::GFX_VR_SHOW_PERFORMANCE) &&
         std::ranges::any_of(GetStatistics(), [](const Statistic& statistic) {
           return Config::Get(statistic.info);
         });
}

// The performance statistics of the on-screen display (frame time graph, VPS, FPS, speed): on the
// menu, and which of them the virtual screen shows while playing.
class StatsTab final : public VRMenuTab
{
public:
  const char* GetName() const override { return "Stats"; }

  void Draw(VRMenuContext&) override
  {
    DrawScreenStatisticsRow();
    DrawStatisticChoice();
    ImGui::Separator();
    ImGui::Spacing();
    Core::System::GetInstance().GetPerfMetrics().DrawImGuiStatsPanel(ImGui::GetFontSize() * 12.0f,
                                                                     3.0f);
  }

private:
  // Which statistics show on the screen, and in the game's window on the desktop.
  static void DrawStatisticChoice()
  {
    ImGui::BeginDisabled(!AreStatisticsOnScreen());
    if (ImGui::BeginTable("##statistics", 4, ImGuiTableFlags_SizingStretchSame))
    {
      for (const Statistic& statistic : GetStatistics())
      {
        ImGui::TableNextColumn();
        bool value = Config::Get(statistic.info);
        if (ImGui::Checkbox(statistic.name, &value))
          Config::SetBaseOrCurrent(statistic.info, value);
        MenuWidgets::ItemTooltip(statistic.tooltip);
      }
      ImGui::EndTable();
    }
    ImGui::EndDisabled();
  }
};
}  // namespace

void DrawScreenMessagesRow()
{
  bool shown = Config::Get(Config::GFX_VR_SHOW_MESSAGES) && Config::Get(Config::MAIN_OSD_MESSAGES);
  if (!MenuWidgets::Checkbox("Messages on the Screen",
                             "What Dolphin says while a game runs (saved states, achievements, "
                             "warnings), for a few seconds at the top left of the virtual screen, "
                             "as in the game's window on the desktop.",
                             &shown))
  {
    return;
  }
  Config::SetBaseOrCurrent(Config::GFX_VR_SHOW_MESSAGES, shown);
  if (shown)
    Config::SetBaseOrCurrent(Config::MAIN_OSD_MESSAGES, true);
}

void DrawScreenStatisticsRow()
{
  bool shown = AreStatisticsOnScreen();
  if (!MenuWidgets::Checkbox("Statistics on the Screen",
                             "The performance statistics at the top right of the virtual screen "
                             "while you play, as in the game's window on the desktop.",
                             &shown))
  {
    return;
  }
  Config::SetBaseOrCurrent(Config::GFX_VR_SHOW_PERFORMANCE, shown);
  if (shown && !AreStatisticsOnScreen())
  {
    // None chosen yet.
    Config::SetBaseOrCurrent(Config::GFX_SHOW_FPS, true);
    Config::SetBaseOrCurrent(Config::GFX_SHOW_GRAPHS, true);
  }
}

std::unique_ptr<VRMenuTab> CreateStatsTab()
{
  return std::make_unique<StatsTab>();
}
}  // namespace VR
