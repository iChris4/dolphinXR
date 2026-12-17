// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "Core/IssueReport/InputRecorder.h"
#include "Core/IssueReport/RecordingFrames.h"
#include "Core/IssueReport/Report.h"
#include "Core/IssueReport/ReportCapture.h"

using namespace IssueReport;

TEST(IssueReport, PadPollRoundTrip)
{
  RecordedPoll poll{.ticks = 1'215'000, .field = 3, .port = 1, .wiimote = false};
  poll.pad.button = PAD_BUTTON_A | PAD_BUTTON_START | PAD_TRIGGER_Z;
  poll.pad.stickX = 200;
  poll.pad.stickY = 3;
  poll.pad.substickX = 7;
  poll.pad.substickY = 250;
  poll.pad.triggerLeft = 9;
  poll.pad.triggerRight = 255;
  poll.pad.analogA = 1;
  poll.pad.analogB = 2;
  poll.pad.switches = 5;
  poll.pad.isConnected = false;

  const std::string line = FormatRecordedPoll(poll, 486'000'000);
  EXPECT_NE(line.find(R"("t":0.0025,)"), std::string::npos) << line;
  EXPECT_NE(line.find(R"("pad":2,"buttons":"A START Z","stick":[200,3])"), std::string::npos)
      << line;

  std::string error;
  const std::optional<RecordedPoll> parsed = ParseRecordedPoll(line, &error);
  ASSERT_TRUE(parsed) << error;
  EXPECT_EQ(parsed->ticks, poll.ticks);
  EXPECT_EQ(parsed->field, poll.field);
  EXPECT_EQ(parsed->port, 1);
  EXPECT_FALSE(parsed->wiimote);
  EXPECT_EQ(parsed->pad.button, poll.pad.button);
  EXPECT_EQ(parsed->pad.stickX, 200);
  EXPECT_EQ(parsed->pad.stickY, 3);
  EXPECT_EQ(parsed->pad.substickX, 7);
  EXPECT_EQ(parsed->pad.substickY, 250);
  EXPECT_EQ(parsed->pad.triggerLeft, 9);
  EXPECT_EQ(parsed->pad.triggerRight, 255);
  EXPECT_EQ(parsed->pad.analogA, 1);
  EXPECT_EQ(parsed->pad.analogB, 2);
  EXPECT_EQ(parsed->pad.switches, 5);
  EXPECT_FALSE(parsed->pad.isConnected);
}

TEST(IssueReport, WiimotePollRoundTrip)
{
  WiimoteEmu::DesiredWiimoteState state;
  state.buttons.a = 1;
  state.buttons.home = 1;
  // Values the serialized state keeps as they are (it rounds the low bit of Y and Z: 510 reads 511,
  // 621 reads 620).
  state.acceleration = WiimoteCommon::AccelData({500, 511, 620});
  state.camera_points[0] = WiimoteEmu::CameraPoint({100, 200}, 3);
  const RecordedPoll poll{.ticks = 42,
                          .field = 0,
                          .port = 0,
                          .wiimote = true,
                          .wiimote_state = WiimoteEmu::SerializeDesiredState(state)};

  const std::string line = FormatRecordedPoll(poll, 486'000'000);
  EXPECT_NE(line.find(R"("wiimote":1,"buttons":"A HOME","accel":[500,511,620],"ir":[100,200])"),
            std::string::npos)
      << line;

  std::string error;
  const std::optional<RecordedPoll> parsed = ParseRecordedPoll(line, &error);
  ASSERT_TRUE(parsed) << error;
  EXPECT_TRUE(parsed->wiimote);
  EXPECT_EQ(parsed->port, 0);
  ASSERT_EQ(parsed->wiimote_state.length, poll.wiimote_state.length);
  for (size_t i = 0; i < poll.wiimote_state.length; ++i)
    EXPECT_EQ(parsed->wiimote_state.data[i], poll.wiimote_state.data[i]) << i;
  WiimoteEmu::DesiredWiimoteState played;
  ASSERT_TRUE(WiimoteEmu::DeserializeDesiredState(&played, parsed->wiimote_state));
  EXPECT_EQ(played.buttons.hex, state.buttons.hex);
  EXPECT_TRUE(played.camera_points[0] == state.camera_points[0]);
}

TEST(IssueReport, PollRejected)
{
  std::string error;
  EXPECT_FALSE(ParseRecordedPoll("not json", &error));
  EXPECT_FALSE(ParseRecordedPoll(R"({"pad":5,"data":"000000000000000000000000"})", &error));
  EXPECT_FALSE(ParseRecordedPoll(R"({"pad":1,"data":"0000"})", &error));
  EXPECT_FALSE(ParseRecordedPoll(R"({"pad":1,"data":"zz"})", &error));
  EXPECT_FALSE(error.empty());
}

TEST(IssueReport, SanitizeFileName)
{
  EXPECT_EQ(SanitizeFileName("Cap: gone?"), "Cap gone");
  EXPECT_EQ(SanitizeFileName("  a/b\\c  "), "a b c");
  EXPECT_EQ(SanitizeFileName("ends with dots..."), "ends with dots");
  EXPECT_EQ(SanitizeFileName("tab\there\nand line"), "tab here and line");
  EXPECT_EQ(SanitizeFileName("CON"), "_CON");
  EXPECT_EQ(SanitizeFileName("com1.txt"), "_com1.txt");
  EXPECT_EQ(SanitizeFileName("Console"), "Console");
  EXPECT_EQ(SanitizeFileName("<>:\"|?*"), "");
  // A UTF-8 sequence is never cut in the middle: "é" is two bytes.
  EXPECT_EQ(SanitizeFileName("abcé", 4), "abc");
  EXPECT_EQ(SanitizeFileName("abcé", 5), "abcé");
}

TEST(IssueReport, FolderNames)
{
  EXPECT_EQ(GetReportFolderName("2026-12-06 14:32:05", "Cap: gone?"), "2026-12-06 14-32 Cap gone");
  EXPECT_EQ(GetReportFolderName("2026-12-06 14:32:05", ""), "2026-12-06 14-32");
  EXPECT_EQ(GetGameFolderName("G8ME01", "Paper Mario: The Thousand-Year Door"),
            "G8ME01 Paper Mario The Thousand-Year Door");
  EXPECT_EQ(GetGameFolderName("", ""), "Unknown game");
}

TEST(IssueReport, Status)
{
  for (const Status status :
       {Status::Open, Status::FixReady, Status::Confirmed, Status::StillThere})
  {
    EXPECT_EQ(ParseStatus(GetStatusName(status)), status);
  }
  EXPECT_EQ(ParseStatus("fix_ready"), Status::FixReady);
  EXPECT_EQ(ParseStatus("fixed"), std::nullopt);
}

TEST(IssueReport, JsonRoundTrip)
{
  Report report;
  report.created = "2026-12-06 14:32:05";
  report.title = "Cap \"disappears\"";
  report.where = "Rogueport | docks";
  report.what_wrong = "Line one\nLine two";
  report.expected = "It stays";
  report.game_id = "G8ME01";
  report.game_title = "Paper Mario";
  report.revision = 1;
  report.build = "2609-1238";
  report.commit = "abc";
  report.branch = "openxr-work";
  report.status = Status::StillThere;
  report.history.push_back({.date = "2026-12-07 10:00",
                            .status = Status::FixReady,
                            .note = "commit def",
                            .build = "2609-1240"});
  report.needs_notes = true;
  report.has_recording = true;
  report.pins.push_back({.number = 1,
                         .eye = 1,
                         .u = 0.25f,
                         .v = 0.75f,
                         .box = true,
                         .u2 = 0.5f,
                         .v2 = 0.875f,
                         .note = "here",
                         .draw = 14,
                         .draw_row = "#14 ..."});
  report.pins.push_back({.number = 2, .u = 0.125f, .v = 0.5f});
  report.facts = {{"Mode", "VR"}, {"Internal resolution", "3x native"}};
  report.warnings = {"No savestate"};

  std::string error;
  const std::optional<Report> loaded = FromJson(ToJson(report), &error);
  ASSERT_TRUE(loaded) << error;
  EXPECT_EQ(loaded->created, report.created);
  EXPECT_EQ(loaded->title, report.title);
  EXPECT_EQ(loaded->where, report.where);
  EXPECT_EQ(loaded->what_wrong, report.what_wrong);
  EXPECT_EQ(loaded->expected, report.expected);
  EXPECT_EQ(loaded->game_id, report.game_id);
  EXPECT_EQ(loaded->game_title, report.game_title);
  EXPECT_EQ(loaded->revision, report.revision);
  EXPECT_EQ(loaded->build, report.build);
  EXPECT_EQ(loaded->commit, report.commit);
  EXPECT_EQ(loaded->branch, report.branch);
  EXPECT_EQ(loaded->status, Status::StillThere);
  ASSERT_EQ(loaded->history.size(), 1u);
  EXPECT_EQ(loaded->history[0].status, Status::FixReady);
  EXPECT_EQ(loaded->history[0].note, "commit def");
  EXPECT_TRUE(loaded->needs_notes);
  EXPECT_TRUE(loaded->has_recording);
  ASSERT_EQ(loaded->pins.size(), 2u);
  EXPECT_EQ(loaded->pins[0].eye, 1u);
  EXPECT_FLOAT_EQ(loaded->pins[0].u, 0.25f);
  EXPECT_FLOAT_EQ(loaded->pins[0].v2, 0.875f);
  EXPECT_TRUE(loaded->pins[0].box);
  EXPECT_EQ(loaded->pins[0].draw, 14);
  EXPECT_EQ(loaded->pins[0].note, "here");
  EXPECT_FALSE(loaded->pins[1].box);
  EXPECT_EQ(loaded->pins[1].draw, -1);
  EXPECT_EQ(loaded->facts, report.facts);
  EXPECT_EQ(loaded->warnings, report.warnings);
}

TEST(IssueReport, JsonRejected)
{
  std::string error;
  EXPECT_FALSE(FromJson("not json", &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(FromJson("[1, 2]", &error));
  EXPECT_FALSE(FromJson(R"({"schema": 99})", &error));
  // Missing fields take their defaults.
  const std::optional<Report> minimal = FromJson(R"({"schema": 1, "title": "t"})", &error);
  ASSERT_TRUE(minimal);
  EXPECT_EQ(minimal->title, "t");
  EXPECT_EQ(minimal->status, Status::Open);
}

TEST(IssueReport, Index)
{
  Report report;
  report.folder = "/r/G8ME01 Paper Mario/2026-12-06 14-32 Cap";
  report.created = "2026-12-06 14:32:05";
  report.title = "a | b";
  report.where = "line\nbreak";
  report.game_id = "G8ME01";
  const std::string index = FormatIndex({report}, "/r/");
  EXPECT_NE(index.find("| 2026-12-06 14:32 | open | G8ME01  | line break | a \\| b |"),
            std::string::npos)
      << index;
  EXPECT_NE(index.find("[report.md](<G8ME01 Paper Mario/2026-12-06 14-32 Cap/report.md>)"),
            std::string::npos)
      << index;
}

TEST(IssueReport, ReportGameFolder)
{
  const std::string reports = "C:/User/Reports/";
  EXPECT_EQ(GetReportGameFolder("C:/User/Reports/GSNE8P Sonic/2026-12-17 17-28 VR", reports),
            "C:/User/Reports/GSNE8P Sonic");
  EXPECT_EQ(GetReportGameFolder("C:/User/Reports\\GSNE8P Sonic\\2026-12-17 17-28 VR\\", reports),
            "C:/User/Reports/GSNE8P Sonic");
  // Not a report's folder: the reports or a game's folder, deeper, the pending captures',
  // elsewhere.
  for (const char* folder :
       {"C:/User/Reports", "C:/User/Reports/", "C:/User/Reports/GSNE8P Sonic",
        "C:/User/Reports/GSNE8P Sonic/report/recording", "C:/User/Reports/.pending/1-0",
        "C:/User/Reports/GSNE8P Sonic/..", "C:/User/Reports/../Config", "C:/User/ReportsX/a/b",
        "C:/User/Reports//b", "D:/Other/GSNE8P Sonic/report", ""})
  {
    EXPECT_EQ(GetReportGameFolder(folder, reports), "") << folder;
  }
  EXPECT_EQ(GetReportGameFolder("C:/User/Reports/a/b", ""), "");
}

TEST(IssueReport, MarkdownGroupsFiles)
{
  Report report;
  report.title = "t";
  const std::string md = ToMarkdown(report, {"interpolation/w0.25.png", "interpolation/w0.50.png",
                                             "log.txt", "pins/1.txt", "pins/2.txt", "zz.bin"});
  EXPECT_NE(md.find("- `interpolation/w0.25.png`, `interpolation/w0.50.png`: "), std::string::npos)
      << md;
  EXPECT_NE(md.find("- `pins/1.txt`, `pins/2.txt`: "), std::string::npos) << md;
  EXPECT_NE(md.find("- `zz.bin`\n"), std::string::npos) << md;
  EXPECT_NE(md.find("(not filled in)"), std::string::npos);
}

TEST(IssueReport, DrawPins)
{
  Image image{.name = "screenshot", .eye = 0, .width = 320, .height = 240};
  image.rgb.assign(size_t{image.width} * image.height * 3, 40);
  const std::vector<Pin> pins = {{.number = 7, .eye = 0, .u = 0.5f, .v = 0.5f},
                                 {.number = 8, .eye = 1, .u = 0.1f, .v = 0.1f}};
  const std::vector<u8> marked = DrawPins(image, pins);
  ASSERT_EQ(marked.size(), image.rgb.size());
  const auto pixel = [&marked, &image](u32 x, u32 y) {
    return &marked[(size_t{y} * image.width + x) * 3];
  };
  // The pin's centre dot is yellow.
  EXPECT_EQ(pixel(160, 120)[0], 255);
  EXPECT_EQ(pixel(160, 120)[2], 0);
  // The right eye's pin is not drawn on the left eye's picture.
  EXPECT_EQ(pixel(32, 24)[0], 40);
  // Far from the pin, the picture is unchanged.
  EXPECT_EQ(pixel(300, 230)[0], 40);
}

TEST(IssueReport, PinOnRecordingFrame)
{
  Report report;
  report.title = "t";
  report.has_recording = true;
  report.pins.push_back({.number = 1, .u = 0.5f, .v = 0.25f, .frame = 200});
  report.pins.push_back({.number = 2, .u = 0.5f, .v = 0.25f, .frame = 7, .percent = 50});
  std::string error;
  const std::optional<Report> loaded = FromJson(ToJson(report), &error);
  ASSERT_TRUE(loaded) << error;
  ASSERT_EQ(loaded->pins.size(), 2u);
  EXPECT_EQ(loaded->pins[0].frame, 200);
  EXPECT_EQ(loaded->pins[0].percent, 0u);
  EXPECT_EQ(loaded->pins[1].frame, 7);
  EXPECT_EQ(loaded->pins[1].percent, 50u);
  EXPECT_EQ(GetPinFrameFile(loaded->pins[0]), "recording/frames/000200.jpg");
  EXPECT_EQ(GetPinFrameFile(loaded->pins[1]), "recording/frames/000007-50.jpg");
  EXPECT_EQ(GetPinMarkedFile(loaded->pins[1]), "pins/frame-000007-50.png");
  const std::string md = ToMarkdown(*loaded, {});
  EXPECT_NE(md.find("1. Recording frame 200 (`recording/frames/000200.jpg`)"), std::string::npos)
      << md;

  // A pin of the capture keeps frame -1, and is not drawn on a recording frame's picture.
  Report capture_pin;
  capture_pin.pins.push_back({.number = 1, .u = 0.5f, .v = 0.5f});
  const std::optional<Report> capture_loaded = FromJson(ToJson(capture_pin), &error);
  ASSERT_TRUE(capture_loaded) << error;
  EXPECT_EQ(capture_loaded->pins[0].frame, -1);
  Image image{.name = "screenshot", .eye = 0, .width = 64, .height = 64};
  image.rgb.assign(size_t{image.width} * image.height * 3, 40);
  const std::vector<u8> marked = DrawPins(image, {{.number = 1, .u = 0.5f, .v = 0.5f, .frame = 3}});
  EXPECT_EQ(marked[(32 * 64 + 32) * 3], 40);
}

TEST(IssueReport, RecordedFrameRoundTrip)
{
  RecordedFrame frame{.number = 12,
                      .file = "000012.jpg",
                      .between = {{25, "000012-25.jpg"}, {50, "000012-50.jpg"}},
                      .seconds = 0.2004,
                      .polls = 24,
                      .blended = true,
                      .interpolation = "Frame 5: 3 draws\nline 2\n"};
  std::string error;
  const std::optional<RecordedFrame> loaded =
      ParseRecordedFrame(FormatRecordedFrame(frame), &error);
  ASSERT_TRUE(loaded) << error;
  EXPECT_EQ(loaded->number, 12u);
  EXPECT_EQ(loaded->file, "000012.jpg");
  EXPECT_EQ(loaded->between, frame.between);
  EXPECT_DOUBLE_EQ(loaded->seconds, 0.2);
  EXPECT_EQ(loaded->polls, 24u);
  EXPECT_TRUE(loaded->blended);
  EXPECT_EQ(loaded->interpolation, frame.interpolation);
  EXPECT_EQ(GetBlendNote(*loaded), "blended");
  EXPECT_EQ(FormatRecordedFrame(frame).find('\n'), std::string::npos);
}

TEST(IssueReport, RecordedFrameRejected)
{
  std::string error;
  EXPECT_FALSE(ParseRecordedFrame("not json", &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(ParseRecordedFrame(R"({"file": "000001.jpg"})", &error));
  EXPECT_FALSE(ParseRecordedFrame(R"({"frame": -1})", &error));
  // Paths out of the frames folder are dropped.
  const std::optional<RecordedFrame> frame = ParseRecordedFrame(
      R"({"frame": 3, "file": "../state.sav", "between": [[25, "a/b.jpg"], [50, "c:x.jpg"],)"
      R"( [75, "000003-75.jpg"], [1], "x"]})",
      &error);
  ASSERT_TRUE(frame) << error;
  EXPECT_TRUE(frame->file.empty());
  ASSERT_EQ(frame->between.size(), 1u);
  EXPECT_EQ(frame->between[0].first, 75u);
}

TEST(IssueReport, BlendNoteAndFramesSummary)
{
  RecordedFrame frame{.number = 1, .blended = false};
  EXPECT_EQ(GetBlendNote(frame), "");
  frame.interpolation = "Frame 9: 10 draws\nThe camera cut between the frames.\n";
  EXPECT_EQ(GetBlendNote(frame), "camera cut");
  frame.interpolation = "Frame 9: 10 draws\nNot replayable: an EFB copy (unsafe).\n";
  EXPECT_EQ(GetBlendNote(frame), "not replayable: an EFB copy");

  FramesSummary summary{.frames = 10, .between = 27, .interpolation = true, .seconds = 0.17};
  EXPECT_EQ(DescribeFrames(summary),
            "10 frames and 27 in-between pictures (frame interpolation) over 0.2 s, not to the "
            "end (stopped)");
  summary.complete = true;
  summary.interpolation = false;
  summary.missing = 2;
  EXPECT_EQ(DescribeFrames(summary), "10 frames over 0.2 s, 2 without a picture");
}
