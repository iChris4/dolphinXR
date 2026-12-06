// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

// The frames of an issue report's recording, frame by frame: the recording is played back from
// its start savestate and every game frame is saved in <report>/recording/frames/, with the
// in-between pictures frame interpolation draws towards the next frame when it runs (the
// window's < > buttons, and the agent). frames.jsonl lists them, one line per game frame.
namespace IssueReport
{
// One game frame of a recording, and the pictures frame interpolation draws after it.
struct RecordedFrame
{
  // 0, 1, 2... in the order the game drew them.
  u32 number = 0;
  // In recording/frames/; empty when the picture could not be read.
  std::string file;
  // The in-between pictures towards the next frame: (percent, file), 25, 50 and 75 %. None when
  // the next frame does not blend with this one (the headset shows it as it is).
  std::vector<std::pair<u32, std::string>> between;
  // Emulated seconds since the start savestate, and the input polls played before it (lines of
  // recording/inputs.jsonl).
  double seconds = 0.0;
  u64 polls = 0;
  // Frame interpolation blends this frame with the one before; its summary of the frame (how
  // its draws were paired), empty without interpolation.
  bool blended = false;
  std::string interpolation;
  std::string error;
};
// A line of recording/frames/frames.jsonl, and back.
std::string FormatRecordedFrame(const RecordedFrame& frame);
std::optional<RecordedFrame> ParseRecordedFrame(std::string_view line, std::string* error);
// "camera cut", "not replayable: ..." for a frame that does not blend, from its summary.
std::string GetBlendNote(const RecordedFrame& frame);

struct FramesOptions
{
  // Enter the agent server's call gate (false for the agent's own tool call, which holds it).
  bool enter_gate = true;
  // The pictures' width at most, and their JPEG quality. About 35 KB a picture (608x480), four
  // pictures a game frame with interpolation: about 8 MB a second of recording.
  u32 max_width = 640;
  int quality = 50;
  // Loaded when done (the report's state.sav: back where it was captured); otherwise emulation
  // stays paused at the recording's end.
  std::string restore_state;
};

struct FramesSummary
{
  u32 frames = 0;
  u32 between = 0;
  // Frames with no picture (missed).
  u32 missing = 0;
  bool interpolation = false;
  // Played to the recording's end (not stopped early).
  bool complete = false;
  std::string stopped;
  double seconds = 0.0;
  double max_drift_ms = 0.0;
};
std::string DescribeFrames(const FramesSummary& summary);

// A worker thread, the recording's game running: plays the recording of `report_folder` from its
// start savestate and saves its frames (replacing recording/frames/). on_frame is called (on
// this thread) with each frame once its in-between pictures are known, progress with the
// emulated seconds played and the recording's. `stop` ends it early (the frames so far are
// kept). nullopt with *error when nothing could be played.
std::optional<FramesSummary>
RenderRecordingFrames(const std::string& report_folder, const FramesOptions& options,
                      const std::function<void(const RecordedFrame&)>& on_frame,
                      const std::function<void(double seconds, double total)>& progress,
                      const std::atomic<bool>* stop, std::string* error);

// recording/frames/frames.jsonl of a report; empty when there are none.
std::vector<RecordedFrame> LoadRecordingFrames(const std::string& report_folder);
// recording/frames/info.json, when the frames were rendered.
std::optional<FramesSummary> LoadFramesSummary(const std::string& report_folder);
}  // namespace IssueReport
