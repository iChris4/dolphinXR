// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRLibrarySettings.h"

#ifdef ENABLE_VR

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <imgui.h>

#include "Common/CommonPaths.h"
#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/SYSCONFSettings.h"
#include "Core/Config/UISettings.h"
#include "Core/DolphinAnalytics.h"
#include "Core/HW/EXI/EXI.h"
#include "Core/HW/EXI/EXI_Device.h"
#include "Core/PowerPC/PowerPC.h"
#include "DiscIO/Enums.h"

#include "VideoCommon/VR/VRMenuActions.h"
#include "VideoCommon/VR/VRMenuTabs.h"
#include "VideoCommon/VR/VRMenuWidgets.h"

namespace VR::Library
{
namespace
{
using ExpansionInterface::EXIDeviceType;
using MenuWidgets::Checkbox;
using MenuWidgets::CheckboxInverted;
using MenuWidgets::Combo;
using MenuWidgets::SectionHeader;
using MenuWidgets::SliderInt;
using MenuWidgets::TouchedKeys;

#if defined(AUTOUPDATE) && (defined(_WIN32) || defined(__APPLE__))
// The update server has one track, the releases (DolphinQt/Settings/GeneralPane.cpp).
const std::array<std::pair<std::string, const char*>, 2> UPDATE_TRACKS{{
    {"", "Don't Update"},
    {"stable", "DolphinVR Redux Releases"},
}};
#endif

constexpr std::array<std::pair<DiscIO::Region, const char*>, 4> REGIONS{{
    {DiscIO::Region::NTSC_J, "NTSC-J"},
    {DiscIO::Region::NTSC_U, "NTSC-U"},
    {DiscIO::Region::PAL, "PAL"},
    {DiscIO::Region::NTSC_K, "NTSC-K"},
}};

constexpr std::array<std::pair<int, const char*>, 6> GAMECUBE_LANGUAGES{{
    {0, "English"},
    {1, "German"},
    {2, "French"},
    {3, "Spanish"},
    {4, "Italian"},
    {5, "Dutch"},
}};

constexpr std::array<std::pair<EXIDeviceType, const char*>, 7> MEMORY_CARD_SLOT_DEVICES{{
    {EXIDeviceType::None, "Nothing"},
    {EXIDeviceType::Dummy, "Dummy"},
    {EXIDeviceType::MemoryCard, "Memory Card"},
    {EXIDeviceType::MemoryCardFolder, "GCI Folder"},
    {EXIDeviceType::Gecko, "USB Gecko"},
    {EXIDeviceType::AGP, "Advance Game Port"},
    {EXIDeviceType::Microphone, "Microphone"},
}};

constexpr std::array SERIAL_PORT_DEVICES{
    std::pair<EXIDeviceType, const char*>{EXIDeviceType::None, "Nothing"},
    std::pair<EXIDeviceType, const char*>{EXIDeviceType::Dummy, "Dummy"},
    std::pair<EXIDeviceType, const char*>{EXIDeviceType::Ethernet, "Broadband Adapter (TAP)"},
    std::pair<EXIDeviceType, const char*>{EXIDeviceType::EthernetXLink,
                                          "Broadband Adapter (XLink Kai)"},
    std::pair<EXIDeviceType, const char*>{EXIDeviceType::EthernetTapServer,
                                          "Broadband Adapter (tapserver)"},
    std::pair<EXIDeviceType, const char*>{EXIDeviceType::EthernetBuiltIn,
                                          "Broadband Adapter (HLE)"},
#ifdef HAVE_CPPIPC
    std::pair<EXIDeviceType, const char*>{EXIDeviceType::EthernetIPC, "Broadband Adapter (IPC)"},
#endif
    std::pair<EXIDeviceType, const char*>{EXIDeviceType::ModemTapServer,
                                          "Modem Adapter (tapserver)"},
    std::pair<EXIDeviceType, const char*>{EXIDeviceType::Baseboard, "Triforce Baseboard"},
};

constexpr std::array<std::pair<bool, const char*>, 2> WII_ASPECT_RATIOS{{
    {false, "4:3"},
    {true, "16:9"},
}};

constexpr std::array<std::pair<u32, const char*>, 10> WII_LANGUAGES{{
    {0, "Japanese"},
    {1, "English"},
    {2, "German"},
    {3, "French"},
    {4, "Spanish"},
    {5, "Italian"},
    {6, "Dutch"},
    {7, "Simplified Chinese"},
    {8, "Traditional Chinese"},
    {9, "Korean"},
}};

constexpr std::array<std::pair<u32, const char*>, 3> WII_SOUND_MODES{{
    {0, "Mono"},
    {1, "Stereo"},
    {2, "Surround"},
}};

constexpr std::array<std::pair<u32, const char*>, 2> SENSOR_BAR_POSITIONS{{
    {1, "Top"},
    {0, "Bottom"},
}};

constexpr u64 MEBIBYTE = 1024 * 1024;
constexpr std::array<std::pair<u64, const char*>, 11> SD_CARD_SIZES{{
    {0, "Auto"},
    {64 * MEBIBYTE, "64 MiB"},
    {128 * MEBIBYTE, "128 MiB"},
    {256 * MEBIBYTE, "256 MiB"},
    {512 * MEBIBYTE, "512 MiB"},
    {1024 * MEBIBYTE, "1 GiB"},
    {2048 * MEBIBYTE, "2 GiB"},
    {4096 * MEBIBYTE, "4 GiB (SDHC)"},
    {8192 * MEBIBYTE, "8 GiB (SDHC)"},
    {16384 * MEBIBYTE, "16 GiB (SDHC)"},
    {32768 * MEBIBYTE, "32 GiB (SDHC)"},
}};

const char* GetCPUCoreName(PowerPC::CPUCore core)
{
  switch (core)
  {
  case PowerPC::CPUCore::Interpreter:
    return "Interpreter (slowest)";
  case PowerPC::CPUCore::CachedInterpreter:
    return "Cached Interpreter (slower)";
  case PowerPC::CPUCore::JIT64:
    return "JIT Recompiler for x86-64 (recommended)";
  case PowerPC::CPUCore::JITARM64:
    return "JIT Recompiler for ARM64 (recommended)";
  }
  return "?";
}

// The desktop's General page.
class GeneralTab final : public VRMenuTab
{
public:
  const char* GetName() const override { return "General"; }

  void Draw(VRMenuContext& context) override
  {
    TouchedKeys* const touched = &context.touched;
    SectionHeader("Emulation");
    Checkbox("Dual Core",
             "Emulates the console's CPU and GPU on separate threads. Usually faster, but it can "
             "cause glitches and crashes.",
             Config::MAIN_CPU_THREAD, touched);
    DrawSpeedLimit(touched);
    Checkbox("Enable Cheats",
             "Lets games use AR and Gecko codes, which are chosen in each game's properties on "
             "the desktop.",
             Config::MAIN_ENABLE_CHEATS, touched);

    SectionHeader("Discs");
    CheckboxInverted("Emulate Disc Speed",
                     "Reads at the speed of the console's disc drive. Off removes the limit: "
                     "shorter loading times, but crashes and other problems in some games.",
                     Config::MAIN_FAST_DISC_SPEED, touched);
    Checkbox("Load Whole Game Into Memory",
             "Loads the running game into memory in the background, for slow drives. Takes much "
             "more memory.",
             Config::MAIN_LOAD_GAME_INTO_MEMORY, touched);
    Checkbox("Change Discs Automatically",
             "Changes the disc when a game with two discs asks for it. Both discs must be in the "
             "list of games.",
             Config::MAIN_AUTO_DISC_CHANGE, touched);

    SectionHeader("Region");
    Combo<DiscIO::Region>("Fallback Region", "The region of titles that do not tell theirs.",
                          Config::MAIN_FALLBACK_REGION, REGIONS, touched);
    Checkbox("Allow Mismatched Region Settings",
             "Lets you use languages and other region settings a game may not be made for. May "
             "cause crashes and bugs.",
             Config::MAIN_OVERRIDE_REGION_SETTINGS, touched);

    SectionHeader("DolphinXR");
#if defined(AUTOUPDATE) && (defined(_WIN32) || defined(__APPLE__))
    Combo<std::string>("Auto Update",
                       "Looks for a new release as Dolphin starts, and asks in Dolphin's window "
                       "before it updates.",
                       Config::MAIN_AUTOUPDATE_UPDATE_TRACK, UPDATE_TRACKS, touched);
#endif
#ifdef USE_DISCORD_PRESENCE
    Checkbox("Show Current Game on Discord",
             "Shows the game you play, and for how long, in your Discord status.",
             Config::MAIN_USE_DISCORD_PRESENCE, touched);
#endif
#if defined(USE_ANALYTICS) && USE_ANALYTICS
    Checkbox("Usage Statistics Reporting",
             "Lets Dolphin collect data on its performance, the features and games you use, your "
             "settings and your system. No private data is collected.",
             Config::MAIN_ANALYTICS_ENABLED, touched);
    if (MenuWidgets::ButtonRow("Statistics Identity",
                               "Makes a new anonymous ID for your usage statistics, unrelated to "
                               "the ones sent before.",
                               "Generate a New One"))
    {
      context.actions.Run({}, [](Core::System&) {
        DolphinAnalytics::Instance().GenerateNewIdentity();
        DolphinAnalytics::Instance().ReloadConfig();
        return std::string("New statistics identity generated");
      });
    }
#endif
  }

private:
  static void DrawSpeedLimit(TouchedKeys* touched)
  {
    // As the desktop stores it: tenths of the normal speed, 0 for none.
    constexpr int NORMAL = 10;
    constexpr int MAX = 20;
    static const std::array<std::string, MAX + 1> names = [] {
      std::array<std::string, MAX + 1> result;
      result[0] = "Unlimited";
      for (int i = 1; i <= MAX; ++i)
        result[i] = fmt::format("{} %{}", i * 10, i == NORMAL ? " (Normal Speed)" : "");
      return result;
    }();
    std::array<std::pair<int, const char*>, MAX + 1> items;
    for (int i = 0; i <= MAX; ++i)
      items[i] = {i, names[i].c_str()};

    int limit = static_cast<int>(std::lround(Config::Get(Config::MAIN_EMULATION_SPEED) * NORMAL));
    if (Combo<int>("Speed Limit",
                   "How fast games run compared to the console. 100 % is the normal speed.", &limit,
                   items))
    {
      Config::SetBaseOrCurrent(Config::MAIN_EMULATION_SPEED, static_cast<float>(limit) * 0.1f);
      touched->Add(Config::MAIN_EMULATION_SPEED.GetLocation());
    }
  }
};

// The desktop's Interface and On-Screen Display pages, without what only changes the look of its
// windows.
class InterfaceTab final : public VRMenuTab
{
public:
  const char* GetName() const override { return "Interface"; }

  void Draw(VRMenuContext& context) override
  {
    TouchedKeys* const touched = &context.touched;
    SectionHeader("While Playing");
    Checkbox("Confirm on Stop", "Asks before a game stops. The question shows in Dolphin's window.",
             Config::MAIN_CONFIRM_ON_STOP, touched);
    Checkbox("Pause on Focus Loss",
             "Pauses the game while its window on the desktop is not the active one. In the "
             "headset, leave this unchecked.",
             Config::MAIN_PAUSE_ON_FOCUS_LOST, touched);
    Checkbox("Hotkeys Require Window Focus",
             "Hotkeys only work while the game's window on the desktop is the active one.",
             Config::MAIN_FOCUSED_HOTKEYS, touched);
    Checkbox("Use Panic Handlers",
             "Stops to tell you about an error and asks how to go on. Off ignores errors, without "
             "a word.",
             Config::MAIN_USE_PANIC_HANDLERS, touched);
    Checkbox("Inhibit Screensaver", "Keeps the computer's screensaver off while a game runs.",
             Config::MAIN_DISABLE_SCREENSAVER, touched);
    Checkbox("Play Time Tracking",
             "Counts the time you play each game, for the desktop's list of games.",
             Config::MAIN_TIME_TRACKING, touched);

    SectionHeader("Shown Over the Game");
    DrawScreenMessagesRow();
    DrawScreenStatisticsRow();
    constexpr char STATISTIC[] =
        "At the top right of the game's window on the desktop, and of the virtual screen with "
        "Statistics on the Screen.";
    Checkbox("Messages in the Window",
             "What Dolphin says while a game runs, for a few seconds, in the game's window on the "
             "desktop. Messages on the Screen needs it too.",
             Config::MAIN_OSD_MESSAGES, touched);
    Checkbox("FPS", STATISTIC, Config::GFX_SHOW_FPS, touched);
    Checkbox("VPS", STATISTIC, Config::GFX_SHOW_VPS, touched);
    Checkbox("% Speed", STATISTIC, Config::GFX_SHOW_SPEED, touched);
    Checkbox("Frame Times", STATISTIC, Config::GFX_SHOW_FTIMES, touched);
    Checkbox("VBlank Times", STATISTIC, Config::GFX_SHOW_VTIMES, touched);
    Checkbox("Performance Graphs", STATISTIC, Config::GFX_SHOW_GRAPHS, touched);
  }
};

class GameCubeTab final : public VRMenuTab
{
public:
  const char* GetName() const override { return "GameCube"; }

  void OnOpen(VRMenuContext& context) override { m_has_main_menu = HasMainMenu(); }

  void Draw(VRMenuContext& context) override
  {
    TouchedKeys* const touched = &context.touched;
    SectionHeader("Console");
    ImGui::BeginDisabled(!m_has_main_menu && Config::Get(Config::MAIN_SKIP_IPL));
    Checkbox("Skip Main Menu",
             m_has_main_menu ? "Starts games without the console's own start-up." :
                               "Starts games without the console's own start-up, which needs its "
                               "ROM: put IPL.bin in User/GC/<region>.",
             Config::MAIN_SKIP_IPL, touched);
    ImGui::EndDisabled();
    Combo<int>("System Language", "The language European games start in.", Config::MAIN_GC_LANGUAGE,
               GAMECUBE_LANGUAGES, touched);

    SectionHeader("Devices");
    constexpr char SLOT[] =
        "Games save on a Memory Card (one file for all games) or in a GCI Folder (one file for "
        "each save). The desktop's settings choose where these files are.";
    Combo<EXIDeviceType>("Slot A", SLOT, Config::GetInfoForEXIDevice(ExpansionInterface::Slot::A),
                         MEMORY_CARD_SLOT_DEVICES, touched);
    Combo<EXIDeviceType>("Slot B", SLOT, Config::GetInfoForEXIDevice(ExpansionInterface::Slot::B),
                         MEMORY_CARD_SLOT_DEVICES, touched);
    Combo<EXIDeviceType>("Serial Port 1",
                         "For games that go online. The desktop's settings have the options of "
                         "each adapter.",
                         Config::GetInfoForEXIDevice(ExpansionInterface::Slot::SP1),
                         SERIAL_PORT_DEVICES, touched);
  }

private:
  static bool HasMainMenu()
  {
    return std::ranges::any_of(std::array{USA_DIR, JAP_DIR, EUR_DIR}, [](const char* region) {
      const std::string path = fmt::format(DIR_SEP "{}" DIR_SEP GC_IPL, region);
      return File::Exists(File::GetUserPath(D_GCUSER_IDX) + path) ||
             File::Exists(File::GetSysDirectory() + GC_SYS_DIR + path);
    });
  }

  bool m_has_main_menu = false;
};

class WiiTab final : public VRMenuTab
{
public:
  const char* GetName() const override { return "Wii"; }

  void Draw(VRMenuContext& context) override
  {
    TouchedKeys* const touched = &context.touched;
    SectionHeader("Console");
    Combo<bool>("Aspect Ratio",
                "The Wii's screen setting. Most games show more of the scene in 16:9.",
                Config::SYSCONF_WIDESCREEN, WII_ASPECT_RATIOS, touched);
    Combo<u32>("System Language", nullptr, Config::SYSCONF_LANGUAGE, WII_LANGUAGES, touched);
    Combo<u32>("Sound", nullptr, Config::SYSCONF_SOUND_MODE, WII_SOUND_MODES, touched);
    Checkbox("Use PAL60 Mode",
             "Shows European games at 60 Hz (480i) instead of 50 Hz (576i). May not work in all "
             "games.",
             Config::SYSCONF_PAL60, touched);
    Checkbox("Screen Saver", "Dims the screen after five minutes without input.",
             Config::SYSCONF_SCREENSAVER, touched);
    Checkbox("Connect USB Keyboard", "May slow down the Wii Menu and some games.",
             Config::MAIN_WII_KEYBOARD, touched);
    Checkbox("WiiConnect24 via WiiLink",
             "Uses the WiiLink service for the channels Nintendo stopped, such as Forecast. Its "
             "terms are at www.wiilink24.com/tos.",
             Config::MAIN_WII_WIILINK_ENABLE, touched);

    SectionHeader("Wii Remotes");
    Combo<u32>("Sensor Bar Position", nullptr, Config::SYSCONF_SENSOR_BAR_POSITION,
               SENSOR_BAR_POSITIONS, touched);
    SliderInt("IR Sensitivity", "The sensitivity of the pointer, as in the Wii's settings.",
              Config::SYSCONF_SENSOR_BAR_SENSITIVITY, 1, 5, "%d", touched);
    SliderInt("Speaker Volume", nullptr, Config::SYSCONF_SPEAKER_VOLUME, 0, 127, "%d", touched);
    Checkbox("Rumble", nullptr, Config::SYSCONF_WIIMOTE_MOTOR, touched);

    SectionHeader("SD Card");
    Checkbox("Insert SD Card", nullptr, Config::MAIN_WII_SD_CARD, touched);
    Checkbox("Allow Writes to SD Card", nullptr, Config::MAIN_ALLOW_SD_WRITES, touched);
    Checkbox("Automatically Sync with Folder",
             "Copies the SD Sync Folder to the card as a game starts, and back as it ends.",
             Config::MAIN_WII_SD_CARD_ENABLE_FOLDER_SYNC, touched);
    Combo<u64>("SD Card File Size", "Of a card Dolphin creates.", Config::MAIN_WII_SD_CARD_FILESIZE,
               SD_CARD_SIZES, touched);
  }
};

class AdvancedTab final : public VRMenuTab
{
public:
  const char* GetName() const override { return "Advanced"; }

  void Draw(VRMenuContext& context) override
  {
    TouchedKeys* const touched = &context.touched;
    SectionHeader("CPU");
    std::vector<std::pair<PowerPC::CPUCore, const char*>> cores;
    for (const PowerPC::CPUCore core : PowerPC::AvailableCPUCores())
      cores.emplace_back(core, GetCPUCoreName(core));
    Combo<PowerPC::CPUCore>("CPU Emulation Engine", nullptr, Config::MAIN_CPU_CORE, cores, touched);
    Checkbox("Enable MMU", "Needed by a few games, slower in all of them.", Config::MAIN_MMU,
             touched);
    Checkbox("Pause on Panic", "Pauses on a memory or instruction error. As slow as Enable MMU.",
             Config::MAIN_PAUSE_ON_PANIC, touched);
    Checkbox("Write-Back Cache", "Emulates the CPU's write-back cache. Very slow.",
             Config::MAIN_ACCURATE_CPU_CACHE, touched);

    SectionHeader("Timing");
    Checkbox("Correct Time Drift",
             "Lets the console run fast after stutters, so that its clock stays right. May help "
             "with games played online.",
             Config::MAIN_CORRECT_TIME_DRIFT, touched);
    Checkbox("Rush Frame Presentation",
             "Runs faster between the input and the picture: lower latency, but less regular "
             "frames.",
             Config::MAIN_RUSH_FRAME_PRESENTATION, touched);
    Checkbox("Smooth Early Presentation",
             "Makes the frames of Rush Frame Presentation and Immediately Present XFB more "
             "regular.",
             Config::MAIN_SMOOTH_EARLY_PRESENTATION, touched);
    Checkbox("Precision Frame Timing",
             "More regular frames, for a little more power. If unsure, leave this checked.",
             Config::MAIN_PRECISION_FRAME_TIMING, touched);

    SectionHeader("Clock Overrides");
    Checkbox("CPU Clock Override",
             "Changes the speed of the console's CPU. Higher can steady the frame rate of games "
             "that slowed down on the console, and needs a faster computer. Anything but 100 % "
             "can break games.",
             Config::MAIN_OVERCLOCK_ENABLE, touched);
    if (Config::Get(Config::MAIN_OVERCLOCK_ENABLE))
      DrawPercent("CPU Clock", Config::MAIN_OVERCLOCK, touched);
    Checkbox("VBI Frequency Override",
             "Changes the rate of the console's video, and with it the frame rate and often the "
             "speed of games. Forced VBI Frequency (VR > Performance) replaces it in the headset. "
             "Anything but 100 % can break games.",
             Config::MAIN_VI_OVERCLOCK_ENABLE, touched);
    if (Config::Get(Config::MAIN_VI_OVERCLOCK_ENABLE))
      DrawPercent("VBI Frequency", Config::MAIN_VI_OVERCLOCK, touched);
  }

private:
  // A factor, in the desktop's range.
  static void DrawPercent(const char* label, const Config::Info<float>& info, TouchedKeys* touched)
  {
    float percent = Config::Get(info) * 100.0f;
    if (!MenuWidgets::SliderFloat(label, nullptr, &percent,
                                  {.min = 1.0f, .max = 500.0f, .step = 5.0f, .format = "%.0f %%"}))
    {
      return;
    }
    Config::SetBaseOrCurrent(info, std::round(percent) / 100.0f);
    touched->Add(info.GetLocation());
  }
};
}  // namespace

std::unique_ptr<VRMenuTab> CreateGeneralTab()
{
  return std::make_unique<GeneralTab>();
}

std::unique_ptr<VRMenuTab> CreateInterfaceTab()
{
  return std::make_unique<InterfaceTab>();
}

std::unique_ptr<VRMenuTab> CreateGameCubeTab()
{
  return std::make_unique<GameCubeTab>();
}

std::unique_ptr<VRMenuTab> CreateWiiTab()
{
  return std::make_unique<WiiTab>();
}

std::unique_ptr<VRMenuTab> CreateAdvancedTab()
{
  return std::make_unique<AdvancedTab>();
}
}  // namespace VR::Library

#endif  // ENABLE_VR
