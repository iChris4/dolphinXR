// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/IssueReport/RecordingFrames.h"

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>

#include <fmt/format.h>
#include <picojson.h>

#include "Common/FileUtil.h"
#include "Common/HookableEvent.h"
#include "Common/IOFile.h"
#include "Common/StringUtil.h"
#include "Core/AgentServer/AgentServer.h"
#include "Core/AgentServer/CallGate.h"
#include "Core/AgentServer/ToolHelpers.h"
#include "Core/AgentServer/ToolRegistry.h"
#include "Core/AgentServer/Tools/Tools.h"
#include "Core/Core.h"
#include "Core/IssueReport/InputRecorder.h"
#include "Core/System.h"
#include "VideoCommon/VR/AgentCapture.h"
#include "VideoCommon/VR/FrameInterpolation.h"
#include "VideoCommon/VideoEvents.h"

namespace IssueReport
{
namespace
{
using namespace std::chrono_literals;
using VR::FrameInterpolation::DiagnosticImage;
using VR::FrameInterpolation::FrameDiagnostics;

constexpr int SCHEMA = 1;
constexpr const char* FRAMES_DIR = "/recording/frames/";
// Frames waiting to be written: the video thread waits beyond (a few hundred MB at most).
constexpr size_t MAX_QUEUED = 8;
// With no new frame for so long while the game runs, the playback is given up.
constexpr auto NO_FRAME_TIMEOUT = 20s;
// Paused by someone else for so long: stopped.
constexpr auto PAUSED_TIMEOUT = 2s;

// A frame from the video thread: frame interpolation's diagnostics, or the picture shown when
// interpolation does not run (plain).
struct Item
{
  std::shared_ptr<FrameDiagnostics> diagnostics;
  bool plain = false;
  double seconds = 0.0;
  u64 polls = 0;
};

class ItemQueue final
{
public:
  // Video thread: waits while the queue is full; dropped once it is closed.
  void Push(Item item)
  {
    std::unique_lock lock(m_mutex);
    m_space.wait(lock, [this] { return m_closed || m_items.size() < MAX_QUEUED; });
    if (m_closed)
      return;
    m_items.push_back(std::move(item));
    m_ready.notify_one();
  }

  std::optional<Item> Pop(std::chrono::milliseconds timeout)
  {
    std::unique_lock lock(m_mutex);
    if (!m_ready.wait_for(lock, timeout, [this] { return !m_items.empty(); }))
      return std::nullopt;
    Item item = std::move(m_items.front());
    m_items.pop_front();
    m_space.notify_one();
    return item;
  }

  // No more frames: the video thread no longer waits.
  void Close()
  {
    std::lock_guard lock(m_mutex);
    m_closed = true;
    m_space.notify_all();
  }

private:
  std::mutex m_mutex;
  std::condition_variable m_ready;
  std::condition_variable m_space;
  std::deque<Item> m_items;
  bool m_closed = false;
};

std::string FrameFileName(u32 number, u32 percent)
{
  return percent == 0 ? fmt::format("{:06}.jpg", number) :
                        fmt::format("{:06}-{:02}.jpg", number, percent);
}

const DiagnosticImage* FindImage(const FrameDiagnostics& diagnostics, std::string_view name)
{
  for (const DiagnosticImage& image : diagnostics.images)
  {
    if (image.name == name && image.layer == 0)
      return &image;
  }
  return nullptr;
}

// Builds the frames from the video thread's items and writes them: a frame's line once its
// in-between pictures (the next item's) are known.
class Assembler final
{
public:
  Assembler(std::string dir, int quality, FramesSummary* summary,
            const std::function<void(const RecordedFrame&)>* on_frame)
      : m_dir(std::move(dir)), m_quality(quality), m_summary(summary), m_on_frame(on_frame)
  {
  }

  void Add(const Item& item)
  {
    const FrameDiagnostics& d = *item.diagnostics;
    if (!item.plain)
      m_summary->interpolation = true;
    std::vector<Job> jobs;
    // The frame before this one, not given before (the first frame, or after a gap).
    if (const DiagnosticImage* previous = FindImage(d, "previous"))
    {
      Finish();
      m_pending = NewFrame(item);
      m_pending->file = FrameFileName(m_pending->number, 0);
      jobs.push_back({previous, m_pending->file});
    }
    // The in-between pictures towards this frame belong to the frame before it.
    if (m_pending)
    {
      for (const DiagnosticImage& image : d.images)
      {
        if (image.layer != 0 || !image.name.starts_with('w'))
          continue;
        const u32 percent = static_cast<u32>(std::lround(image.weight * 100.0f));
        if (percent == 0 || percent >= 100)
          continue;
        const std::string file = FrameFileName(m_pending->number, percent);
        m_pending->between.emplace_back(percent, file);
        jobs.push_back({&image, file});
      }
    }
    RecordedFrame frame = NewFrame(item);
    if (!item.plain)
    {
      frame.blended = d.blended;
      frame.interpolation = d.summary;
    }
    if (const DiagnosticImage* game = FindImage(d, "game"))
    {
      frame.file = FrameFileName(frame.number, 0);
      jobs.push_back({game, frame.file});
    }
    else
    {
      frame.error = d.error.empty() ? std::string("no picture") : d.error;
    }
    Encode(jobs);
    Finish();
    m_pending = std::move(frame);
  }

  // The last frame's line (nothing comes after it).
  void Finish()
  {
    if (!m_pending)
      return;
    RecordedFrame& frame = *m_pending;
    // A picture that could not be written counts as missing.
    if (!frame.file.empty() && !m_written.contains(frame.file))
      frame.file.clear();
    std::erase_if(frame.between, [this](const auto& b) { return !m_written.contains(b.second); });
    ++m_summary->frames;
    m_summary->between += static_cast<u32>(frame.between.size());
    if (frame.file.empty())
      ++m_summary->missing;
    File::IOFile file(m_dir + "frames.jsonl", "ab");
    const std::string line = FormatRecordedFrame(frame) + "\n";
    file.WriteString(line);
    if (*m_on_frame)
      (*m_on_frame)(frame);
    m_pending.reset();
  }

private:
  struct Job
  {
    const DiagnosticImage* image = nullptr;
    std::string file;
  };

  RecordedFrame NewFrame(const Item& item)
  {
    return {.number = m_next_number++, .seconds = item.seconds, .polls = item.polls};
  }

  // The pictures as JPEG files, in parallel (a few ms each).
  void Encode(const std::vector<Job>& jobs)
  {
    std::vector<std::future<bool>> results;
    results.reserve(jobs.size());
    for (const Job& job : jobs)
    {
      results.push_back(std::async(std::launch::async, [this, &job] {
        const DiagnosticImage& image = *job.image;
        if (image.rgb.size() < size_t{image.width} * image.height * 3)
          return false;
        const std::vector<u8> jpeg =
            VR::AgentCapture::EncodeJpeg(image.rgb.data(), image.width, image.height, m_quality);
        return !jpeg.empty() &&
               File::WriteStringToFile(
                   m_dir + job.file,
                   std::string_view(reinterpret_cast<const char*>(jpeg.data()), jpeg.size()));
      }));
    }
    for (size_t i = 0; i < jobs.size(); ++i)
    {
      if (results[i].get())
        m_written.insert(jobs[i].file);
    }
  }

  std::string m_dir;
  int m_quality = 90;
  FramesSummary* m_summary = nullptr;
  const std::function<void(const RecordedFrame&)>* m_on_frame = nullptr;
  std::optional<RecordedFrame> m_pending;
  u32 m_next_number = 0;
  std::set<std::string> m_written;
};

picojson::value ToJson(const FramesSummary& summary, const FramesOptions& options)
{
  picojson::object o;
  o["schema"] = picojson::value(static_cast<double>(SCHEMA));
  o["frames"] = picojson::value(static_cast<double>(summary.frames));
  o["between"] = picojson::value(static_cast<double>(summary.between));
  o["missing"] = picojson::value(static_cast<double>(summary.missing));
  o["interpolation"] = picojson::value(summary.interpolation);
  o["complete"] = picojson::value(summary.complete);
  o["stopped"] = picojson::value(summary.stopped);
  o["seconds"] = picojson::value(summary.seconds);
  o["max_drift_ms"] = picojson::value(summary.max_drift_ms);
  o["max_width"] = picojson::value(static_cast<double>(options.max_width));
  o["quality"] = picojson::value(static_cast<double>(options.quality));
  return picojson::value(o);
}
}  // namespace

std::string FormatRecordedFrame(const RecordedFrame& frame)
{
  picojson::object o;
  o["frame"] = picojson::value(static_cast<double>(frame.number));
  o["file"] = picojson::value(frame.file);
  o["t"] = picojson::value(std::round(frame.seconds * 1000.0) / 1000.0);
  o["polls"] = picojson::value(static_cast<double>(frame.polls));
  picojson::array between;
  for (const auto& [percent, file] : frame.between)
  {
    between.emplace_back(
        picojson::array{picojson::value(static_cast<double>(percent)), picojson::value(file)});
  }
  o["between"] = picojson::value(between);
  o["blended"] = picojson::value(frame.blended);
  if (!frame.interpolation.empty())
    o["interpolation"] = picojson::value(frame.interpolation);
  if (!frame.error.empty())
    o["error"] = picojson::value(frame.error);
  return picojson::value(o).serialize();
}

std::optional<RecordedFrame> ParseRecordedFrame(std::string_view line, std::string* error)
{
  picojson::value value;
  const std::string parse_error = picojson::parse(value, std::string(line));
  if (!parse_error.empty() || !value.is<picojson::object>())
  {
    if (error)
      *error = parse_error.empty() ? "not a JSON object" : parse_error;
    return std::nullopt;
  }
  const picojson::object& o = value.get<picojson::object>();
  const auto number = [&o](const char* key) -> std::optional<double> {
    const auto it = o.find(key);
    if (it == o.end() || !it->second.is<double>())
      return std::nullopt;
    return it->second.get<double>();
  };
  const auto text = [&o](const char* key) {
    const auto it = o.find(key);
    return it != o.end() && it->second.is<std::string>() ? it->second.get<std::string>() :
                                                           std::string();
  };
  const std::optional<double> frame_number = number("frame");
  if (!frame_number || *frame_number < 0)
  {
    if (error)
      *error = "no frame number";
    return std::nullopt;
  }
  RecordedFrame frame;
  frame.number = static_cast<u32>(*frame_number);
  frame.file = text("file");
  frame.seconds = number("t").value_or(0.0);
  frame.polls = static_cast<u64>(number("polls").value_or(0.0));
  frame.interpolation = text("interpolation");
  frame.error = text("error");
  if (const auto it = o.find("blended"); it != o.end() && it->second.is<bool>())
    frame.blended = it->second.get<bool>();
  if (const auto it = o.find("between"); it != o.end() && it->second.is<picojson::array>())
  {
    for (const picojson::value& entry : it->second.get<picojson::array>())
    {
      if (!entry.is<picojson::array>())
        continue;
      const picojson::array& pair = entry.get<picojson::array>();
      if (pair.size() != 2 || !pair[0].is<double>() || !pair[1].is<std::string>())
        continue;
      frame.between.emplace_back(static_cast<u32>(pair[0].get<double>()),
                                 pair[1].get<std::string>());
    }
  }
  // A file name only: never a path out of the frames folder.
  const auto safe = [](const std::string& file) {
    return file.find_first_of("/\\:") == std::string::npos && file.find("..") == std::string::npos;
  };
  if (!safe(frame.file))
    frame.file.clear();
  std::erase_if(frame.between, [&safe](const auto& b) { return !safe(b.second); });
  return frame;
}

std::string GetBlendNote(const RecordedFrame& frame)
{
  if (frame.blended)
    return "blended";
  if (frame.interpolation.empty())
    return {};
  // The summary's second line says why (DescribeFrame).
  std::istringstream lines(frame.interpolation);
  std::string line;
  std::getline(lines, line);
  if (std::getline(lines, line))
  {
    if (line.starts_with("Not replayable: "))
      return "not replayable: " + line.substr(16, line.find(" (") - 16);
    if (line.starts_with("The camera cut"))
      return "camera cut";
    if (line.starts_with("Not paired"))
      return "not paired with the frame before";
  }
  return "not blended";
}

std::string DescribeFrames(const FramesSummary& summary)
{
  std::string text = fmt::format("{} frames", summary.frames);
  if (summary.interpolation)
    text += fmt::format(" and {} in-between pictures (frame interpolation)", summary.between);
  text += fmt::format(" over {:.1f} s", summary.seconds);
  if (summary.missing != 0)
    text += fmt::format(", {} without a picture", summary.missing);
  if (!summary.complete)
    text +=
        fmt::format(", not to the end ({})", summary.stopped.empty() ? "stopped" : summary.stopped);
  if (summary.max_drift_ms >= 1.0)
  {
    text += fmt::format(". The playback drifted up to {:.0f} ms from the recording: the frames may "
                        "differ from what was played",
                        summary.max_drift_ms);
  }
  return text;
}

std::optional<FramesSummary>
RenderRecordingFrames(const std::string& report_folder, const FramesOptions& options,
                      const std::function<void(const RecordedFrame&)>& on_frame,
                      const std::function<void(double seconds, double total)>& progress,
                      const std::atomic<bool>* stop, std::string* error)
{
  FramesSummary summary;
  auto queue = std::make_shared<ItemQueue>();
  bool sequence_started = false;
  Common::EventHook present_hook;
  // The video thread no longer waits on the queue, then no longer feeds it.
  const auto stop_feeding = [&] {
    queue->Close();
    if (sequence_started)
      VR::FrameInterpolation::StopDiagnosticsSequence();
    sequence_started = false;
    present_hook.reset();
  };
  try
  {
    std::optional<AgentServer::CallGate::Ticket> ticket;
    if (options.enter_gate)
    {
      AgentServer::CallGate::RunningCall busy;
      ticket =
          AgentServer::Server::GetInstance().GetCallGate().Enter("issue_report", "", &busy, 5s);
      if (!ticket)
      {
        throw AgentServer::ToolError(
            fmt::format("The agent's {} call is running: try again when it is done.", busy.tool));
      }
    }
    Core::System& system = AgentServer::GetSystem();
    AgentServer::RequireGame();
    const std::string dir = report_folder + FRAMES_DIR;
    if (!File::Exists(report_folder + "/recording/inputs.jsonl"))
      throw AgentServer::ToolError("The report has no recording.");
    if (File::Exists(dir))
      File::DeleteDirRecursively(dir);
    if (!File::CreateDirs(dir))
      throw AgentServer::ToolError(fmt::format("Cannot create {}.", dir));

    std::string play_error;
    if (!StartPlayback(report_folder, false, &play_error))
      throw AgentServer::ToolError(play_error);
    const double total = GetPlaybackStatus().recorded_seconds;

    // Paused at the start: the video thread feeds the queue from the first frame on.
    const VR::FrameInterpolation::DiagnosticsRequest request{.weights = {0.25f, 0.5f, 0.75f},
                                                             .max_width = options.max_width,
                                                             .draws = false,
                                                             .replay_frame = false,
                                                             .right_eye = false,
                                                             .replays_only_when_blended = true};
    VR::FrameInterpolation::StartDiagnosticsSequence(
        request, [queue](std::shared_ptr<FrameDiagnostics> diagnostics) {
          const PlaybackStatus status = GetPlaybackStatus();
          queue->Push({.diagnostics = std::move(diagnostics),
                       .seconds = status.seconds,
                       .polls = status.played});
        });
    sequence_started = true;
    present_hook = system.GetVideoEvents().after_present_event.Register(
        [queue, max_width = options.max_width](const PresentInfo& info) {
          if (info.reason == PresentInfo::PresentReason::VideoInterfaceDuplicate ||
              VR::FrameInterpolation::IsActive())
          {
            return;
          }
          VR::AgentCapture::EyeCapture eyes =
              VR::AgentCapture::CaptureEyeImages(max_width, true, false);
          auto diagnostics = std::make_shared<FrameDiagnostics>();
          if (eyes.error.empty() && !eyes.images.empty())
          {
            VR::AgentCapture::EyeImage& eye = eyes.images.front();
            diagnostics->images.push_back({.name = "game",
                                           .width = eye.width,
                                           .height = eye.height,
                                           .rgb = std::move(eye.rgb)});
          }
          else
          {
            diagnostics->error = eyes.error;
          }
          const PlaybackStatus status = GetPlaybackStatus();
          queue->Push({.diagnostics = std::move(diagnostics),
                       .plain = true,
                       .seconds = status.seconds,
                       .polls = status.played});
        });

    Assembler assembler(dir, options.quality, &summary, &on_frame);
    AgentServer::ResumeEmulation();
    // Agent calls sent meanwhile are refused (the agent's own call: no-op otherwise).
    AgentServer::MarkCallRunsEmulation();
    auto last_frame = std::chrono::steady_clock::now();
    auto last_progress = last_frame;
    auto paused_since = std::optional<std::chrono::steady_clock::time_point>();
    while (true)
    {
      if (stop && stop->load())
      {
        summary.stopped = "stopped";
        break;
      }
      if (AgentServer::IsCallCancelled())
      {
        summary.stopped = "cancelled";
        break;
      }
      if (!Core::IsRunning(system))
        throw AgentServer::ToolError("Emulation stopped while the recording was playing.");
      const PlaybackStatus status = GetPlaybackStatus();
      if (status.finished)
      {
        summary.complete = true;
        break;
      }
      const auto now = std::chrono::steady_clock::now();
      if (std::optional<Item> item = queue->Pop(20ms))
      {
        assembler.Add(*item);
        last_frame = now;
      }
      else if (now - last_frame > NO_FRAME_TIMEOUT)
      {
        summary.stopped = "the game drew no frame for 20 s";
        break;
      }
      if (AgentServer::IsPaused())
      {
        if (!paused_since)
          paused_since = now;
        else if (now - *paused_since > PAUSED_TIMEOUT)
        {
          summary.stopped = "emulation was paused";
          break;
        }
      }
      else
      {
        paused_since.reset();
      }
      if (progress && now - last_progress > 250ms)
      {
        last_progress = now;
        progress(status.seconds, total);
      }
    }

    // The frames drawn so far are written; the ones after are not taken.
    queue->Close();
    StopPlayback();
    AgentServer::PauseEmulation();
    stop_feeding();
    while (std::optional<Item> item = queue->Pop(0ms))
      assembler.Add(*item);
    assembler.Finish();
    const PlaybackStatus status = GetPlaybackStatus();
    summary.seconds = status.seconds;
    summary.max_drift_ms = status.max_drift_ms;
    if (progress)
      progress(status.seconds, total);
    File::WriteStringToFile(dir + "info.json", ToJson(summary, options).serialize(true));

    if (!options.restore_state.empty() && File::Exists(options.restore_state))
    {
      AgentServer::LoadStateAndWait(options.restore_state, 30s);
      AgentServer::PauseEmulation();
    }
    return summary;
  }
  catch (const std::exception& e)
  {
    stop_feeding();
    StopPlayback();
    if (error)
      *error = e.what();
    return std::nullopt;
  }
}

std::vector<RecordedFrame> LoadRecordingFrames(const std::string& report_folder)
{
  std::vector<RecordedFrame> frames;
  std::string text;
  if (!File::ReadFileToString(report_folder + FRAMES_DIR + "frames.jsonl", text))
    return frames;
  std::istringstream lines(text);
  std::string line;
  while (std::getline(lines, line))
  {
    if (StripWhitespace(line).empty())
      continue;
    if (std::optional<RecordedFrame> frame = ParseRecordedFrame(line, nullptr))
      frames.push_back(std::move(*frame));
  }
  return frames;
}

std::optional<FramesSummary> LoadFramesSummary(const std::string& report_folder)
{
  std::string text;
  if (!File::ReadFileToString(report_folder + FRAMES_DIR + "info.json", text))
    return std::nullopt;
  picojson::value value;
  if (!picojson::parse(value, text).empty() || !value.is<picojson::object>())
    return std::nullopt;
  const picojson::object& o = value.get<picojson::object>();
  const auto number = [&o](const char* key) {
    const auto it = o.find(key);
    return it != o.end() && it->second.is<double>() ? it->second.get<double>() : 0.0;
  };
  const auto flag = [&o](const char* key) {
    const auto it = o.find(key);
    return it != o.end() && it->second.is<bool>() && it->second.get<bool>();
  };
  FramesSummary summary;
  summary.frames = static_cast<u32>(number("frames"));
  summary.between = static_cast<u32>(number("between"));
  summary.missing = static_cast<u32>(number("missing"));
  summary.interpolation = flag("interpolation");
  summary.complete = flag("complete");
  summary.seconds = number("seconds");
  summary.max_drift_ms = number("max_drift_ms");
  if (const auto it = o.find("stopped"); it != o.end() && it->second.is<std::string>())
    summary.stopped = it->second.get<std::string>();
  return summary;
}
}  // namespace IssueReport
