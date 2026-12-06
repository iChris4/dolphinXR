// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "Common/CommonTypes.h"
#include "Core/HW/WiimoteEmu/DesiredWiimoteState.h"
#include "InputCommon/GCPadStatus.h"

// The issue report's Record button: records what the emulated controllers read from a
// savestate, without a movie (a movie unloads the VR patches and takes the Wii Remotes over), and
// plays it back from that savestate, poll by poll. A recording is in <report>/recording/:
// start.sav, inputs.jsonl (each poll: time, field, buttons and sticks, and the exact values),
// vr-input.jsonl (the head and the VR controllers once a field) and info.json.
//
// Playback replaces the n-th poll of each controller after the load with the n-th recorded one,
// so it follows the recording exactly when the game polls the same way (single core; dual core
// can drift). What the VR controllers do outside the emulated controllers (VR patches that read
// them, the head) is live during playback.
namespace IssueReport
{
constexpr double MAX_RECORDING_SECONDS = 60.0;

// Called by the CPU thread where the input is polled, outside NetPlay and movies. Cheap when
// nothing records or plays.
void ProcessPadInput(int port, GCPadStatus* status);
void ProcessWiimoteInput(int index, WiimoteEmu::DesiredWiimoteState* state);

// One poll of a recording: the exact values the game read.
struct RecordedPoll
{
  // Emulated ticks and fields since the start savestate.
  u64 ticks = 0;
  u32 field = 0;
  // 0 to 3.
  int port = 0;
  bool wiimote = false;
  GCPadStatus pad{};
  WiimoteEmu::SerializedWiimoteState wiimote_state{};
};
// A line of recording/inputs.jsonl (readable values, and the exact ones in "data"), and back.
std::string FormatRecordedPoll(const RecordedPoll& poll, u64 ticks_per_second);
std::optional<RecordedPoll> ParseRecordedPoll(std::string_view line, std::string* error);

struct RecordingSummary
{
  // The pending report folder that holds recording/.
  std::string folder;
  std::string created;
  // Emulated time.
  double seconds = 0.0;
  u32 fields = 0;
  u64 pad_polls = 0;
  u64 wiimote_polls = 0;
  u64 vr_samples = 0;
  bool limit_reached = false;
};
// "12.3 s (740 fields) from recording/start.sav: ..." for report.md.
std::string DescribeRecording(const RecordingSummary& summary);

// A worker thread (not the UI, CPU or video thread), a game running, no NetPlay or movie: pauses,
// saves the start savestate in a new pending report folder, starts recording and resumes.
// on_limit runs on the host thread when MAX_RECORDING_SECONDS are reached (recording stops then,
// the files are written by StopRecording). False with *error otherwise.
bool StartRecording(std::function<void()> on_limit, std::string* error);
bool IsRecording();
// Emulated seconds recorded so far (0 when nothing records).
double GetRecordingSeconds();
// Stops recording and writes the files. Emulation keeps running. nullopt with *error when nothing
// was recorded.
std::optional<RecordingSummary> StopRecording(std::string* error);
// Stops and deletes a recording (its pending folder too).
void CancelRecording();

struct PlaybackStatus
{
  bool playing = false;
  bool finished = false;
  // Polls replaced so far, and in the recording.
  u64 played = 0;
  u64 total = 0;
  // Emulated seconds since the start savestate.
  double seconds = 0.0;
  double recorded_seconds = 0.0;
  // The largest difference between the time of a replaced poll and the recorded one: 0 when the
  // game polled exactly as recorded.
  double max_drift_ms = 0.0;
};

// A worker thread: loads <report_folder>/recording/start.sav (the game must be the recording's)
// and replaces the polled input with the recording's until it ends; with pause_at_end, emulation
// pauses there. Emulation is paused when this returns; the caller resumes it.
bool StartPlayback(const std::string& report_folder, bool pause_at_end, std::string* error);
PlaybackStatus GetPlaybackStatus();
void StopPlayback();
}  // namespace IssueReport
