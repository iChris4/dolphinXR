// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/IssueReport/InputRecorder.h"
#include "Core/IssueReport/Report.h"

namespace VR::AgentCapture
{
struct CapturedFrame;
struct DrawRecord;
}  // namespace VR::AgentCapture

namespace VR::FrameInterpolation
{
struct FrameDiagnostics;
}

// Making an issue report: the capture (picture, savestate, draws, frame interpolation, settings,
// log) is written into a pending folder at once; the notes and pins come after, and SaveReport
// moves the folder to its place. Shared by the Qt window, the VR menu and the agent tools.
namespace IssueReport
{
// A picture of the report, RGB8, rows top to bottom.
struct Image
{
  // "screenshot", "previous", "game", "w0.25", "frame" (file names without the extension).
  std::string name;
  // For the UI: "Screenshot", "Interpolated 25 %"...
  std::string label;
  // 0: the left eye (or mono), 1: the right one.
  u32 eye = 0;
  u32 width = 0;
  u32 height = 0;
  std::vector<u8> rgb;
};

struct Capture
{
  // Under User/Reports/.pending/ until the report is saved.
  std::string folder;
  bool saved = false;
  std::string created;
  std::string game_id;
  std::string game_title;
  u16 revision = 0;
  // Both eyes (a stereo VR session).
  bool stereo = false;
  // The screenshot first (each eye), then the frame interpolation's pictures.
  std::vector<Image> images;
  // The frame after the screenshot, with its draw-ID map: pins find their draw in it.
  std::shared_ptr<const VR::AgentCapture::CapturedFrame> frame;
  std::shared_ptr<const VR::FrameInterpolation::FrameDiagnostics> interpolation;
  std::vector<std::pair<std::string, std::string>> facts;
  std::vector<std::string> warnings;
  // The inputs recorded up to the capture (Record), in the folder's recording/.
  std::optional<RecordingSummary> recording;

  const Image* FindImage(std::string_view name, u32 eye) const;
};

struct CaptureOptions
{
  // Enter the agent server's call gate, so the report and an agent's tool call do not both step
  // frames. False for the agent's create_report, whose call holds it.
  bool enter_gate = true;
  // The weights of the frame interpolation's pictures between the frame before and the next.
  std::vector<float> weights = {0.25f, 0.5f, 0.75f};
  // Made from the VR menu (no notes yet).
  bool needs_notes = false;
  // A stopped recording: the capture goes into its pending folder. When the capture fails, the
  // folder is kept (the recording can be captured again).
  std::optional<RecordingSummary> recording;
};

// A worker thread, not the UI, CPU or video thread: pauses emulation (it stays paused), saves a
// savestate, takes the picture and captures the next frame (draws, draw-ID map, what frame
// interpolation did), and writes it all with the settings and the log into a pending folder.
// nullptr with *error when nothing could be captured; what is missing otherwise is in warnings.
std::shared_ptr<Capture> CaptureReport(const CaptureOptions& options, std::string* error);

// A new empty folder under User/Reports/.pending/, kept by CleanPendingFolders while this process
// uses it. Throws AgentServer::ToolError.
std::string CreatePendingFolder(const std::string& created);
// Deletes a folder made by CreatePendingFolder.
void DeletePendingFolder(const std::string& folder);

// The draw on top at (u, v) of eye `eye`'s picture (fractions, 0,0 top left), or nullptr.
const VR::AgentCapture::DrawRecord* FindDrawAt(const Capture& capture, u32 eye, float u, float v);
// Fills pin.draw and pin.draw_row from the draw-ID map.
void ResolvePin(const Capture& capture, Pin& pin);
// Where a draw is on top over eye `eye`'s picture, from the draw-ID map: one byte per cell (1:
// the draw), width x height cells covering the picture (the map's resolution). Empty without a
// map.
struct DrawMask
{
  u32 width = 0;
  u32 height = 0;
  std::vector<u8> cells;
};
DrawMask GetDrawMask(const Capture& capture, u32 eye, s64 draw);
// The picture with the pins of its eye drawn on it (numbered rings and boxes), RGB8.
std::vector<u8> DrawPins(const Image& image, const std::vector<Pin>& pins);

// Saves the report: moves the pending folder to User/Reports/<game>/<date title>/, writes the
// pins' files, the marked screenshot, report.json, report.md and the index. The caller gives the
// notes and the pins (numbered); the rest comes from the capture. Fills report.folder.
bool SaveReport(Capture& capture, Report& report, std::string* error);
// Deletes the pending folder of a capture that is not saved.
void DiscardCapture(Capture& capture);
// Deletes pending folders left behind (a crash while a report was open).
void CleanPendingFolders();

// The settings that change what is seen, the report's against the current ones: one line each,
// "- Immediate XFB: the report had on, now off" (empty when they match). For a retest (the
// window's Load State, the agent's load_report).
std::string DescribeSettingDifferences(const Report& report);
}  // namespace IssueReport
