// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

// Issue reports (Tools > Issue Report, the VR menu, the agent's create_report): one folder per
// issue under User/Reports/<GameID> <Title>/<date time> <report title>/, with the picture, the
// pinned draws, a savestate, what frame interpolation did, the settings and the log, so the issue
// can be found and fixed from the folder alone. This file is the report itself (report.json,
// report.md) and the index of all reports (User/Reports/index.md). Design: docs/VR/Issue-Report.md.
namespace IssueReport
{
// report.json's format version.
constexpr int SCHEMA = 1;

enum class Status : u8
{
  Open,
  // A fix is committed, for the user to try (history: the commit).
  FixReady,
  // The user confirmed the fix.
  Confirmed,
  // The user tried the fix: the issue is still there.
  StillThere,
};
const char* GetStatusName(Status status);
std::optional<Status> ParseStatus(std::string_view name);

// A point (or a box) the user marked on the picture, with what they say about it.
struct Pin
{
  u32 number = 0;
  // 0: the left eye (or mono), 1: the right one.
  u32 eye = 0;
  // Fractions of the eye image, 0,0 at the top left.
  float u = 0.0f;
  float v = 0.0f;
  // A box dragged from (u, v) to (u2, v2).
  bool box = false;
  float u2 = 0.0f;
  float v2 = 0.0f;
  std::string note;
  // The draw on top at the point in the capture's draw-ID map (-1: none, or no map), and its row.
  s64 draw = -1;
  std::string draw_row;
  // On a frame of the recording (recording/frames/) rather than the capture's pictures: its number
  // (-1: the capture), and the in-between picture after it (25, 50, 75 %; 0: the frame itself).
  // Such a pin has no draw: the recording's frames have no draw-ID map.
  s64 frame = -1;
  u32 percent = 0;
};
// "recording/frames/000012-50.jpg" for a pin on a recording frame, and "pins/frame-000012-50.png"
// (the picture with its pins).
std::string GetPinFrameFile(const Pin& pin);
std::string GetPinMarkedFile(const Pin& pin);

struct StatusChange
{
  // Local time, "YYYY-MM-DD HH:MM".
  std::string date;
  Status status = Status::Open;
  // The fix's commit, or what the user saw.
  std::string note;
  // The build the change was made with.
  std::string build;
};

struct Report
{
  // The report's folder (absolute, no trailing separator). Not stored in report.json.
  std::string folder;

  // Local time of the capture, "YYYY-MM-DD HH:MM:SS".
  std::string created;
  std::string title;
  // Where in the game (a level, a menu): the user's words, games do not tell.
  std::string where;
  std::string what_wrong;
  std::string expected;

  std::string game_id;
  std::string game_title;
  u16 revision = 0;
  // Common::GetScmDescStr, GetScmRevGitStr, GetScmBranchStr.
  std::string build;
  std::string commit;
  std::string branch;

  std::vector<Pin> pins;
  Status status = Status::Open;
  std::vector<StatusChange> history;
  // Made from the VR menu: no notes or pins yet.
  bool needs_notes = false;
  // recording/ holds a recording of the inputs (Record Issue).
  bool has_recording = false;

  // The key facts for report.md: backend, mode, resolution, interpolation...
  std::vector<std::pair<std::string, std::string>> facts;
  // What the capture could not get (no draw-ID map in flat-screen mode, no interpolation...).
  std::vector<std::string> warnings;
};

// User/Reports/ (with a trailing separator).
std::string GetReportsDirectory();
// A name usable as a file or folder name on every system: no path or reserved characters, no
// control characters, no trailing dots or spaces, at most max_length bytes (UTF-8 kept whole).
std::string SanitizeFileName(std::string_view name, size_t max_length = 60);
// "G8ME01 Paper Mario The Thousand-Year Door".
std::string GetGameFolderName(std::string_view game_id, std::string_view game_title);
// "2026-12-06 14-32 Cap disappears" (created is "YYYY-MM-DD HH:MM:SS").
std::string GetReportFolderName(std::string_view created, std::string_view title);
// Local time now, "YYYY-MM-DD HH:MM:SS".
std::string GetLocalTimeString();

std::string ToJson(const Report& report);
std::optional<Report> FromJson(std::string_view json, std::string* error);
// report.md: what to read first. `files`: the folder's files (relative, '/' separated), listed
// with what they are.
std::string ToMarkdown(const Report& report, const std::vector<std::string>& files = {});
// User/Reports/index.md: one line per report, newest first. Report folders relative to the
// reports directory.
std::string FormatIndex(const std::vector<Report>& reports, std::string_view reports_directory);

// Writes report.json and report.md into report.folder, then index.md. False with *error on
// failure.
bool WriteReport(const Report& report, std::string* error);
std::optional<Report> LoadReport(const std::string& folder, std::string* error);
// Every report under User/Reports, newest first.
std::vector<Report> ListReports();
bool WriteIndex(std::string* error);
// Adds a status change (now, this build) and rewrites the report and the index.
bool SetStatus(Report& report, Status status, std::string note, std::string* error);
// The game folder of a report's folder ("<reports>/<game>"), or empty when folder is not a
// report's: a folder in a game's folder of reports_directory (not the pending captures'). The only
// folders a report's deletion removes.
std::string GetReportGameFolder(std::string_view folder, std::string_view reports_directory);
// After a report's folder was removed (the window moves it to the trash): removes its game's
// folder when nothing is left in it, and writes the index again.
bool ForgetReport(const std::string& folder, std::string* error);
}  // namespace IssueReport
