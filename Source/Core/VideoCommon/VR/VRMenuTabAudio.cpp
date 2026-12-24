// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <imgui.h>

#include "AudioCommon/AudioCommon.h"
#include "AudioCommon/Enums.h"
#ifdef _WIN32
#include "AudioCommon/WASAPIStream.h"
#endif
#include "Common/Config/Config.h"
#include "Core/Config/MainSettings.h"

#include "VideoCommon/VR/VRMenuActions.h"
#include "VideoCommon/VR/VRMenuTabs.h"
#include "VideoCommon/VR/VRMenuWidgets.h"

namespace VR
{
namespace
{
// Of the two settings that select it.
enum class DSPEngine
{
  HLE,
  LLERecompiler,
  LLEInterpreter,
};

constexpr std::array<std::pair<DSPEngine, const char*>, 3> DSP_ENGINES{{
    {DSPEngine::HLE, "HLE (recommended)"},
    {DSPEngine::LLERecompiler, "LLE Recompiler (slow)"},
    {DSPEngine::LLEInterpreter, "LLE Interpreter (very slow)"},
}};

constexpr std::array<std::pair<AudioCommon::DPL2Quality, const char*>, 4> DPL2_QUALITIES{{
    {AudioCommon::DPL2Quality::Lowest, "Lowest (Latency ~10 ms)"},
    {AudioCommon::DPL2Quality::Low, "Low (Latency ~20 ms)"},
    {AudioCommon::DPL2Quality::High, "High (Latency ~40 ms)"},
    {AudioCommon::DPL2Quality::Highest, "Highest (Latency ~80 ms)"},
}};

class AudioTab final : public VRMenuTab
{
public:
  const char* GetName() const override { return "Audio"; }

  void OnOpen(VRMenuContext& context) override
  {
    if (context.in_game)
      return;
    // The host thread asks for them, as it does for the desktop's settings: some need COM.
    context.actions.RunInBackground([outputs = m_outputs](Core::System&) {
      std::vector<std::string> backends = AudioCommon::GetSoundBackends();
      std::vector<std::string> devices;
#ifdef _WIN32
      devices = WASAPIStream::GetAvailableDevices();
#endif
      std::lock_guard lock(outputs->mutex);
      outputs->backends = std::move(backends);
      outputs->devices = std::move(devices);
    });
  }

  void Draw(VRMenuContext& context) override
  {
    // Audio settings are global (Dolphin.ini), not part of "Save for this game".
    MenuWidgets::SectionHeader("Volume");
    bool changed = MenuWidgets::SliderInt("Volume", nullptr, Config::MAIN_AUDIO_VOLUME, 0, 100,
                                          "%d %%", nullptr);
    changed |= MenuWidgets::Checkbox("Mute", nullptr, Config::MAIN_AUDIO_MUTED, nullptr);
    if (changed)
      ApplyToSoundStream(context);

    MenuWidgets::SectionHeader("Playback");
    MenuWidgets::Checkbox("Fill Audio Gaps",
                          "Repeat existing audio during lag spikes to prevent stuttering.",
                          Config::MAIN_AUDIO_FILL_GAPS, nullptr);
    MenuWidgets::Checkbox("Preserve Audio Pitch",
                          "Keeps the sound's pitch when the emulation speed is changed.",
                          Config::MAIN_AUDIO_PRESERVE_PITCH, nullptr);
    MenuWidgets::Checkbox("Mute When Disabling Speed Limit",
                          "Mutes the sound while the hotkey that lifts the speed limit is held.",
                          Config::MAIN_AUDIO_MUTE_ON_DISABLED_SPEED_LIMIT, nullptr);
    MenuWidgets::SliderInt("Audio Buffer Size",
                           "How much sound is kept ready. Lower is less late, but may crackle. If "
                           "unsure, 80 ms.",
                           Config::MAIN_AUDIO_BUFFER_SIZE, 16, 512, "%d ms", nullptr, 8);

    // Read as a game starts.
    if (!context.in_game)
      DrawOutput();
  }

private:
  struct Outputs
  {
    std::mutex mutex;
    std::vector<std::string> backends;
    std::vector<std::string> devices;
  };

  void DrawOutput()
  {
    MenuWidgets::SectionHeader("Output");
    std::vector<std::string> backends;
    std::vector<std::string> devices;
    {
      std::lock_guard lock(m_outputs->mutex);
      backends = m_outputs->backends;
      devices = m_outputs->devices;
    }
    DrawChoice("Audio Backend", "The audio API of the computer to use. If unsure, Cubeb.",
               Config::MAIN_AUDIO_BACKEND, backends, {});
    const std::string backend = Config::Get(Config::MAIN_AUDIO_BACKEND);
#ifdef _WIN32
    if (backend == BACKEND_WASAPI)
    {
      // An empty name, which some configs hold, plays on the default device too.
      const std::string device = Config::Get(Config::MAIN_WASAPI_DEVICE);
      DrawChoice("Output Device", nullptr, Config::MAIN_WASAPI_DEVICE, devices,
                 {{device.empty() ? device : Config::MAIN_WASAPI_DEVICE.GetDefaultValue(),
                   "Default Device"}});
    }
#endif
    if (AudioCommon::SupportsLatencyControl(backend))
    {
      MenuWidgets::SliderInt("Latency", "Higher may reduce crackling. If unsure, 20 ms.",
                             Config::MAIN_AUDIO_LATENCY, 0, 200, "%d ms", nullptr);
    }

    DSPEngine engine = Config::Get(Config::MAIN_DSP_HLE) ? DSPEngine::HLE :
                       Config::Get(Config::MAIN_DSP_JIT) ? DSPEngine::LLERecompiler :
                                                           DSPEngine::LLEInterpreter;
    if (MenuWidgets::Combo<DSPEngine>(
            "DSP Emulation Engine",
            "How the console's sound processor is emulated. HLE is fast, but not always right. LLE "
            "is more accurate and slower, and can decode Dolby Pro Logic II.",
            &engine, DSP_ENGINES))
    {
      Config::SetBaseOrCurrent(Config::MAIN_DSP_HLE, engine == DSPEngine::HLE);
      Config::SetBaseOrCurrent(Config::MAIN_DSP_JIT, engine != DSPEngine::LLEInterpreter);
    }

    ImGui::BeginDisabled(engine == DSPEngine::HLE || !AudioCommon::SupportsDPL2Decoder(backend));
    MenuWidgets::Checkbox("Dolby Pro Logic II Decoder",
                          "5.1 surround sound. Needs an LLE engine above, and the Cubeb or OpenAL "
                          "backend.",
                          Config::MAIN_DPL2_DECODER, nullptr);
    if (Config::Get(Config::MAIN_DPL2_DECODER))
    {
      MenuWidgets::Combo<AudioCommon::DPL2Quality>(
          "Decoding Quality", "Higher adds latency. If unsure, High.", Config::MAIN_DPL2_QUALITY,
          DPL2_QUALITIES, nullptr);
    }
    ImGui::EndDisabled();
  }

  // One of `names`, after `first`. The one chosen shows even when it is not among them.
  static void DrawChoice(const char* label, const char* tooltip,
                         const Config::Info<std::string>& info,
                         const std::vector<std::string>& names,
                         std::vector<std::pair<std::string, const char*>> first)
  {
    std::vector<std::pair<std::string, const char*>> items = std::move(first);
    for (const std::string& name : names)
      items.emplace_back(name, name.c_str());
    const std::string value = Config::Get(info);
    if (std::ranges::find(items, value, &std::pair<std::string, const char*>::first) == items.end())
      items.emplace_back(value, value.c_str());
    MenuWidgets::Combo<std::string>(label, tooltip, info, items, nullptr);
  }

  // The sound stream only picks up volume changes when told to, on the host thread. Dragging
  // the slider changes the config every frame: keep at most one update in flight; it reads
  // the latest value when it runs.
  void ApplyToSoundStream(VRMenuContext& context)
  {
    if (m_update_queued->exchange(true))
      return;
    context.actions.RunInBackground([queued = m_update_queued](Core::System& system) {
      queued->store(false);
      AudioCommon::UpdateSoundStream(system);
    });
  }

  std::shared_ptr<std::atomic<bool>> m_update_queued = std::make_shared<std::atomic<bool>>(false);
  // Shared with the job that fills it.
  std::shared_ptr<Outputs> m_outputs = std::make_shared<Outputs>();
};
}  // namespace

std::unique_ptr<VRMenuTab> CreateAudioTab()
{
  return std::make_unique<AudioTab>();
}
}  // namespace VR
