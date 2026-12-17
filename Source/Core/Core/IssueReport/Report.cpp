// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/IssueReport/Report.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <ctime>

#include <fmt/format.h>
#include <picojson.h>

#include "Common/CommonPaths.h"
#include "Common/FileUtil.h"
#include "Common/StringUtil.h"
#include "Common/TimeUtil.h"
#include "Common/Version.h"

namespace IssueReport
{
namespace
{
constexpr std::array<const char*, 4> STATUS_NAMES = {"open", "fix ready", "confirmed",
                                                     "still there"};

picojson::value Str(std::string_view text)
{
  return picojson::value(std::string(text));
}

std::string GetString(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  return it != object.end() && it->second.is<std::string>() ? it->second.get<std::string>() : "";
}

double GetNumber(const picojson::object& object, const char* key, double fallback = 0.0)
{
  const auto it = object.find(key);
  return it != object.end() && it->second.is<double>() ? it->second.get<double>() : fallback;
}

bool GetBool(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  return it != object.end() && it->second.is<bool>() && it->second.get<bool>();
}

const picojson::object* GetObject(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  return it != object.end() && it->second.is<picojson::object>() ?
             &it->second.get<picojson::object>() :
             nullptr;
}

const picojson::array* GetArray(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  return it != object.end() && it->second.is<picojson::array>() ?
             &it->second.get<picojson::array>() :
             nullptr;
}

// One table cell of index.md: one line, no column separator.
std::string Cell(std::string_view text)
{
  std::string cell;
  for (const char c : text)
  {
    if (c == '|')
      cell += "\\|";
    else if (c == '\n' || c == '\r' || c == '\t')
      cell += ' ';
    else
      cell += c;
  }
  return cell;
}

// Text as one Markdown paragraph block (kept as written, an empty one marked).
std::string Block(std::string_view text)
{
  std::string block(StripWhitespace(text));
  return block.empty() ? "(not filled in)" : block;
}

std::string_view Eye(u32 eye)
{
  return eye == 0 ? "left eye" : "right eye";
}

// What each file of a report folder is, for report.md.
std::string DescribeFile(std::string_view file)
{
  struct Known
  {
    std::string_view prefix;
    std::string_view description;
  };
  static constexpr std::array<Known, 29> KNOWN = {{
      {"screenshot.png", "the picture when the report was made (left eye, or mono)"},
      {"screenshot-right.png", "the same, right eye"},
      {"screenshot-marked.png", "the picture with the numbered pins and boxes"},
      {"state.sav", "savestate, saved as the report was made (the picture is one frame later)"},
      {"pins/", "the pinned draw: its details, what frame interpolation did with it, override "
                "entries to start from"},
      {"capture/summary.txt", "the captured frame: draws by class, route, shaders"},
      {"capture/draws.txt", "every draw of the captured frame, one row each"},
      {"capture/copies.txt", "the frame's EFB copies"},
      {"capture/idmap", "the draw on top at each EFB pixel: index + 1 as 24-bit RGB (0: none)"},
      {"interpolation/draws.txt", "what frame interpolation did with each draw"},
      {"interpolation/status.txt", "whether interpolation runs, its last statistics windows"},
      {"interpolation/previous", "the game's picture of the frame before"},
      {"interpolation/game", "the game's picture of the frame"},
      {"interpolation/w", "the frame drawn by interpolation at that weight"},
      {"interpolation/frame", "the frame drawn again by interpolation (weight 1)"},
      {"config/settings.txt", "the settings, by layer (paths and accounts left out)"},
      {"config/patches.txt", "the game's VR patches and their state"},
      {"config/GameSettings/", "the user's game INI files (settings, codes)"},
      {"config/GameSettingsVR/", "the user's VR INI files (overrides, VR patches, VR settings)"},
      {"log.txt", "the last log lines"},
      {"recording/start.sav", "savestate where the recording starts"},
      {"recording/inputs.jsonl",
       "each controller poll from start.sav: time, field, buttons, sticks, and the exact values "
       "play_report replays"},
      {"recording/vr-input.jsonl", "the head and the VR controllers, once a field"},
      {"recording/info.json", "the recording's length and counts"},
      {"recording/frames/frames.jsonl",
       "the recording's frames drawn again: one line per game frame (its picture, the in-between "
       "pictures after it, time, polls played, frame interpolation's summary)"},
      {"recording/frames/info.json", "how the frames were drawn (counts, drift, complete)"},
      {"recording/frames/*", "the pictures: <frame>.jpg, and <frame>-25/50/75.jpg in between"},
      {"pins/frame-", "a recording frame with the pins put on it"},
      {"report.json", "this report for tools"},
  }};
  for (const Known& known : KNOWN)
  {
    if (file.starts_with(known.prefix))
      return std::string(known.description);
  }
  return {};
}

std::vector<std::string> ListFolderFiles(const std::string& folder)
{
  std::vector<std::string> files;
  const File::FSTEntry tree = File::ScanDirectoryTree(folder, true);
  const auto walk = [&files](const auto& self, const File::FSTEntry& entry,
                             const std::string& prefix) -> void {
    bool pictures = false;
    for (const File::FSTEntry& child : entry.children)
    {
      const std::string name = prefix + child.virtualName;
      if (child.isDirectory)
        self(self, child, name + "/");
      else if (prefix == "recording/frames/" && name.ends_with(".jpg"))
        pictures = true;
      else
        files.push_back(name);
    }
    // The recording's pictures (thousands): one entry for them all.
    if (pictures)
      files.push_back("recording/frames/*");
  };
  walk(walk, tree, "");
  std::ranges::sort(files);
  return files;
}
}  // namespace

std::string GetPinFrameFile(const Pin& pin)
{
  return pin.percent == 0 ? fmt::format("recording/frames/{:06}.jpg", pin.frame) :
                            fmt::format("recording/frames/{:06}-{:02}.jpg", pin.frame, pin.percent);
}

std::string GetPinMarkedFile(const Pin& pin)
{
  return pin.percent == 0 ? fmt::format("pins/frame-{:06}.png", pin.frame) :
                            fmt::format("pins/frame-{:06}-{:02}.png", pin.frame, pin.percent);
}

const char* GetStatusName(Status status)
{
  const size_t index = static_cast<size_t>(status);
  return index < STATUS_NAMES.size() ? STATUS_NAMES[index] : "open";
}

std::optional<Status> ParseStatus(std::string_view name)
{
  for (size_t i = 0; i < STATUS_NAMES.size(); ++i)
  {
    if (name == STATUS_NAMES[i])
      return static_cast<Status>(i);
  }
  // Also the tools' spelling.
  if (name == "fix_ready")
    return Status::FixReady;
  if (name == "still_there")
    return Status::StillThere;
  return std::nullopt;
}

std::string GetReportsDirectory()
{
  return File::GetUserPath(D_REPORTS_IDX);
}

std::string SanitizeFileName(std::string_view name, size_t max_length)
{
  std::string out;
  bool space = false;
  for (const char c : name)
  {
    const unsigned char u = static_cast<unsigned char>(c);
    const bool bad =
        u < 0x20 || u == 0x7F || std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos;
    if (bad || c == ' ')
    {
      space = !out.empty();
      continue;
    }
    if (space)
      out += ' ';
    space = false;
    out += c;
  }
  if (out.size() > max_length)
  {
    size_t cut = max_length;
    // Keep a UTF-8 sequence whole.
    while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80)
      --cut;
    out.resize(cut);
  }
  while (!out.empty() && (out.back() == '.' || out.back() == ' '))
    out.pop_back();

  // Windows' reserved device names.
  std::string upper = out.substr(0, out.find('.'));
  std::ranges::transform(upper, upper.begin(),
                         [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  static constexpr std::array<std::string_view, 4> DEVICES = {"CON", "PRN", "AUX", "NUL"};
  const bool numbered = upper.size() == 4 &&
                        (upper.starts_with("COM") || upper.starts_with("LPT")) && upper[3] >= '0' &&
                        upper[3] <= '9';
  if (numbered || std::ranges::find(DEVICES, upper) != DEVICES.end())
    out = "_" + out;
  return out;
}

std::string GetGameFolderName(std::string_view game_id, std::string_view game_title)
{
  std::string name = SanitizeFileName(fmt::format("{} {}", game_id, game_title), 80);
  return name.empty() ? std::string("Unknown game") : name;
}

std::string GetReportFolderName(std::string_view created, std::string_view title)
{
  // "YYYY-MM-DD HH:MM:SS" -> "YYYY-MM-DD HH-MM".
  std::string stamp(created.substr(0, std::min<size_t>(created.size(), 16)));
  std::ranges::replace(stamp, ':', '-');
  std::string name = SanitizeFileName(fmt::format("{} {}", stamp, title), 80);
  return name.empty() ? std::string("report") : name;
}

std::string GetLocalTimeString()
{
  const std::optional<std::tm> tm = Common::LocalTime(std::time(nullptr));
  if (!tm)
    return "1970-01-01 00:00:00";
  return fmt::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", tm->tm_year + 1900, tm->tm_mon + 1,
                     tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec);
}

std::string ToJson(const Report& report)
{
  picojson::object root;
  root["schema"] = picojson::value(static_cast<double>(SCHEMA));
  root["created"] = Str(report.created);
  root["title"] = Str(report.title);
  root["where"] = Str(report.where);
  root["what_wrong"] = Str(report.what_wrong);
  root["expected"] = Str(report.expected);

  picojson::object game;
  game["id"] = Str(report.game_id);
  game["title"] = Str(report.game_title);
  game["revision"] = picojson::value(static_cast<double>(report.revision));
  root["game"] = picojson::value(std::move(game));

  picojson::object build;
  build["desc"] = Str(report.build);
  build["commit"] = Str(report.commit);
  build["branch"] = Str(report.branch);
  root["build"] = picojson::value(std::move(build));

  root["status"] = Str(GetStatusName(report.status));
  picojson::array history;
  for (const StatusChange& change : report.history)
  {
    picojson::object entry;
    entry["date"] = Str(change.date);
    entry["status"] = Str(GetStatusName(change.status));
    entry["note"] = Str(change.note);
    entry["build"] = Str(change.build);
    history.emplace_back(std::move(entry));
  }
  root["history"] = picojson::value(std::move(history));
  root["needs_notes"] = picojson::value(report.needs_notes);
  root["has_recording"] = picojson::value(report.has_recording);

  picojson::array pins;
  for (const Pin& pin : report.pins)
  {
    picojson::object entry;
    entry["number"] = picojson::value(static_cast<double>(pin.number));
    entry["eye"] = picojson::value(static_cast<double>(pin.eye));
    entry["u"] = picojson::value(static_cast<double>(pin.u));
    entry["v"] = picojson::value(static_cast<double>(pin.v));
    entry["box"] = picojson::value(pin.box);
    if (pin.box)
    {
      entry["u2"] = picojson::value(static_cast<double>(pin.u2));
      entry["v2"] = picojson::value(static_cast<double>(pin.v2));
    }
    entry["note"] = Str(pin.note);
    entry["draw"] = picojson::value(static_cast<double>(pin.draw));
    entry["draw_row"] = Str(pin.draw_row);
    if (pin.frame >= 0)
    {
      entry["frame"] = picojson::value(static_cast<double>(pin.frame));
      entry["percent"] = picojson::value(static_cast<double>(pin.percent));
    }
    pins.emplace_back(std::move(entry));
  }
  root["pins"] = picojson::value(std::move(pins));

  picojson::array facts;
  for (const auto& [name, value] : report.facts)
    facts.emplace_back(picojson::array{Str(name), Str(value)});
  root["facts"] = picojson::value(std::move(facts));

  picojson::array warnings;
  for (const std::string& warning : report.warnings)
    warnings.push_back(Str(warning));
  root["warnings"] = picojson::value(std::move(warnings));

  return picojson::value(std::move(root)).serialize(true);
}

std::optional<Report> FromJson(std::string_view json, std::string* error)
{
  picojson::value value;
  const std::string parse_error = picojson::parse(value, std::string(json));
  if (!parse_error.empty() || !value.is<picojson::object>())
  {
    if (error)
      *error = parse_error.empty() ? "report.json is not an object." : parse_error;
    return std::nullopt;
  }
  const picojson::object& root = value.get<picojson::object>();
  if (GetNumber(root, "schema") > SCHEMA)
  {
    if (error)
      *error = "report.json was written by a newer build.";
    return std::nullopt;
  }

  Report report;
  report.created = GetString(root, "created");
  report.title = GetString(root, "title");
  report.where = GetString(root, "where");
  report.what_wrong = GetString(root, "what_wrong");
  report.expected = GetString(root, "expected");
  if (const picojson::object* game = GetObject(root, "game"))
  {
    report.game_id = GetString(*game, "id");
    report.game_title = GetString(*game, "title");
    report.revision = static_cast<u16>(GetNumber(*game, "revision"));
  }
  if (const picojson::object* build = GetObject(root, "build"))
  {
    report.build = GetString(*build, "desc");
    report.commit = GetString(*build, "commit");
    report.branch = GetString(*build, "branch");
  }
  report.status = ParseStatus(GetString(root, "status")).value_or(Status::Open);
  if (const picojson::array* history = GetArray(root, "history"))
  {
    for (const picojson::value& entry : *history)
    {
      if (!entry.is<picojson::object>())
        continue;
      const picojson::object& object = entry.get<picojson::object>();
      report.history.push_back(
          {.date = GetString(object, "date"),
           .status = ParseStatus(GetString(object, "status")).value_or(Status::Open),
           .note = GetString(object, "note"),
           .build = GetString(object, "build")});
    }
  }
  report.needs_notes = GetBool(root, "needs_notes");
  report.has_recording = GetBool(root, "has_recording");
  if (const picojson::array* pins = GetArray(root, "pins"))
  {
    for (const picojson::value& entry : *pins)
    {
      if (!entry.is<picojson::object>())
        continue;
      const picojson::object& object = entry.get<picojson::object>();
      Pin pin;
      pin.number = static_cast<u32>(GetNumber(object, "number"));
      pin.eye = static_cast<u32>(GetNumber(object, "eye"));
      pin.u = static_cast<float>(GetNumber(object, "u"));
      pin.v = static_cast<float>(GetNumber(object, "v"));
      pin.box = GetBool(object, "box");
      pin.u2 = static_cast<float>(GetNumber(object, "u2", pin.u));
      pin.v2 = static_cast<float>(GetNumber(object, "v2", pin.v));
      pin.note = GetString(object, "note");
      pin.draw = static_cast<s64>(GetNumber(object, "draw", -1.0));
      pin.draw_row = GetString(object, "draw_row");
      pin.frame = static_cast<s64>(GetNumber(object, "frame", -1.0));
      pin.percent = static_cast<u32>(GetNumber(object, "percent"));
      report.pins.push_back(std::move(pin));
    }
  }
  if (const picojson::array* facts = GetArray(root, "facts"))
  {
    for (const picojson::value& entry : *facts)
    {
      if (!entry.is<picojson::array>() || entry.get<picojson::array>().size() != 2)
        continue;
      const picojson::array& pair = entry.get<picojson::array>();
      report.facts.emplace_back(pair[0].is<std::string>() ? pair[0].get<std::string>() : "",
                                pair[1].is<std::string>() ? pair[1].get<std::string>() : "");
    }
  }
  if (const picojson::array* warnings = GetArray(root, "warnings"))
  {
    for (const picojson::value& entry : *warnings)
    {
      if (entry.is<std::string>())
        report.warnings.push_back(entry.get<std::string>());
    }
  }
  return report;
}

std::string ToMarkdown(const Report& report, const std::vector<std::string>& files)
{
  std::string md = fmt::format("# {}\n\n", report.title.empty() ? "(untitled)" : report.title);
  md += fmt::format("- Game: {} {} (revision {})\n", report.game_id, report.game_title,
                    report.revision);
  md += fmt::format("- Where: {}\n", report.where.empty() ? "(not given)" : report.where);
  md += fmt::format("- Status: {}\n", GetStatusName(report.status));
  md += fmt::format("- Made: {}\n", report.created);
  md += fmt::format("- Build: {} ({}, {})\n", report.build, report.commit, report.branch);
  if (report.needs_notes)
    md += "- Made in the headset: the notes and pins may still be missing.\n";

  md += "\n## What is wrong\n\n" + Block(report.what_wrong) + "\n";
  md += "\n## What I expected\n\n" + Block(report.expected) + "\n";

  md += "\n## Pins\n\n";
  if (report.pins.empty())
    md += "None.\n";
  for (const Pin& pin : report.pins)
  {
    if (pin.frame >= 0)
    {
      md += fmt::format(
          "{}. Recording frame {}{} (`{}`), ", pin.number, pin.frame,
          pin.percent != 0 ?
              fmt::format(" + {} % (drawn by interpolation towards the next)", pin.percent) :
              std::string(),
          GetPinFrameFile(pin));
    }
    else
    {
      md += fmt::format("{}. {}, ", pin.number, Eye(pin.eye));
    }
    md += pin.box ? fmt::format("box {:.1f}%,{:.1f}% to {:.1f}%,{:.1f}%", pin.u * 100.0f,
                                pin.v * 100.0f, pin.u2 * 100.0f, pin.v2 * 100.0f) :
                    fmt::format("at {:.1f}%,{:.1f}%", pin.u * 100.0f, pin.v * 100.0f);
    md += fmt::format(" of the picture: {}\n", pin.note.empty() ? "(no note)" : pin.note);
    if (pin.draw >= 0)
    {
      md += fmt::format("   - Draw #{} (pins/{}.txt): {}\n", pin.draw, pin.number,
                        pin.draw_row.empty() ? "-" : pin.draw_row);
    }
    else if (pin.frame >= 0)
    {
      md += fmt::format("   - No draw (the recording's frames have no draw-ID map); `{}` shows "
                        "the pin. play_report replays the recording to its end; capture the frame "
                        "there to find the draw.\n",
                        GetPinMarkedFile(pin));
    }
    else
    {
      md += "   - No draw found there (no draw-ID map, or nothing drawn).\n";
    }
  }

  md += "\n## System and settings\n\n";
  for (const auto& [name, value] : report.facts)
    md += fmt::format("- {}: {}\n", name, value);

  if (!report.warnings.empty())
  {
    md += "\n## What the capture could not get\n\n";
    for (const std::string& warning : report.warnings)
      md += "- " + warning + "\n";
  }

  if (!report.history.empty())
  {
    md += "\n## History\n\n";
    for (const StatusChange& change : report.history)
    {
      md += fmt::format("- {}: {}{} ({})\n", change.date, GetStatusName(change.status),
                        change.note.empty() ? "" : " - " + change.note, change.build);
    }
  }

  if (!files.empty())
  {
    md += "\n## Files\n";
    // One line for the files of one kind (the pins, the images of several weights).
    std::optional<std::string> last_description;
    const auto end_line = [&md, &last_description] {
      if (last_description && !last_description->empty())
        md += ": " + *last_description;
    };
    for (const std::string& file : files)
    {
      std::string description = DescribeFile(file);
      if (last_description && !description.empty() && description == *last_description)
      {
        md += fmt::format(", `{}`", file);
        continue;
      }
      end_line();
      md += fmt::format("\n- `{}`", file);
      last_description = std::move(description);
    }
    end_line();
    md += "\n";
  }
  return md;
}

std::string FormatIndex(const std::vector<Report>& reports, std::string_view reports_directory)
{
  std::string md = "# Issue reports\n\nNewest first. Each folder's report.md is the place to "
                   "start.\n\n| Made | Status | Game | Where | Title | Build | Report |\n"
                   "|---|---|---|---|---|---|---|\n";
  for (const Report& report : reports)
  {
    std::string relative = report.folder;
    if (relative.starts_with(reports_directory))
      relative = relative.substr(reports_directory.size());
    std::ranges::replace(relative, '\\', '/');
    md += fmt::format("| {} | {} | {} {} | {} | {} | {} | [report.md](<{}/report.md>) |\n",
                      Cell(report.created.substr(0, 16)), GetStatusName(report.status),
                      Cell(report.game_id), Cell(report.game_title), Cell(report.where),
                      Cell(report.title), Cell(report.build), relative);
  }
  return md;
}

bool WriteReport(const Report& report, std::string* error)
{
  if (report.folder.empty() || !File::CreateDirs(report.folder))
  {
    if (error)
      *error = fmt::format("Cannot create the folder {}.", report.folder);
    return false;
  }
  if (!File::WriteStringToFile(report.folder + "/report.json", ToJson(report)))
  {
    if (error)
      *error = fmt::format("Cannot write {}/report.json.", report.folder);
    return false;
  }
  std::vector<std::string> files = ListFolderFiles(report.folder);
  std::erase(files, "report.md");
  if (!File::WriteStringToFile(report.folder + "/report.md", ToMarkdown(report, files)))
  {
    if (error)
      *error = fmt::format("Cannot write {}/report.md.", report.folder);
    return false;
  }
  return WriteIndex(error);
}

std::optional<Report> LoadReport(const std::string& folder, std::string* error)
{
  std::string json;
  if (!File::ReadFileToString(folder + "/report.json", json))
  {
    if (error)
      *error = fmt::format("No report.json in {}.", folder);
    return std::nullopt;
  }
  std::optional<Report> report = FromJson(json, error);
  if (report)
  {
    report->folder = folder;
    while (!report->folder.empty() &&
           (report->folder.back() == '/' || report->folder.back() == '\\'))
    {
      report->folder.pop_back();
    }
  }
  return report;
}

std::vector<Report> ListReports()
{
  std::vector<Report> reports;
  const std::string directory = GetReportsDirectory();
  const File::FSTEntry tree = File::ScanDirectoryTree(directory, false);
  for (const File::FSTEntry& game : tree.children)
  {
    if (!game.isDirectory || game.virtualName.starts_with("."))
      continue;
    const File::FSTEntry game_tree = File::ScanDirectoryTree(game.physicalName, false);
    for (const File::FSTEntry& entry : game_tree.children)
    {
      if (!entry.isDirectory)
        continue;
      std::string folder = entry.physicalName;
      while (!folder.empty() && (folder.back() == '/' || folder.back() == '\\'))
        folder.pop_back();
      if (std::optional<Report> report = LoadReport(folder, nullptr))
        reports.push_back(std::move(*report));
    }
  }
  std::ranges::sort(reports, [](const Report& a, const Report& b) {
    return a.created != b.created ? a.created > b.created : a.folder > b.folder;
  });
  return reports;
}

bool WriteIndex(std::string* error)
{
  const std::string directory = GetReportsDirectory();
  if (!File::CreateDirs(directory))
  {
    if (error)
      *error = fmt::format("Cannot create {}.", directory);
    return false;
  }
  if (!File::WriteStringToFile(directory + "index.md", FormatIndex(ListReports(), directory)))
  {
    if (error)
      *error = fmt::format("Cannot write {}index.md.", directory);
    return false;
  }
  return true;
}

std::string GetReportGameFolder(std::string_view folder, std::string_view reports_directory)
{
  const auto is_separator = [](char c) { return c == '/' || c == '\\'; };
  while (!reports_directory.empty() && is_separator(reports_directory.back()))
    reports_directory.remove_suffix(1);
  if (reports_directory.empty() || folder.size() <= reports_directory.size() ||
      !folder.starts_with(reports_directory) || !is_separator(folder[reports_directory.size()]))
  {
    return {};
  }
  // Exactly <game>/<report> below it, without "." or ".." (or a hidden folder: the pending
  // captures').
  std::string_view rest = folder.substr(reports_directory.size() + 1);
  while (!rest.empty() && is_separator(rest.back()))
    rest.remove_suffix(1);
  std::vector<std::string_view> parts;
  while (!rest.empty())
  {
    const size_t end = std::ranges::find_if(rest, is_separator) - rest.begin();
    parts.push_back(rest.substr(0, end));
    rest = rest.substr(std::min(end + 1, rest.size()));
  }
  if (parts.size() != 2)
    return {};
  for (const std::string_view part : parts)
  {
    if (part.empty() || part.starts_with('.'))
      return {};
  }
  return fmt::format("{}/{}", reports_directory, parts[0]);
}

bool ForgetReport(const std::string& folder, std::string* error)
{
  const std::string game_folder = GetReportGameFolder(folder, GetReportsDirectory());
  if (!game_folder.empty() && File::IsDirectory(game_folder) &&
      File::ScanDirectoryTree(game_folder, false).children.empty())
  {
    File::DeleteDir(game_folder, File::IfAbsentBehavior::NoConsoleWarning);
  }
  return WriteIndex(error);
}

bool SetStatus(Report& report, Status status, std::string note, std::string* error)
{
  report.status = status;
  report.history.push_back({.date = GetLocalTimeString().substr(0, 16),
                            .status = status,
                            .note = std::move(note),
                            .build = Common::GetScmDescStr()});
  return WriteReport(report, error);
}
}  // namespace IssueReport
