// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "Core/IssueReport/Report.h"
#include "Core/IssueReport/ReportCapture.h"

using namespace IssueReport;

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
