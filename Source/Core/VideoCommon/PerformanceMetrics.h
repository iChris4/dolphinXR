// Copyright 2022 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <deque>

#include "Common/CommonTypes.h"
#include "Common/HookableEvent.h"
#include "VideoCommon/PerformanceTracker.h"

struct ImVec2;
struct ImVec4;

namespace Core
{
class System;
}

class PerformanceMetrics
{
public:
  PerformanceMetrics();
  ~PerformanceMetrics() = default;

  PerformanceMetrics(const PerformanceMetrics&) = delete;
  PerformanceMetrics& operator=(const PerformanceMetrics&) = delete;
  PerformanceMetrics(PerformanceMetrics&&) = delete;
  PerformanceMetrics& operator=(PerformanceMetrics&&) = delete;

  void Reset();

  void CountFrame();
  void CountVBlank();
  // Frame interpolation (in VR or on a monitor) showed one of its images. From the thread that
  // serves its replays.
  void CountInterpolatedFrame();
  // Whether frame interpolation runs: the on-screen display then shows its rate. Any thread.
  void SetFrameInterpolationActive(bool active);

  // Call from CPU thread.
  void CountThrottleSleep(DT sleep);
  void AdjustClockSpeed(s64 ticks, u32 new_ppc_clock, u32 old_ppc_clock);
  void CountPerformanceMarker(s64 ticks, u32 ticks_per_second);

  // Getter Functions. May be called from any thread.
  double GetFPS() const;
  double GetVPS() const;
  double GetSpeed() const;
  double GetMaxSpeed() const;
  bool IsFrameInterpolationActive() const;
  // The images frame interpolation showed per second; 0 when it showed none for half a second
  // (paused, or the game's own frames shown while the GPU cannot keep up).
  double GetInterpolatedFPS() const;
  // Call from any thread.
  void SetLatestFramePresentationOffset(DT offset);
  void SetLatestFrameBufferSize(u32 width, u32 height);

  // ImGui Functions
  // The pictures the statistics are drawn in. Each keeps its own layout between its frames.
  enum class StatsTarget
  {
    Window,   // The render window.
    Headset,  // The overlay on the virtual screen in VR. Its windows cannot be moved.
  };
  void DrawImGuiStats(const float backbuffer_scale, StatsTarget target = StatsTarget::Window);
  // Whether DrawImGuiStats has anything to draw with the current settings.
  static bool HasImGuiStats();
  // The same statistics laid out in the current ImGui window, all of them regardless of the
  // on-screen display settings (the in-game VR menu's Stats tab).
  void DrawImGuiStatsPanel(float graph_height, float line_weight);

private:
  // The frame time graph. `graph_max_time` is the smoothed top of the time axis, kept per caller.
  void DrawFrameTimesPlot(const ImVec2& size, float line_weight, double* graph_max_time);
  // Whether frame interpolation showed an image in the last half second.
  bool ShowsInterpolatedFrames() const;
  // The interpolated frames' rate (IFPS) and their time between images, in the current window.
  void DrawInterpolatedFrameStats(const ImVec4& color, bool rate, bool times);

  struct FrameBufferSize
  {
    FrameBufferSize() : width(0), height(0) {}
    FrameBufferSize(u32 w, u32 h) : width(w), height(h) {}
    u32 width;
    u32 height;
  };

  PerformanceTracker m_fps_counter{"render_times.txt"};
  PerformanceTracker m_vps_counter{"vblank_times.txt"};
  PerformanceTracker m_ifps_counter{"interpolated_times.txt"};

  std::atomic<bool> m_frame_interpolation_active{false};
  std::atomic<TimePoint> m_last_interpolated_frame{};

  struct StatsLayout
  {
    float display_width = -1.0f;
    float display_height = -1.0f;
    double graph_max_time = 0.0;
  };
  std::array<StatsLayout, 2> m_stats_layouts;  // By StatsTarget.
  double m_panel_graph_max_time = 0.0;

  std::atomic<double> m_speed{};
  std::atomic<double> m_max_speed{};

  std::atomic<DT> m_frame_presentation_offset{};
  std::atomic<FrameBufferSize> m_frame_buffer_size{};

  struct PerfSample
  {
    TimePoint clock_time;
    TimePoint work_time;
    s64 core_ticks;
  };

  std::deque<PerfSample> m_samples;
  DT m_time_sleeping{};

  Common::EventHook m_state_change_hook;
};
