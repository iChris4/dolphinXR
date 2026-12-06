// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The issue report tools: list, read and load the user's reports (Tools > Issue Report), make one,
// and follow its status.

#include <algorithm>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "Common/FileUtil.h"
#include "Common/StringUtil.h"
#include "Core/AgentServer/AgentServer.h"
#include "Core/AgentServer/ToolHelpers.h"
#include "Core/AgentServer/ToolRegistry.h"
#include "Core/AgentServer/Tools/Tools.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/IssueReport/Report.h"
#include "Core/IssueReport/ReportCapture.h"

namespace AgentServer
{
namespace
{
using namespace std::chrono_literals;

// A report by its number in list_reports (1: the newest) or its folder (absolute, or relative to
// User/Reports).
IssueReport::Report ResolveReport(const ToolArgs& args)
{
  const std::string key = args.RequireString("report");
  const std::vector<IssueReport::Report> reports = IssueReport::ListReports();
  if (!key.empty() && std::ranges::all_of(key, [](char c) { return c >= '0' && c <= '9'; }))
  {
    const size_t number = std::stoul(key);
    if (number < 1 || number > reports.size())
    {
      throw ToolError(fmt::format("There are {} reports: give a number from 1 (the newest) to {}.",
                                  reports.size(), reports.size()));
    }
    return reports[number - 1];
  }
  std::string folder = key;
  while (!folder.empty() && (folder.back() == '/' || folder.back() == '\\'))
    folder.pop_back();
  if (folder.ends_with("report.json") || folder.ends_with("report.md"))
    folder = folder.substr(0, folder.find_last_of("/\\"));
  if (!File::IsDirectory(folder))
    folder = IssueReport::GetReportsDirectory() + folder;
  std::string error;
  std::optional<IssueReport::Report> report = IssueReport::LoadReport(folder, &error);
  if (!report)
    throw ToolError(error);
  return std::move(*report);
}

void AddPng(ToolResult& result, const std::string& path)
{
  std::string data;
  if (File::ReadFileToString(path, data))
    result.AddImagePng({reinterpret_cast<const u8*>(data.data()), data.size()});
}

ToolResult ListReportsTool(const ToolArgs& args)
{
  const std::string game = args.GetString("game");
  const std::string status = args.GetString("status");
  if (!status.empty() && !IssueReport::ParseStatus(status))
    throw ToolError("status is open, fix ready, confirmed or still there.");
  const std::vector<IssueReport::Report> reports = IssueReport::ListReports();
  std::string text = fmt::format("{} report(s) in {} (newest first; the number is what "
                                 "get_report, load_report and set_report_status take).\n",
                                 reports.size(), IssueReport::GetReportsDirectory());
  size_t shown = 0;
  for (size_t i = 0; i < reports.size(); ++i)
  {
    const IssueReport::Report& report = reports[i];
    if (!game.empty() && !report.game_id.starts_with(game))
      continue;
    if (!status.empty() && report.status != *IssueReport::ParseStatus(status))
      continue;
    text +=
        fmt::format("{}. {} | {} | {} {} | {} | {}{} | {}\n", i + 1, report.created.substr(0, 16),
                    IssueReport::GetStatusName(report.status), report.game_id, report.game_title,
                    report.where.empty() ? "-" : report.where, report.title,
                    report.needs_notes ? " (no notes yet)" : "", report.folder);
    ++shown;
  }
  if (shown == 0)
    text += "None match.\n";
  return ToolResult::Text(std::move(text));
}

ToolResult GetReportTool(const ToolArgs& args)
{
  const IssueReport::Report report = ResolveReport(args);
  std::string markdown;
  File::ReadFileToString(report.folder + "/report.md", markdown);
  ToolResult result = ToolResult::Text(fmt::format(
      "{}\n\nFolder: {}\nPins name the draw in the frame after the screenshot (its draw-ID "
      "map); pins/<n>.txt has the draw's details. load_report boots nothing: start the game, "
      "then load_report loads state.sav.",
      markdown, report.folder));
  if (args.GetBool("images", true))
  {
    const std::string marked = report.folder + "/screenshot-marked.png";
    AddPng(result, File::Exists(marked) ? marked : report.folder + "/screenshot.png");
    const std::string marked_right = report.folder + "/screenshot-marked-right.png";
    if (File::Exists(marked_right))
      AddPng(result, marked_right);
  }
  return result;
}

ToolResult LoadReportTool(const ToolArgs& args)
{
  const IssueReport::Report report = ResolveReport(args);
  RequireGame();
  const SConfig& config = SConfig::GetInstance();
  if (config.GetGameID() != report.game_id)
  {
    throw ToolError(fmt::format("The report is for {} ({}), and {} runs: boot that game first "
                                "(boot_game).",
                                report.game_id, report.game_title, config.GetGameID()));
  }
  const std::string state = report.folder + "/state.sav";
  if (!File::Exists(state))
    throw ToolError("The report has no savestate (see its \"could not get\" list).");
  LoadStateAndWait(state, 30s);
  PauseEmulation();

  // The settings that change what is seen, then and now.
  std::string differences;
  const auto fact = [&report](std::string_view name) -> std::string {
    for (const auto& [key, value] : report.facts)
    {
      if (key == name)
        return value;
    }
    return {};
  };
  const auto compare = [&](std::string_view name, const std::string& now) {
    const std::string then = fact(name);
    if (!then.empty() && then != now)
      differences += fmt::format("- {}: the report had {}, now {}\n", name, then, now);
  };
  compare("Internal resolution", fmt::format("{}x native", Config::Get(Config::GFX_EFB_SCALE)));
  compare("Immediate XFB", Config::Get(Config::GFX_HACK_IMMEDIATE_XFB) ? "on" : "off");
  const std::string cpu = fact("Emulated CPU");
  const bool dual_core_then = cpu.starts_with("dual core");
  if (!cpu.empty() && dual_core_then != Config::Get(Config::MAIN_CPU_THREAD))
  {
    differences += fmt::format("- Emulated CPU: the report had {}, now {}\n", cpu,
                               Config::Get(Config::MAIN_CPU_THREAD) ? "dual core" : "single core");
  }
  std::string text =
      fmt::format("Loaded the savestate of \"{}\" ({}). Emulation is paused at the place of the "
                  "report; its picture is one frame later.\n",
                  report.title, report.created);
  text += differences.empty() ?
              "The key settings match the report's (config/settings.txt has them all).\n" :
              "Settings that differ (set them with -C at launch or set_vr_setting; "
              "config/settings.txt has them all):\n" +
                  differences;
  for (const auto& [name, value] : report.facts)
  {
    if (name == "Video backend" || name == "Mode" || name == "Frame interpolation")
      text += fmt::format("Report's {}: {}\n", name, value);
  }
  return ToolResult::Text(text + DescribeEmulationState());
}

ToolResult CreateReportTool(const ToolArgs& args)
{
  IssueReport::CaptureOptions options;
  options.enter_gate = false;
  std::string error;
  const std::shared_ptr<IssueReport::Capture> capture = IssueReport::CaptureReport(options, &error);
  if (!capture)
    throw ToolError(error);

  IssueReport::Report report;
  report.title = args.GetString("title", "Agent report");
  report.where = args.GetString("where");
  report.what_wrong = args.GetString("what_wrong");
  report.expected = args.GetString("expected");
  if (const picojson::array* pins = args.GetArray("pins"))
  {
    for (const picojson::value& value : *pins)
    {
      if (!value.is<picojson::object>())
        throw ToolError("pins: objects with u, v (and eye, note, u2, v2).");
      const ToolArgs pin_args(value.get<picojson::object>());
      IssueReport::Pin pin;
      pin.number = static_cast<u32>(report.pins.size() + 1);
      pin.eye = static_cast<u32>(std::clamp<s64>(pin_args.GetInt("eye", 0), 0, 1));
      pin.u = static_cast<float>(std::clamp(pin_args.GetNumber("u", 0.5), 0.0, 1.0));
      pin.v = static_cast<float>(std::clamp(pin_args.GetNumber("v", 0.5), 0.0, 1.0));
      if (pin_args.Has("u2") && pin_args.Has("v2"))
      {
        pin.box = true;
        pin.u2 = static_cast<float>(std::clamp(pin_args.GetNumber("u2", pin.u), 0.0, 1.0));
        pin.v2 = static_cast<float>(std::clamp(pin_args.GetNumber("v2", pin.v), 0.0, 1.0));
      }
      pin.note = pin_args.GetString("note");
      report.pins.push_back(std::move(pin));
    }
  }
  if (!IssueReport::SaveReport(*capture, report, &error))
  {
    IssueReport::DiscardCapture(*capture);
    throw ToolError(error);
  }
  std::string markdown;
  File::ReadFileToString(report.folder + "/report.md", markdown);
  ToolResult result = ToolResult::Text(
      fmt::format("Saved {}. Emulation is paused.\n\n{}", report.folder, markdown));
  const std::string marked = report.folder + "/screenshot-marked.png";
  AddPng(result, File::Exists(marked) ? marked : report.folder + "/screenshot.png");
  return result;
}

ToolResult SetReportStatusTool(const ToolArgs& args)
{
  IssueReport::Report report = ResolveReport(args);
  const std::optional<IssueReport::Status> status =
      IssueReport::ParseStatus(args.RequireString("status"));
  if (!status)
    throw ToolError("status is open, fix ready, confirmed or still there.");
  std::string error;
  if (!IssueReport::SetStatus(report, *status, args.GetString("note"), &error))
    throw ToolError(error);
  return ToolResult::Text(fmt::format("\"{}\" is now {}. index.md is updated.", report.title,
                                      IssueReport::GetStatusName(*status)));
}
}  // namespace

void RegisterReportTools(ToolRegistry& registry, Server&)
{
  registry.Add(
      {.name = "list_reports",
       .title = "List issue reports",
       .description =
           "Lists the user's issue reports (Tools > Issue Report, the VR menu, create_report), "
           "newest first: number, date, status, game, where, title, folder. Each folder holds "
           "report.md (read first), the screenshot with numbered pins, a savestate, the "
           "pinned draws (pins/<n>.txt), the captured frame (capture/), what frame interpolation "
           "did (interpolation/), the settings (config/) and the log.",
       .input_schema = Schema()
                           .String("game", "Only this game ID (or its first letters).")
                           .String("status", "Only this status.",
                                   {"open", "fix ready", "confirmed", "still there"})
                           .Build(),
       .read_only = true,
       .idempotent = true,
       .handler = ListReportsTool});

  registry.Add(
      {.name = "get_report",
       .title = "Read an issue report",
       .description = "A report's report.md and its screenshot with the pins. The "
                      "folder's other files (pins/<n>.txt, capture/, interpolation/, "
                      "config/, log.txt) are plain files to read.",
       .input_schema = Schema()
                           .String("report", "Its number in list_reports (1: the newest) or its "
                                             "folder.")
                           .Boolean("images", "The screenshot with the pins (default true).")
                           .Required({"report"})
                           .Build(),
       .read_only = true,
       .idempotent = true,
       .handler = GetReportTool});

  registry.Add(
      {.name = "load_report",
       .title = "Load an issue report's savestate",
       .description =
           "Loads a report's savestate into the running game (boot its game first with "
           "boot_game) and pauses, at the place of the report. Lists the key settings that differ "
           "from the report's.",
       .input_schema = Schema()
                           .String("report", "Its number in list_reports (1: the newest) or its "
                                             "folder.")
                           .Required({"report"})
                           .Build(),
       .handler = LoadReportTool});

  registry.Add(
      {.name = "create_report",
       .title = "Make an issue report",
       .description =
           "Makes an issue report of the running game as Tools > Issue Report does: pauses, saves "
           "a savestate, takes the picture, captures the next frame (draws, draw-ID map, frame "
           "interpolation's pictures and decisions), the settings and the log, and saves it under "
           "User/Reports with the notes and pins given. Emulation stays paused.",
       .input_schema = Schema()
                           .String("title", "A short title.")
                           .String("where", "Where in the game.")
                           .String("what_wrong", "What is wrong.")
                           .String("expected", "What was expected.")
                           .ArrayOf("pins", "Points (or boxes with u2, v2) of the picture.",
                                    Schema()
                                        .Number("u", "Across the picture, 0 (left) to 1 (right).")
                                        .Number("v", "Down the picture, 0 (top) to 1 (bottom).")
                                        .Number("u2", "A box's other corner.")
                                        .Number("v2", "A box's other corner.")
                                        .Integer("eye", "0 left (or mono), 1 right.", 0, 1)
                                        .String("note", "What is wrong there.")
                                        .Required({"u", "v"})
                                        .Build())
                           .Build(),
       .handler = CreateReportTool});

  registry.Add(
      {.name = "set_report_status",
       .title = "Set an issue report's status",
       .description =
           "Follows a report: fix ready (note: the commit), confirmed (the user saw it fixed), "
           "still there (note: what the user saw), or open. Adds a dated entry to its history and "
           "rewrites report.md and index.md.",
       .input_schema = Schema()
                           .String("report", "Its number in list_reports (1: the newest) or its "
                                             "folder.")
                           .String("status", "The new status.",
                                   {"open", "fix ready", "confirmed", "still there"})
                           .String("note", "The commit of a fix, or what was seen.")
                           .Required({"report", "status"})
                           .Build(),
       .handler = SetReportStatusTool});
}
}  // namespace AgentServer
